#include "graph.hpp"
#include "tx_internal.hpp"

#include <map>

namespace dcn::contracts
{
using std::string;

namespace tx
{
namespace
{
J canonical(Context& c, uint64_t height)
{
    J block = header(c.rpc, height);
    if (c.reference && header(c.reference, height).at("hash") != block.at("hash"))
        fail(503, "Nodes disagree about the receipt block", "provider_disagreement");
    return block;
}

void orphan(Context& c, const J& hash, const J& block, const J& account)
{
    sql(c.db, "DELETE FROM evm_contracts WHERE chain_id=? AND tx_hash=? AND block_hash=?", {c.chainId, hash, block});
    if (sqlite3_changes(c.db))
    {
        removeDeployment(c, account, hash);
        sql(c.db, "DELETE FROM evm_provenance WHERE tx_hash=?", {hash});
    }
    auto match = row(c.db,
                     "SELECT a.id FROM evm_anchors a JOIN evm_intents i USING(id) "
                     "WHERE i.tx_hash=? AND a.chain_id=? AND a.block_hash=?",
                     {hash, c.chainId, block});
    if (!match.is_null()) store(c, match.at("id"), "orphaned", nullptr, true);
}

// A provider lagging behind a receipt is insufficient evidence of a reorg.
// Only local snapshot chains can legitimately lose their latest heights.
bool rewound(Context& c, uint64_t number, uint64_t height)
{
    if (number <= height) return false;
    auto latest = header(c.rpc, "latest").at("number");
    if (c.chainId == 31337 && !c.reference && latest < number && latest <= height + c.confirmations) return true;
    fail(503, "RPC is behind a confirmed receipt. Refresh before continuing", "inconsistent_tip");
}

void verifyAnchors(Context& c, uint64_t height)
{
    J point = checkpoint(c);
    if (point.at("number").is_null()) return;
    uint64_t top = point.at("number");
    bool rewind = rewound(c, top, height);
    auto head = canonical(c, std::min(top, height));
    if (!rewind && point.at("revision") == point.at("verified") && head.at("hash") == point.at("hash")) return;
    auto records = rows(c.db,
                        R"SQL(
        SELECT c.address,i.tx_hash,a.block_number,a.block_hash
        FROM evm_anchors a JOIN evm_intents i USING(id) LEFT JOIN evm_contracts c ON c.tx_hash=i.tx_hash
        WHERE a.chain_id=? ORDER BY a.block_number DESC
    )SQL",
                        {c.chainId});
    std::map<uint64_t, J> byHeight;
    byHeight.emplace(head.at("number").get<uint64_t>(), head.at("hash"));
    for (const auto& entry : records)
    {
        uint64_t n = entry.at("block_number");
        if (head.at("number") > n && !byHeight.contains(n)) byHeight[n] = canonical(c, n).at("hash");
    }
    if (canonical(c, head.at("number")).at("hash") != head.at("hash"))
        fail(409, "Chain changed during catalogue reconciliation", "reorg");
    atomic(c.db,
           [&]
           {
               if (checkpoint(c).at("revision") != point.at("revision"))
                   fail(503, "Catalogue changed during reconciliation", "catalogue_stale");
               for (const auto& entry : records)
                   if (byHeight[entry.at("block_number")] != entry.at("block_hash"))
                       orphan(c, entry.at("tx_hash"), entry.at("block_hash"), entry.at("address"));
               certify(c);
           });
}

// A nonce rise alone does not establish a replacement. Locate the first
// consuming block and require a canonical transaction with a different hash.
J replacement(Context& c, const J& trans, const string& hash, uint64_t height)
{
    const auto& from = trans.at("from");
    const auto& nonce = trans.at("nonce");
    auto consumed = [&](uint64_t n) { return nonce < number(c.rpc("eth_getTransactionCount", {from, quantity(n)})); };
    if (!consumed(height)) return nullptr;
    uint64_t low = 0, high = height;
    while (low < high)
    {
        auto middle = low + (high - low) / 2;
        if (consumed(middle))
            high = middle;
        else
            low = middle + 1;
    }
    auto block = c.rpc("eth_getBlockByNumber", {quantity(low), true});
    if (!block.contains("transactions") || !block.at("transactions").is_array()) return nullptr;
    for (const auto& other : block.at("transactions"))
    {
        if (lower(other.at("from")) != from.get<string>() || nonce != number(other.at("nonce"))) continue;
        if (checkedHash(other.at("hash")) == hash) return nullptr;
        auto at = canonical(c, low);
        if (checkedHash(block.at("hash")) != at.at("hash").get<string>() ||
            checkedHash(other.at("blockHash")) != at.at("hash").get<string>())
            fail(409, "Replacement block changed", "reorg");
        return at;
    }
    return nullptr;
}

J missing(Context& c, const J& item, const string& hash, uint64_t height)
{
    const string id = item.at("id");
    J result = {{"id", id}, {"tx_hash", hash}, {"status", "unknown"}};
    J observed;
    try
    {
        observed = c.rpc("eth_getTransactionByHash", J::array({hash}));
    }
    catch (const Error&)
    {
        if (!item.at("tx_hash").is_null()) throw;
        return result;
    }
    if (!observed.is_null())
    {
        if (checkedHash(observed.at("hash")) != hash) fail(502, "Unexpected pending transaction", "bad_rpc_data");
        sameTransaction(item.at("transaction"), observed);
    }
    J before = status(c, item);
    auto evidence = observed.is_null() ? replacement(c, item.at("transaction"), hash, height) : J(nullptr);
    if (!observed.is_null() && observed.at("blockHash").is_null())
        result["status"] = "pending";
    else if (!evidence.is_null())
        result["status"] = "replaced";
    else if (before.at("status") == "orphaned")
        result["status"] = "orphaned";
    if (observed.is_null() && item.at("tx_hash").is_null()) return result;
    J old = before.value("confirmation", J::object());
    if (old.contains("block_hash"))
    {
        uint64_t n = old.at("block_number");
        if (before.at("status") == "included") height = header(c.rpc, "latest").at("number");
        if (!rewound(c, n, height) && canonical(c, n).at("hash") == old.at("block_hash"))
            fail(503, "Previously observed receipt is temporarily unavailable", "incomplete_receipt");
        if (result["status"] == "unknown") result["status"] = "orphaned";
    }
    atomic(c.db,
           [&]
           {
               if (before != status(c, intent(c, id))) fail(409, "Receipt changed during confirmation", "reorg");
               if (old.contains("block_hash")) orphan(c, hash, old.at("block_hash"), old.at("contract_address"));
               bindHash(c, id, hash);
               store(c, id, result.at("status"), result, evidence.is_null());
               if (!evidence.is_null()) anchor(c, id, evidence);
           });
    return result;
}

J provenance(const J& item, const J& block, const string& codeHash)
{
    const auto& info = item.at("publication");
    J result = {{"owner_role", "deployer"},
                {"abi_status", "declared"},
                {"block_number", block.at("number")},
                {"code_hash", codeHash}};
    if (info.contains("artifact_hash"))
    {
        result["artifact_hash"] = info.at("artifact_hash");
        result["artifact_status"] = info.contains("compilation") ? "compiled" : "declared";
    }
    if (info.contains("compilation"))
    {
        result.update(info.at("compilation"));
        result["initcode_hash"] = hashHex(item.at("transaction").at("data"));
        result["runtime_template_matches"] = result.at("runtime_template_hash").get<string>() == codeHash;
    }
    return result;
}

void catalogue(Context& c, const J& item, const J& block, J& result)
{
    const string id = item.at("id");
    const string hash = result.at("tx_hash");
    const string deployed = result.at("contract_address");
    const auto& info = item.at("publication");
    const auto& abi = info.at("abi");
    const auto& dependencies = info.at("dependencies");
    auto code = bytes(pinned(c.rpc, "eth_getCode", J::array({deployed}), block), maxBytes, true);
    if (code == "0x")
    {
        result["catalogue_status"] = "empty_code";
        result["warnings"] = {"empty_runtime"};
        return;
    }
    auto codeHash = hashHex(code);
    auto detail = provenance(item, block, codeHash);
    try
    {
        detail.update(versionAt(c, deployed, code, block));
        detail["version_status"] = "known";
    }
    catch (const Error& e)
    {
        if (e.code == "reorg") throw;
        detail["version_status"] = "unknown";
        result["warnings"] = {"abi_version_unknown"};
    }
    if (canonical(c, block.at("number")).at("hash") != block.at("hash")) fail(409, "Deployment block changed", "reorg");
    atomic(c.db,
           [&]
           {
               auto current = status(c, item).value("confirmation", J::object());
               if (current.value("block_hash", J(nullptr)) != block.at("hash") || current.at("status") != "mined")
                   fail(409, "Receipt changed during registration", "reorg");
               auto prior =
                   row(c.db, "SELECT * FROM evm_contracts WHERE chain_id=? AND address=?", {c.chainId, deployed});
               if (!prior.is_null() &&
                   (prior.at("tx_hash").get<string>() != hash || prior.at("block_hash") != block.at("hash")))
                   orphan(c, prior.at("tx_hash"), prior.at("block_hash"), deployed);
               sql(c.db,
                   R"SQL(
            INSERT OR REPLACE INTO evm_contracts
            (chain_id,address,name,owner,tx_hash,block_number,block_hash,code_hash,abi,dependencies)
            VALUES(?,?,?,?,?,?,?,?,?,?)
        )SQL",
                   {c.chainId,
                    deployed,
                    info.at("name"),
                    item.at("transaction").at("from"),
                    hash,
                    block.at("number"),
                    block.at("hash"),
                    codeHash,
                    abi,
                    dependencies});
               sql(c.db, "INSERT OR REPLACE INTO evm_provenance VALUES(?,?)", {hash, detail});
               sql(c.db, "DELETE FROM evm_orphaned_deployments WHERE chain_id=? AND tx_hash=?", {c.chainId, hash});
               result["catalogue_status"] = "registered";
               try
               {
                   J conflicts = J::array();
                   if (!dependencies.empty())
                       atomic(c.db,
                              [&]
                              {
                                  J anchorBlock = block;
                                  anchorBlock["tx_hash"] = hash;
                                  conflicts = registerDeployment(c, deployed, abi, dependencies, anchorBlock);
                              });
                   result["observation_status"] = conflicts.empty() ? "registered" : "conflict";
                   if (!conflicts.empty())
                   {
                       result["dependency_conflicts"] = conflicts;
                       result["warnings"].push_back("role_conflict");
                   }
               }
               catch (const std::exception&)
               {
                   result["observation_status"] = "failed";
                   result["warnings"].push_back("observation_failed");
               }
           });
}
} // namespace

