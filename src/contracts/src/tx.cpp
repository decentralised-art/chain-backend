#include "crypto.hpp"
#include "graph.hpp"
#include "tx_internal.hpp"

#include <cmath>

namespace dcn::contracts
{
using std::string;

namespace tx
{
uint64_t verifyChain(Context& c, bool needTip, uint64_t* commonHeight)
{
    auto verify = [&](const Rpc& node)
    {
        if (number(node("eth_chainId", J::array())) != uint64_t(c.chainId))
            fail(503, "RPC is not on the configured chain", "wrong_network");
        if (!c.genesisHash.empty() && header(node, 0).at("hash").get<string>() != c.genesisHash)
            fail(409, "RPC genesis hash differs from configured chain", "index_identity");
    };
    verify(c.rpc);
    if (c.reference)
    {
        try
        {
            verify(c.reference);
            return tip(c, commonHeight).at("number").get<uint64_t>();
        }
        catch (const Error& e)
        {
            if (e.code == "provider_disagreement" || e.status == 429 || e.code == "rpc_timeout" ||
                e.code == "node_unavailable" || e.code == "rpc_invalid_request" ||
                e.code == "rpc_method_unavailable" || e.code == "rpc_access_denied" ||
                e.code == "job_cancelled" || e.code == "job_store_unavailable" || e.code.starts_with("team_"))
                throw;
            fail(503, "Control node cannot verify the confirmed tip", "reference_unavailable");
        }
    }
    return needTip || commonHeight ? tip(c, commonHeight).at("number").get<uint64_t>() : 0;
}

void sameTransaction(const J& expected, const J& rpcTx)
{
    // Do not infer publication authority from the receipt or transaction hash.
    try
    {
        const auto& to = rpcTx.at("to");
        J normalized = {{"type", number(rpcTx.at("type"))},
                        {"chain_id", number(rpcTx.at("chainId"))},
                        {"nonce", number(rpcTx.at("nonce"))},
                        {"from", address(rpcTx.at("from"))},
                        {"to", to.is_null() ? J(nullptr) : J(address(to))},
                        {"data", bytes(rpcTx.at("input"), maxBytes, true)},
                        {"gas_limit", uintDecimal(rpcTx.at("gas"))},
                        {"value", uintDecimal(rpcTx.at("value"))},
                        {"max_fee_per_gas", uintDecimal(rpcTx.at("maxFeePerGas"))},
                        {"max_priority_fee_per_gas", uintDecimal(rpcTx.at("maxPriorityFeePerGas"))}};
        if (expected == normalized && rpcTx.value("accessList", J::array()) == J::array()) return;
    }
    catch (const Error&)
    {
    }
    catch (const J::exception&)
    {
    }
    fail(409, "The transaction does not match the prepared intent", "transaction_mismatch");
}

string rpcAmount(const J& value)
{
    try
    {
        return uintDecimal(value);
    }
    catch (const std::exception&)
    {
        fail(502, "Invalid amount from node", "bad_rpc_data");
    }
}

bool lessAmount(const string& a, const string& b) { return a.size() == b.size() ? a < b : a.size() < b.size(); }

namespace
{
void sender(Context& c, const string& account)
{
    if (!(c.allowlist.empty() && c.chainId == 31337) && !c.allowlist.contains(account))
        fail(403, "The account is not assigned to this project", "sender_not_allowed");
}

void funds(Context& c, const J& trans, bool replacement)
{
    auto balance = rpcAmount(c.rpc("eth_getBalance", {trans.at("from"), replacement ? "latest" : "pending"}));
    if (lessAmount(balance, uintAddMul(trans.at("value"), trans.at("gas_limit"), trans.at("max_fee_per_gas"))))
        fail(409, "Balance does not cover value and maximum transaction fee", "insufficient_funds");
}

J calldata(const J& b, const J& abi, bool hasValue)
{
    if (b.contains("data"))
    {
        check(!b.contains("method") && !b.contains("args") && !b.contains("abi"), "Data and typed input are exclusive");
        return {{"data", bytes(b.at("data"), maxBytes, true)}, {"fragment", nullptr}};
    }
    return abiEncode(abi, b.at("method"), b.value("args", J::array()), hasValue);
}

J pendingAncestor(Context& c, const string& id)
{
    auto ancestor = intent(c, id);
    auto hash = ancestor.at("tx_hash");
    J transaction = hash.is_null() ? nullptr : c.rpc("eth_getTransactionByHash", J::array({hash}));
    if (transaction.is_null() || checkedHash(transaction.at("hash")) != hash.get<string>() ||
        !transaction.at("blockHash").is_null())
        fail(409, "A replacement requires a known pending transaction", "not_pending");
    sameTransaction(ancestor.at("transaction"), transaction);
    return ancestor;
}

void checkNonce(Context& c, const J& item, uint64_t pending)
{
    const auto& n = item.at("transaction").at("nonce");
    if (n > pending) fail(409, "Submit earlier nonces first, then retry", "nonce_gap");
    if (!item.at("replaces").is_null())
        pendingAncestor(c, item.at("replaces"));
    else if (n < pending)
        fail(409, "The nonce was consumed. Prepare again", "nonce_used");
}

// API labels are measured in UTF-16 code units. JSON parsing has already
// checked UTF-8 validity, so continuation bytes contribute no units.
bool validName(const string& name)
{
    if (name.empty() || name.size() > 384) return false;
    size_t units = 0;
    for (unsigned char ch : name)
    {
        if (ch < 32 || ch == 127) return false;
        if ((ch & 0xc0) != 0x80) units += ch >= 0xf0 ? 2 : 1;
    }
    if (units > 128) return false;
    for (const auto* space :
         {" ",      "\u00a0", "\u1680", "\u2000", "\u2001", "\u2002", "\u2003", "\u2004", "\u2005", "\u2006",
          "\u2007", "\u2008", "\u2009", "\u200a", "\u2028", "\u2029", "\u202f", "\u205f", "\u3000", "\ufeff"})
        if (name.starts_with(space) || name.ends_with(space)) return false;
    return true;
}

J publication(Context& c, const J& b, bool hasValue, string& data)
{
    string name = b.at("name");
    check(validName(name), "Invalid name");
    const auto& abi = b.at("abi");
    const auto dependencies = b.value("dependencies", J::array());
    const auto args = b.value("args", J::array());
    const string code = bytes(b.at("bytecode"));
    validateAbi(abi);
    validateDependencies(abi, dependencies);
    data = code;
    if (abi.empty())
        check(args == J::array(), "Complete initcode takes no separate arguments");
    else
        data += abiEncode(abi, "", args, hasValue, true).at("data").get<string>().substr(2);
    if (data.size() > 2 + 2 * maxBytes) fail(413, "Initcode exceeds limit", "too_large");
    J out = {{"name", name}, {"abi", abi}, {"dependencies", dependencies}};
    if (b.contains("artifact_hash"))
    {
        out["artifact_hash"] = checkedHash(b.at("artifact_hash"));
        auto built = row(c.db, "SELECT * FROM evm_compilations WHERE artifact_hash=?", {out["artifact_hash"]});
        if (!built.is_null())
        {
            if (built.at("bytecode_hash").get<string>() != hashHex(code) ||
                built.at("abi_digest").get<string>() != digest(abi))
                fail(409, "Local compilation differs from creation bytecode or ABI", "artifact_mismatch");
            out["compilation"] = {{"compiler", built.at("compiler")},
                                  {"creation_hash", built.at("bytecode_hash")},
                                  {"runtime_template_hash", built.at("runtime_template_hash")}};
        }
    }
    return out;
}

void reserve(Context& c, J& transaction, const J& replaces, int64_t timestamp)
{
    if (!replaces.is_null())
    {
        auto earlier = row(c.db,
                           "SELECT i.expires_at FROM evm_replacements r JOIN evm_intents i "
                           "ON i.id=r.replacement_id WHERE r.original_id=?",
                           {replaces});
        if (!earlier.is_null() && earlier.at("expires_at") > timestamp)
            fail(409, "A replacement is already prepared for this transaction", "replacement_exists");
        return;
    }
    const auto& from = transaction.at("from");
    uint64_t nonce = transaction.at("nonce");
    auto unresolved = row(c.db,
                          R"SQL(
        SELECT 1 FROM evm_intents i LEFT JOIN evm_outcomes o USING(id)
        WHERE i.chain_id=? AND json_extract(i.payload,'$.transaction.from')=?
        AND json_extract(i.payload,'$.transaction.nonce')>=? AND i.tx_hash IS NOT NULL
        AND (o.state IS NULL OR o.state IN ('unknown','pending','included','orphaned')) LIMIT 1
    )SQL",
                          {c.chainId, from, nonce});
    if (!unresolved.is_null())
        fail(409, "Resolve prior uncertain submissions with this wallet before preparing again", "unresolved_nonce");
    auto leases = rows(c.db,
                       R"SQL(
        SELECT json_extract(payload,'$.transaction.nonce') AS nonce FROM evm_intents
        WHERE chain_id=? AND json_extract(payload,'$.transaction.from')=?
        AND json_extract(payload,'$.transaction.nonce')>=? AND expires_at>? ORDER BY nonce
    )SQL",
                       {c.chainId, from, nonce, timestamp});
    for (const auto& lease : leases)
    {
        if (lease.at("nonce") > nonce) break;
        if (lease.at("nonce") == nonce) ++nonce;
    }
    check(nonce <= 9007199254740991ULL, "Invalid nonce");
    transaction["nonce"] = nonce;
}

J prepare(Context& c, const J& b)
{
    const bool deploy = b.at("kind") == "deploy";
    check(deploy || b.at("kind") == "write", "Expected deploy or write");
    if (deploy)
        fields(b,
               {"idempotency_key",
                "replace_id",
                "kind",
                "chain_id",
                "from",
                "abi",
                "args",
                "value",
                "name",
                "bytecode",
                "dependencies",
                "artifact_hash"});
    else
        fields(b,
               {"idempotency_key",
                "replace_id",
                "kind",
                "chain_id",
                "from",
                "abi",
                "args",
                "value",
                "to",
                "method",
                "data"});
    string from = address(b.at("from"));
    sender(c, from);
    check(c.chainId == 31337 || b.contains("idempotency_key"), "idempotency_key required");
    string key, fingerprint;
    if (b.contains("idempotency_key"))
    {
        key = b.at("idempotency_key");
        fingerprint = digest(b);
        string previous = findKey(c, key, fingerprint);
        if (!previous.empty()) return status(c, intent(c, previous)).at("proposal");
    }

    string value = b.value("value", "0");
    string cost = uintQuantity(value);
    J to = nullptr, metadata = nullptr;
    string data;
    if (deploy)
        metadata = publication(c, b, value != "0", data);
    else
    {
        to = address(b.at("to"));
        data = calldata(b, b.value("abi", J(nullptr)), value != "0").at("data");
    }
    verifyChain(c);
    J estimate = {{"from", from}, {"data", data}, {"value", cost}};
    if (!deploy)
    {
        if (bytes(c.rpc("eth_getCode", {to, "latest"}), maxBytes, true) == "0x")
            fail(404, "No code at requested address", "no_code");
        estimate["to"] = to;
    }
    uint64_t gas = number(c.rpc("eth_estimateGas", J::array({estimate})));
    uint64_t nonce = number(c.rpc("eth_getTransactionCount", {from, "pending"}));
    J block = c.rpc("eth_getBlockByNumber", {"latest", false});
    if (!block.contains("baseFeePerGas")) fail(422, "This endpoint requires EIP-1559", "no_base_fee");
    string base = rpcAmount(block.at("baseFeePerGas"));
    string priority = rpcAmount(c.rpc("eth_maxPriorityFeePerGas", J::array()));
    string fee = uintAddMul(priority, base, "2");
    uint64_t ceiling = std::min(number(block.at("gasLimit")), c.maxGas);
    if (gas > ceiling) fail(422, "Estimated gas exceeds limit", "gas_limit");
    uint64_t limit = std::min((gas * 120 + 99) / 100, ceiling);
    J replaces = nullptr;
    if (b.contains("replace_id"))
    {
        replaces = checkedHash(b.at("replace_id"));
        auto old = pendingAncestor(c, replaces);
        const auto& trans = old.at("transaction");
        limit = number(uintQuantity(trans.at("gas_limit")));
        if (trans.at("from").get<string>() != from || trans.at("data").get<string>() != data || trans.at("to") != to ||
            trans.at("value").get<string>() != value || old.at("publication") != metadata || limit < gas ||
            limit > ceiling)
            fail(409, "A repriced transaction must preserve the previous intent", "replacement_mismatch");
        nonce = trans.at("nonce");
        auto bump = [](const string& previous, const string& current)
        {
            auto minimum = bumped(previous);
            return lessAmount(minimum, current) ? current : minimum;
        };
        priority = bump(trans.at("max_priority_fee_per_gas"), priority);
        fee = bump(trans.at("max_fee_per_gas"), uintAddMul(priority, base, "2"));
    }
    J trans = {{"type", 2},
               {"chain_id", c.chainId},
               {"from", from},
               {"to", to},
               {"data", data},
               {"value", value},
               {"nonce", nonce},
               {"gas_limit", std::to_string(limit)},
               {"max_fee_per_gas", fee},
               {"max_priority_fee_per_gas", priority}};
    funds(c, trans, !replaces.is_null());
    string id;
    atomic(c.db,
           [&]
           {
               if (!key.empty())
               {
                   id = findKey(c, key, fingerprint);
                   if (!id.empty()) return;
               }
               auto timestamp = now();
               reserve(c, trans, replaces, timestamp);
               id = "0x" + hex(crypto::randomBytes(32));
               J payload = {{"transaction", trans}, {"publication", metadata}, {"replaces", replaces}};
               sql(c.db,
                   "INSERT INTO evm_intents(id,chain_id,expires_at,payload) VALUES(?,?,?,?)",
                   {id, c.chainId, timestamp + c.ttl, payload});
               if (!replaces.is_null())
                   sql(c.db, "INSERT OR REPLACE INTO evm_replacements VALUES(?,?)", {replaces, id});
               if (!key.empty())
                   sql(c.db, "INSERT INTO evm_request_keys VALUES(?,?,?,?)", {c.chainId, key, fingerprint, id});
           });
    return status(c, intent(c, id)).at("proposal");
}

J query(Context& c, const J& b)
{
    fields(b, {"id", "chain_id", "idempotency_key", "preflight"});
    check(b.contains("id") != b.contains("idempotency_key"), "Supply either id or idempotency_key");
    string id = b.contains("id") ? checkedHash(b.at("id")) : findKey(c, b.at("idempotency_key"));
    if (id.empty()) fail(404, "No prepared intent", "unknown_intent");
    J item = intent(c, id);
    auto before = status(c, item);
    if (!b.contains("preflight")) return before;
    check(b.at("preflight") == true, "preflight must be true");
    const auto& trans = item.at("transaction");
    sender(c, trans.at("from"));
    if (before["status"] != "prepared" && before["status"] != "unknown")
        fail(409, "Only prepared or uncertain transactions can be checked", "proposal_inactive");
    verifyChain(c);
    checkNonce(c, item, number(c.rpc("eth_getTransactionCount", {trans.at("from"), "pending"})));
    if (before["status"] == "unknown" && !c.rpc("eth_getTransactionByHash", J::array({before.at("tx_hash")})).is_null())
        fail(409, "Transaction known. Confirm it before retrying.", "submission_recorded");
    funds(c, trans, !item.at("replaces").is_null());
    if (status(c, intent(c, id)) != before) fail(409, "Proposal changed during preflight", "proposal_changed");
    before["preflight"] = true;
    return before;
}

J send(Context& c, const J& b)
{
    fields(b, {"id", "raw_tx", "retry_unknown"});
    if (b.contains("retry_unknown"))
        check(b.at("retry_unknown").is_number() && b.at("retry_unknown") >= 1 &&
                  std::trunc(b.at("retry_unknown").get<double>()) == b.at("retry_unknown").get<double>() &&
                  b.at("retry_unknown") <= 9007199254740991ULL,
              "Invalid retry_unknown");
    int64_t retry = b.value("retry_unknown", int64_t(0));
    const auto id = checkedHash(b.at("id"));
    auto item = intent(c, id);
    const auto& trans = item.at("transaction");
    const auto& bound = item.at("tx_hash");
    sender(c, trans.at("from"));
    const auto raw = bytes(b.at("raw_tx"), maxBytes + 4096);
    const auto hash = verifySigned(trans, raw);
    if (!bound.is_null() && bound.get<string>() != hash) fail(409, "Different transaction bound", "intent_conflict");
    verifyChain(c);
    J result = {{"status", "pending"}, {"tx_hash", hash}, {"id", id}};
    auto pending = number(c.rpc("eth_getTransactionCount", {trans.at("from"), "pending"}));
    if (!bound.is_null() || trans.at("nonce") < pending || retry)
    {
        auto known = c.rpc("eth_getTransactionByHash", J::array({hash}));
        if (!known.is_null())
        {
            if (checkedHash(known.at("hash")) != hash) fail(502, "Unexpected transaction", "bad_rpc_data");
            sameTransaction(trans, known);
            if (!known.at("blockHash").is_null() && status(c, item).at("status") != "pending")
                result["status"] = observe(c, item, hash, verifyChain(c, true)).at("status");
            else
                atomic(c.db,
                       [&]
                       {
                           bindHash(c, id, hash);
                           auto state = status(c, item).at("status");
                           if (state == "prepared" || state == "expired" || state == "unknown" || state == "orphaned")
                               store(c, id, "pending", nullptr, true);
                           else
                               result["status"] = state;
                       });
            return result;
        }
    }
    if (retry)
    {
        auto state = status(c, item);
        if (bound.is_null() || state.at("status") != "unknown" || state.at("attempts") != retry)
            fail(409, "Retry requires the exact latest unknown attempt", "retry_conflict");
        auto fresh = observe(c, item, hash, verifyChain(c, true));
        if (fresh.at("status") != "unknown")
        {
            result["status"] = fresh.at("status");
            return result;
        }
    }
    else if (item.at("expires_at") <= now())
        fail(409, "Prepare again or confirm by hash", "expired");
    checkNonce(c, item, pending);
    funds(c, trans, !item.at("replaces").is_null());
    int64_t ordinal = 0;
    atomic(c.db,
           [&]
           {
               bindHash(c, id, hash);
               ordinal = claim(c, id, hash, retry);
           });
    try
    {
        auto confirmed = c.rpc("eth_sendRawTransaction", J::array({raw}));
        if (!confirmed.is_string() || lower(confirmed) != hash) fail(502, "Node returned the wrong hash", "wrong_hash");
    }
    catch (const Error& e)
    {
        auto msg = lower(e.what());
        if (e.code != "rpc_rejected") throw;
        if (msg.contains("insufficient funds") || msg.contains("doesn't have enough funds"))
        {
            atomic(c.db,
                   [&]
                   {
                       sql(c.db, "UPDATE evm_attempts SET outcome='rejected' WHERE id=? AND ordinal=?", {id, ordinal});
                       if (!retry && status(c, intent(c, id)).at("status") == "unknown") store(c, id, "prepared");
                   });
            fail(409, "Node rejected transaction for insufficient funds", "insufficient_funds");
        }
        if (!msg.contains("already known") && !msg.contains("known transaction:")) throw;
    }
    atomic(c.db,
           [&]
           {
               sql(c.db, "UPDATE evm_attempts SET outcome='accepted' WHERE id=? AND ordinal=?", {id, ordinal});
               if (status(c, intent(c, id)).at("status") == "unknown") store(c, id, "pending", nullptr, true);
               result["status"] = status(c, intent(c, id)).at("status");
           });
    return result;
}
} // namespace
} // namespace tx