J observe(Context& c, const J& item, const string& hash, uint64_t height)
{
    const string id = item.at("id");
    auto receipt = c.rpc("eth_getTransactionReceipt", J::array({hash}));
    if (receipt.is_null()) return missing(c, item, hash, height);
    uint64_t n = number(receipt.at("blockNumber"));
    J block = canonical(c, n);
    if (block.at("hash").get<string>() != checkedHash(receipt.at("blockHash")) ||
        checkedHash(receipt.at("transactionHash")) != hash)
        fail(409, "Receipt does not match the canonical block", "reorg");
    auto submitted = c.rpc("eth_getTransactionByHash", J::array({hash}));
    if (submitted.is_null() || checkedHash(submitted.at("hash")) != hash || submitted.at("blockHash").is_null() ||
        checkedHash(submitted.at("blockHash")) != block.at("hash").get<string>())
        fail(409, "Transaction not present at receipt block", "unconfirmed");
    const auto& trans = item.at("transaction");
    sameTransaction(trans, submitted);
    auto code = number(receipt.at("status"));
    if (code > 1 || !receipt.at("logs").is_array()) fail(502, "Invalid receipt", "bad_rpc_data");
    bool publish = code == 1 && !item.at("publication").is_null();
    J deployed = receipt.value("contractAddress", J(nullptr));
    if (!deployed.is_null()) deployed = address(deployed);
    if (publish && (deployed.is_null() || createAddress(trans.at("from"), trans.at("nonce")) != deployed.get<string>()))
        fail(409, "Unexpected contract address", "deployment_mismatch");
    string state = n > height ? "included" : (code ? "mined" : "reverted");
    J result = {{"id", id},
                {"tx_hash", hash},
                {"status", state},
                {"block_number", n},
                {"block_hash", block.at("hash")},
                {"contract_address", deployed},
                {"gas_used", uintDecimal(receipt.at("gasUsed"))},
                {"logs", J::array()}};
    for (const auto& log : receipt.at("logs"))
    {
        check(log.at("topics").is_array() && log.at("topics").size() <= 4, "Invalid log topics", 502);
        for (const auto& topic : log.at("topics"))
            checkedHash(topic);
        result["logs"].push_back({{"address", address(log.at("address"))},
                                  {"topics", log.at("topics")},
                                  {"data", bytes(log.at("data"), 4 * 1024 * 1024, true)},
                                  {"index", number(log.at("logIndex"))}});
    }

    auto previous = status(c, item).value("confirmation", J::object());
    if (previous.contains("block_hash") && (previous.at("status") == "mined" || previous.at("status") == "reverted"))
    {
        uint64_t old = previous.at("block_number");
        if (!rewound(c, old, height) && previous.at("block_hash") != block.at("hash") &&
            canonical(c, old).at("hash") == previous.at("block_hash"))
            fail(409, "Previous receipt still belongs to the canonical branch", "reorg");
    }
    if (previous.value("block_hash", J(nullptr)) == block.at("hash") && previous.at("status") == result.at("status") &&
        previous.value("catalogue_status", "") == "registered" &&
        previous.value("observation_status", "") == "registered")
        return previous;
    auto point = checkpoint(c);
    bool verified =
        point.at("number").is_null() ||
        (point.at("revision") == point.at("verified") && point.at("number") <= height &&
         (point.at("hash") == block.at("hash") || canonical(c, point.at("number")).at("hash") == point.at("hash")));

    // Commit the chain outcome before RPC reads for catalogue enrichment.
    // A runtime read failure must never erase a successful receipt.
    atomic(c.db,
           [&]
           {
               bool stable = verified && point.at("revision") == checkpoint(c).at("revision");
               bindHash(c, id, hash);
               if (status(c, item).value("confirmation", J::object()) != previous)
                   fail(409, "Receipt changed during confirmation", "reorg");
               auto prior = row(c.db, "SELECT * FROM evm_contracts WHERE tx_hash=?", {hash});
               if (!prior.is_null() && (prior.at("block_hash") != block.at("hash") || state != "mined"))
                   orphan(c, hash, prior.at("block_hash"), prior.at("address"));
               store(c, id, state, result, publish || state == "included");
               if (stable) certify(c);
           });
    if (!publish || state == "included") return result;
    try
    {
        catalogue(c, item, block, result);
    }
    catch (const std::exception& e)
    {
        const auto* error = dynamic_cast<const Error*>(&e);
        if (error && error->code == "reorg")
        {
            if (canonical(c, n).at("hash") != block.at("hash"))
                atomic(c.db, [&] { orphan(c, hash, block.at("hash"), deployed); });
            throw;
        }
        result["catalogue_status"] = "failed";
        result["warnings"] = {"catalogue_unavailable"};
    }
    atomic(c.db,
           [&]
           {
               auto current = status(c, item).value("confirmation", J::object());
               if (current.value("block_hash", J(nullptr)) != block.at("hash") ||
                   current.at("status") != result.at("status"))
                   fail(409, "Receipt changed during enrichment", "reorg");
               bool again =
                   result.at("catalogue_status") == "failed" || result.value("observation_status", "") == "failed";
               store(c, id, state, result, again);
           });
    return result;
}
} // namespace tx

J assertCatalogue(Context& c)
{
    auto point = tx::checkpoint(c);
    if (point.at("number").is_null()) return nullptr;
    if (point.at("verified") != point.at("revision") || point.at("number") > tx::verifyChain(c, true) ||
        tx::canonical(c, point.at("number")).at("hash") != point.at("hash") ||
        tx::checkpoint(c).at("revision") != point.at("revision"))
        fail(503, "Catalogue needs canonical reconciliation", "catalogue_stale");
    return {{"number", point.at("number")}, {"hash", point.at("hash")}};
}

uint64_t syncLedger(Context& c)
{
    auto height = tx::verifyChain(c, true);
    tx::verifyAnchors(c, height);
    auto jobs = rows(c.db,
                     "SELECT q.id,q.position,i.tx_hash FROM evm_recovery q JOIN evm_intents i USING(id) "
                     "WHERE q.chain_id=? ORDER BY q.position LIMIT 16",
                     {c.chainId});
    for (const auto& job : jobs)
    {
        sql(c.db,
            "INSERT OR REPLACE INTO evm_recovery(chain_id,id) SELECT chain_id,id FROM evm_recovery "
            "WHERE id=? AND position=?",
            {job.at("id"), job.at("position")});
        if (!sqlite3_changes(c.db)) continue;
        try
        {
            tx::observe(c, tx::intent(c, job.at("id")), job.at("tx_hash"), height);
        }
        catch (const Error&)
        { /* RPC checks will be retried on the next pass. */
        }
    }
    auto point = tx::checkpoint(c);
    if (point.at("verified") != point.at("revision")) tx::verifyAnchors(c, height);
    return height;
}
} // namespace dcn::contracts