void assertCatalogueABI(Context& c, const J& known, const J& block, const string& code)
{
    auto unavailable = []
    { fail(409, "Supply an explicit ABI for this block or use raw data", "abi_version_unknown"); };
    auto height = known.at("block_number");
    if (block.at("number") < height || hashHex(code) != known.at("code_hash").get<string>()) unavailable();
    auto origin = block.at("number") == height ? block : header(c.rpc, height);
    if (origin.at("hash") != known.at("block_hash")) unavailable();
    auto version = versionAt(c, known.at("address"), code, block);
    auto bound = known.value("provenance", J::object());
    if (bound.value("version_status", "") == "unknown") unavailable();
    for (string field : {"implementation", "implementation_code_hash", "beacon"})
        if (version.value(field, J(nullptr)) != bound.value(field, J(nullptr))) unavailable();
}

J callContext(Context& c, const J& b)
{
    fields(b, {"chain_id", "to", "data", "abi", "method", "args", "from", "value", "block"});
    check(b.at("chain_id").is_number() && b.at("chain_id") == c.chainId, "Wrong chain_id");
    auto to = address(b.at("to"));
    auto known = b.contains("data") || b.contains("abi") ? J(nullptr) : deployment(c, to);
    string value = uintQuantity(b.value("value", "0"));
    auto input = tx::calldata(b, known.is_null() ? b.value("abi", J(nullptr)) : known.at("abi"), value != "0x0");
    J trans = {{"to", to}, {"data", input.at("data")}, {"gas", quantity(c.maxGas)}};
    if (b.contains("from")) trans["from"] = address(b.at("from"));
    if (b.contains("value")) trans["value"] = value;
    auto tag = b.value("block", J("latest"));
    if (tag.is_number_float() && tag >= 0 && tag <= 9007199254740991ULL &&
        std::trunc(tag.get<double>()) == tag.get<double>())
        tag = tag.get<uint64_t>();
    check(tag == "latest" || tag == "safe" || tag == "finalized" ||
              (tag.is_number_integer() && tag >= 0 && tag <= 9007199254740991ULL),
          "Invalid block");
    tx::verifyChain(c);
    auto block = header(c.rpc, tag);
    auto code = tx::bytes(
        c.callCode ? c.callCode(to, block) : pinned(c.rpc, "eth_getCode", J::array({to}), block), tx::maxBytes, true);
    if (code == "0x") fail(404, "Address has no contract code at this block", "no_code");
    if (!known.is_null()) assertCatalogueABI(c, known, block, code);
    return {{"tx", trans}, {"block", block}, {"fragment", input.at("fragment")}};
}

J callResult(Context& c, const J& context, const J& raw)
{
    try
    {
        tx::bytes(raw, tx::maxBytes, true);
    }
    catch (const Error&)
    {
        fail(422, "Result invalid or exceeds 128 KiB", "bad_return_data");
    }
    const auto& trans = context.at("tx");
    const auto& block = context.at("block");
    const auto& f = context.at("fragment");
    J result = f.is_null() ? J::array() : abiDecode(f.value("outputs", J::array()), raw);
    return {{"chain_id", c.chainId},
            {"to", trans.at("to")},
            {"block_number", block.at("number")},
            {"block_hash", block.at("hash")},
            {"data", trans.at("data")},
            {"return_data", raw},
            {"result", result}};
}

J transactions(Context& c, const string& path, const J& body)
{
    try
    {
        if (!c.relay && (path == "/prepare" || path == "/send" || (path == "/status" && body.contains("preflight"))))
        {
            if (!row(c.db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='evm_lineage'").is_null() &&
                !row(c.db, "SELECT 1 FROM evm_lineage WHERE hold IS NOT NULL").is_null())
                fail(503, "Reconcile restored wallets before issuing or relaying intents", "recovery_blocked");
            fail(503, "Submission temporarily disabled", "relay_disabled");
        }
        if (path == "/prepare" || path == "/status" || path == "/call")
            if (!body.at("chain_id").is_number() || body.at("chain_id") != c.chainId)
                fail(400, "chain_id differs from configured network", "wrong_network");
        if (path == "/prepare") return tx::prepare(c, body);
        if (path == "/status") return tx::query(c, body);
        if (path == "/send") return tx::send(c, body);
        if (path == "/call")
        {
            auto ctx = callContext(c, body);
            return callResult(c, ctx, pinned(c.rpc, "eth_call", J::array({ctx.at("tx")}), ctx.at("block")));
        }
        if (path == "/confirm")
        {
            fields(body, {"id", "tx_hash"});
            const auto item = tx::intent(c, body.at("id"));
            const auto hash = tx::checkedHash(body.at("tx_hash"));
            if (!item.at("tx_hash").is_null() && item.at("tx_hash").get<string>() != hash)
                fail(409, "Different transaction bound", "intent_conflict");
            return tx::observe(c, item, hash, tx::verifyChain(c, true));
        }
        fail(404, "Unknown route", "not_found");
    }
    catch (const J::exception&)
    {
        fail(400, "Missing or malformed request field");
    }
}
} // namespace dcn::contracts
