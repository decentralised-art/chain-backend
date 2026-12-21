#include "live_calls.hpp"

#include "hex.hpp"
#include "history_internal.hpp"
#include "keccak256.hpp"

#include <algorithm>
#include <vector>

namespace dcn::contracts
{
namespace
{
using execution::hexData;
using execution::numeric;
using execution::safeInteger;

// A report belongs to one source and covers an immutable prefix of a block.
// Only the history index owns canonicality. Its reorg deletes cascade here.
constexpr auto schema = R"SQL(
CREATE TABLE IF NOT EXISTS evm_geth_version (
  chain_id INTEGER PRIMARY KEY, revision INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_geth_blocks (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, source TEXT NOT NULL,
  covered_transactions INTEGER NOT NULL, calls INTEGER NOT NULL, digests TEXT NOT NULL,
  PRIMARY KEY(chain_id,height,source),
  FOREIGN KEY(chain_id,height) REFERENCES evm_history_blocks(chain_id,height) ON DELETE CASCADE
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS evm_geth_calls (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, source TEXT NOT NULL,
  tx_index INTEGER NOT NULL, ordinal INTEGER NOT NULL, parent_ordinal INTEGER, depth INTEGER NOT NULL,
  op TEXT NOT NULL, sender TEXT NOT NULL, target TEXT NOT NULL, selector TEXT,
  success INTEGER NOT NULL, reverted INTEGER NOT NULL,
  PRIMARY KEY(chain_id,height,tx_index,source,ordinal),
  FOREIGN KEY(chain_id,height,source) REFERENCES evm_geth_blocks(chain_id,height,source) ON DELETE CASCADE
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS evm_geth_sender ON evm_geth_calls(chain_id,sender,height DESC,tx_index,source,ordinal);
CREATE INDEX IF NOT EXISTS evm_geth_target ON evm_geth_calls(chain_id,target,height DESC,tx_index,source,ordinal);
CREATE TRIGGER IF NOT EXISTS evm_geth_orphan AFTER DELETE ON evm_geth_blocks
BEGIN
  UPDATE evm_geth_version SET revision=revision+1 WHERE chain_id=OLD.chain_id;
END;
)SQL";

bool natural(const J& value, int64_t limit = safeInteger)
{
    if (value.is_number_unsigned()) return value.get<uint64_t>() <= static_cast<uint64_t>(limit);
    return value.is_number_integer() && value.get<int64_t>() >= 0 && value.get<int64_t>() <= limit;
}

bool sourceValid(const J& source) { return source == "geth_live" || source == "geth_replay"; }

std::string requireHex(const J& value, size_t bytes)
{
    check(hexData(value, bytes), "Invalid Geth report hex value");
    return lower(value.get<std::string>());
}

// Normalizing before hashing makes retries insensitive to casing and object key order.
std::string validateFrames(J& calls, bool success)
{
    static const std::set<std::string> ops = {
        "CALL", "STATICCALL", "DELEGATECALL", "CALLCODE", "CREATE", "CREATE2", "SELFDESTRUCT"};
    std::vector<size_t> stack;
    for (size_t i = 0; i < calls.size(); ++i)
    {
        auto& frame = calls.at(i);
        fields(frame, {"depth", "op", "from", "to", "selector", "success", "reverted"});
        check(frame.size() == 7 && natural(frame.at("depth"), 1025) && frame.at("op").is_string() &&
                  ops.contains(frame.at("op").get_ref<const std::string&>()) && frame.at("success").is_boolean() &&
                  frame.at("reverted").is_boolean(),
              "Invalid Geth call frame");
        auto depth = frame.at("depth").get<size_t>();
        const auto& op = frame.at("op");
        check((depth == 0) == (i == 0) && depth <= stack.size(), "Invalid Geth frame nesting");
        if (!depth) check((op == "CALL" || op == "CREATE") && frame.at("success") == success, "Invalid root frame");

        stack.resize(depth);
        const auto parent = depth ? J(stack.back()) : J(nullptr);
        check(!depth || calls.at(stack.back()).at("op") != "SELFDESTRUCT", "Invalid SELFDESTRUCT child");
        const bool rolledBack =
            frame.at("success") == false || (depth && calls.at(stack.back()).at("reverted") == true);
        check(frame.at("reverted") == rolledBack, "Inconsistent Geth rollback flag");
        frame["from"] = requireHex(frame.at("from"), 20);
        frame["to"] = requireHex(frame.at("to"), 20);
        if (!frame.at("selector").is_null())
        {
            check(op != "CREATE" && op != "CREATE2" && op != "SELFDESTRUCT", "Unexpected selector");
            frame["selector"] = requireHex(frame.at("selector"), 4);
        }
        frame["parent_ordinal"] = parent;
        stack.push_back(i);
    }
    const auto text = calls.dump();
    uint8_t digest[32];
    crypto::Keccak256::getHash(reinterpret_cast<const uint8_t*>(text.data()), text.size(), digest);
    return chain::bytesToHex(digest);
}

J prepareReport(Context& c, J& report)
{
    fields(report, {"version", "chain_id", "height", "hash", "parent", "source", "transactions"});
    check(report.size() == 7 && natural(report.at("version")) && report.at("version") == 1 &&
              natural(report.at("chain_id")) && report.at("chain_id") == c.chainId && natural(report.at("height")) &&
              sourceValid(report.at("source")) && report.at("transactions").is_array() &&
              report.at("transactions").size() <= 32768,
          "Invalid Geth report");
    report["hash"] = requireHex(report.at("hash"), 32);
    report["parent"] = requireHex(report.at("parent"), 32);
    auto& txs = report.at("transactions");
    auto digests = J::array();
    size_t count = 0;
    for (size_t i = 0; i < txs.size(); ++i)
    {
        auto& tx = txs.at(i);
        fields(tx, {"tx_index", "tx_hash", "gas_used", "success", "calls"});
        check(tx.size() == 5 && natural(tx.at("tx_index")) && tx.at("tx_index") == i && natural(tx.at("gas_used")) &&
                  tx.at("success").is_boolean() && tx.at("calls").is_array() && !tx.at("calls").empty(),
              "Invalid transaction or non-contiguous Geth report");
        tx["tx_hash"] = requireHex(tx.at("tx_hash"), 32);
        count += tx.at("calls").size();
        check(count <= 131072, "Too many Geth call frames", 413);
        digests.push_back(validateFrames(tx.at("calls"), tx.at("success").get<bool>()));
    }
    return digests;
}

[[noreturn]] void pending()
{
    fail(409, "History block and receipts must be indexed before importing calls", "live_block_pending");
}

void validateReceipts(Context& c, const J& height, const J& txs)
{
    const auto receipts = rows(c.db,
                               R"SQL(
        SELECT t.tx_index,t.tx_hash,t.success,t.gas_used,substr(t.data,1,10) AS prefix,
               coalesce(r.sender,s.sender) sender, coalesce(r.target,s.target) target,
               coalesce(r.creation,s.creation) creation
        FROM evm_executions t LEFT JOIN evm_trace_selection s USING(chain_id,height,tx_index)
        LEFT JOIN evm_receipt_roots r USING(chain_id,height,tx_index)
        WHERE t.chain_id=? AND t.height=? AND t.tx_index<? ORDER BY t.tx_index
    )SQL",
                               {c.chainId, height, txs.size()});
    if (receipts.size() != txs.size()) pending();
    for (size_t i = 0; i < txs.size(); ++i)
    {
        const auto& tx = txs.at(i);
        const auto& r = receipts.at(i);
        const auto& root = tx.at("calls").at(0);
        const bool create = root.at("op") == "CREATE";
        const bool matched =
            r.at("sender").is_null() || (r.at("sender") == root.at("from") && create == r.at("target").is_null() &&
                                         (create ? r.at("creation").is_null() || r.at("creation") == root.at("to")
                                                 : r.at("target") == root.at("to")));
        const auto selector = !create && hexData(r.at("prefix"), 4) ? r.at("prefix") : J(nullptr);
        if (r.at("tx_index") != i || r.at("tx_hash") != tx.at("tx_hash") ||
            (r.at("success") != 0) != tx.at("success").get<bool>() ||
            r.at("gas_used") != std::to_string(tx.at("gas_used").get<int64_t>()) || root.at("selector") != selector ||
            !matched)
            fail(409, "Geth report disagrees with indexed transaction", "live_receipt_mismatch");
    }
}

J publish(Context& c, const J& report, const J& digests)
{
    const auto& height = report.at("height");
    const auto& source = report.at("source");
    const auto& txs = report.at("transactions");
    auto block = row(c.db,
                     R"SQL(
        SELECT b.hash,b.parent,b.tx_count,coalesce(g.receipts,1) AS receipts
        FROM evm_history_blocks b LEFT JOIN evm_history_gaps g USING(chain_id,height)
        WHERE b.chain_id=? AND b.height=?
    )SQL",
                     {c.chainId, height});
    if (block.is_null() || block.at("receipts") == 0) pending();
    if (block.at("hash") != report.at("hash") || block.at("parent") != report.at("parent"))
        fail(409, "Geth report is not on the indexed chain", "live_block_mismatch");
    const auto total = block.at("tx_count").get<size_t>();
    check(txs.size() <= total && (!txs.empty() || !total), "Invalid Geth prefix length");
    validateReceipts(c, height, txs);

    const auto prior = row(c.db,
                           R"SQL(
        SELECT digests,calls FROM evm_geth_blocks WHERE chain_id=? AND height=? AND source=?
    )SQL",
                           {c.chainId, height, source});
    const auto saved = prior.is_null() ? J::array() : J::parse(prior.at("digests").get_ref<const std::string&>());
    const auto covered = std::max(txs.size(), saved.size());
    for (size_t i = 0; i < std::min(txs.size(), saved.size()); ++i)
        if (saved.at(i) != digests.at(i))
            fail(409, "Conflicting Geth frames for a stored transaction", "live_conflict");
    size_t added = 0;
    for (size_t i = saved.size(); i < txs.size(); ++i)
        added += txs.at(i).at("calls").size();
    const auto count = added + (prior.is_null() ? 0u : prior.at("calls").get<size_t>());
    if (prior.is_null() || added)
    {
        // Appending beyond a reader's high-water mark cannot change its pages.
        sql(c.db,
            R"SQL(
          UPDATE evm_geth_version SET revision=revision+1 WHERE chain_id=?
          AND EXISTS(SELECT 1 FROM evm_geth_blocks WHERE chain_id=? AND height>=?)
        )SQL",
            {c.chainId, c.chainId, height});
        sql(c.db,
            R"SQL(
          INSERT INTO evm_geth_blocks(chain_id,height,source,covered_transactions,calls,digests) VALUES (?,?,?,?,?,?)
          ON CONFLICT(chain_id,height,source) DO UPDATE SET
          covered_transactions=excluded.covered_transactions,calls=excluded.calls,digests=excluded.digests
        )SQL",
            {c.chainId, height, source, covered, count, digests.dump()});

        // Bind one array at a time. The mutation shares the receipt check's write transaction.
        for (size_t i = saved.size(); i < txs.size(); ++i)
            sql(c.db,
                R"SQL(
              INSERT INTO evm_geth_calls
              (chain_id,height,source,tx_index,ordinal,parent_ordinal,depth,op,sender,target,selector,success,reverted)
              SELECT ?,?,?,?,key,value->>'$.parent_ordinal',value->>'$.depth',value->>'$.op',
                     value->>'$.from',value->>'$.to',value->>'$.selector',value->>'$.success',value->>'$.reverted'
              FROM json_each(?)
            )SQL",
                {c.chainId, height, source, i, txs.at(i).at("calls").dump()});
    }

    return {{"chain_id", c.chainId},
            {"height", height},
            {"hash", block.at("hash")},
            {"source", source},
            {"tx_count", total},
            {"covered_transactions", covered},
            {"block_complete", covered == total},
            {"calls", count},
            {"inserted_transactions", covered - saved.size()},
            {"inserted_calls", added},
            {"evidence", "operator_reported"},
            {"complete", false}};
}

J page(Context& c, const J& q)
{
    fields(q,
           {"chain_id",
            "height",
            "source",
            "address",
            "direction",
            "tx_hash",
            "from_block",
            "to_block",
            "limit",
            "cursor"});
    check(numeric(q, "chain_id", -1) == c.chainId, "Invalid chain_id");
    check(q.contains("address") || q.contains("tx_hash") || q.contains("height"),
          "Provide an address, tx_hash, or height");
    check(!q.contains("height") || (!q.contains("from_block") && !q.contains("to_block")),
          "Choose a height or a block range");
    const auto direction = q.value("direction", J("in"));
    check((direction == "in" || direction == "out") && (!q.contains("direction") || q.contains("address")),
          "Invalid call direction");
    const auto specific = numeric(q, "height", -1);
    auto first = numeric(q, "from_block", specific < 0 ? 0 : specific);
    auto last = numeric(q, "to_block", specific < 0 ? safeInteger : specific);
    const auto limit = numeric(q, "limit", 100);
    check(first <= last && limit >= 1 && limit <= 1000, "Invalid page size or block interval");

    const auto scope = q.contains("address") ? J(requireHex(q.at("address"), 20)) : J(nullptr);
    const auto hash = q.contains("tx_hash") ? J(requireHex(q.at("tx_hash"), 32)) : J(nullptr);
    const auto source = q.value("source", J(nullptr));
    check(!q.contains("source") || sourceValid(source), "Invalid Geth source");
    const auto binding = J::array({1, c.chainId, first, last, scope, direction, hash, source});
    const auto version = row(c.db,
                             R"SQL(
        SELECT revision,coalesce((SELECT max(height) FROM evm_geth_blocks WHERE chain_id=?),-1) latest
        FROM evm_geth_version WHERE chain_id=?
    )SQL",
                             {c.chainId, c.chainId});
    J after = nullptr;
    last = std::min(last, version.at("latest").get<int64_t>());
    if (q.contains("cursor"))
    {
        const auto& cursor = q.at("cursor");
        check(cursor.is_string() && cursor.get_ref<const std::string&>().size() <= 768, "Invalid Geth cursor");
        auto key = J::parse(unbase64url(cursor.get<std::string>()), nullptr, false);
        check(key.is_array() && key.size() == 7 && key.at(0) == binding && natural(key.at(1)) && natural(key.at(2)) &&
                  natural(key.at(3)) && natural(key.at(4)) && sourceValid(key.at(5)) && natural(key.at(6)) &&
                  key.at(3) >= first && key.at(3) <= key.at(2),
              "Invalid Geth cursor or changed filters");
        if (key.at(1) != version.at("revision") || key.at(2) > last)
            fail(409, "Geth call index changed. Restart the query.", "stale_cursor");
        last = key.at(2).get<int64_t>();
        after = std::move(key);
    }
    const auto upper = last;
    J result = {{"chain_id", c.chainId},
                {"evidence", "operator_reported"},
                {"complete", false},
                {"items", J::array()},
                {"next_cursor", nullptr}};
    if (specific >= 0 || !hash.is_null()) result["blocks"] = J::array();
    J index = nullptr;
    if (!hash.is_null())
    {
        const auto tx =
            row(c.db, "SELECT height,tx_index FROM evm_executions WHERE chain_id=? AND tx_hash=?", {c.chainId, hash});
        if (tx.is_null() || tx.at("height") < first || tx.at("height") > last) return result;
        first = last = tx.at("height").get<int64_t>();
        index = tx.at("tx_index");
    }
    if (first > last) return result;

    if (result.contains("blocks"))
    {
        auto blocks = rows(c.db,
                           R"SQL(
            SELECT g.height,b.hash,g.source,b.tx_count,g.covered_transactions,
                   (g.covered_transactions=b.tx_count) block_complete,g.calls
            FROM evm_geth_blocks g JOIN evm_history_blocks b USING(chain_id,height)
            WHERE g.chain_id=? AND g.height=? AND (? IS NULL OR g.source=?) ORDER BY g.source
        )SQL",
                           {c.chainId, first, source, source});
        for (auto& block : blocks)
            block["block_complete"] = block.at("block_complete") != 0;
        result["blocks"] = std::move(blocks);
    }

    std::string query = R"SQL(
        SELECT f.height,b.hash,f.source,t.tx_hash,f.tx_index,f.ordinal,f.parent_ordinal,f.depth,
               f.op,f.sender AS "from",f.target AS "to",f.selector,f.success,f.reverted,
               (g.covered_transactions=b.tx_count) block_complete
        FROM evm_geth_calls f
        JOIN evm_history_blocks b USING(chain_id,height)
        JOIN evm_geth_blocks g USING(chain_id,height,source)
        JOIN evm_executions t USING(chain_id,height,tx_index)
        WHERE f.chain_id=? AND f.height BETWEEN ? AND ?
    )SQL";
    J args = J::array({c.chainId, first, last});
    if (!scope.is_null())
    {
        query += direction == "in" ? " AND f.target=?" : " AND f.sender=?";
        args.push_back(scope);
    }
    if (!index.is_null())
    {
        query += " AND f.tx_index=?";
        args.push_back(index);
    }
    if (!source.is_null())
    {
        query += " AND f.source=?";
        args.push_back(source);
    }
    if (!after.is_null())
    {
        query += " AND f.height<=? AND (f.height<? OR (f.tx_index,f.source,f.ordinal)>(?,?,?))";
        args.push_back(after.at(3));
        for (size_t i = 3; i <= 6; ++i)
            args.push_back(after.at(i));
    }
    query += " ORDER BY f.height DESC,f.tx_index,f.source,f.ordinal LIMIT ?";
    args.push_back(limit + 1);
    auto items = rows(c.db, query, args);
    if (items.size() > static_cast<size_t>(limit))
    {
        items.erase(items.end() - 1);
        const auto& tail = items.back();
        result["next_cursor"] = base64url(J::array({binding,
                                                    version.at("revision"),
                                                    upper,
                                                    tail.at("height"),
                                                    tail.at("tx_index"),
                                                    tail.at("source"),
                                                    tail.at("ordinal")})
                                              .dump());
    }
    for (auto& item : items)
        for (auto* flag : {"success", "reverted", "block_complete"})
            item[flag] = item.at(flag) != 0;
    result["items"] = std::move(items);
    return result;
}
} // namespace

void initLiveCalls(Context& c)
{
    atomic(c.db,
           [&]
           {
               sql(c.db, schema);
               sql(c.db, "INSERT OR IGNORE INTO evm_geth_version VALUES(?,0)", {c.chainId});
           });
}

J liveCalls(Context& c, const std::string& method, const J& request)
{
    if (method == "POST")
    {
        auto report = request;
        auto digests = prepareReport(c, report);
        J result;
        atomic(c.db, [&] { result = publish(c, report, digests); });
        return result;
    }
    if (method != "GET") fail(405, "Unsupported method", "bad_method");

    // A read-only recovery snapshot may predate any live reports.
    if (row(c.db, "SELECT name FROM sqlite_master WHERE type='table' AND name='evm_geth_version'").is_null())
        fail(503, "Geth call index unavailable in this snapshot", "live_unavailable");
    sql(c.db, "SAVEPOINT geth_page");
    try
    {
        auto result = page(c, request);
        sql(c.db, "RELEASE geth_page");
        return result;
    }
    catch (...)
    {
        sqlite3_exec(c.db, "ROLLBACK TO geth_page; RELEASE geth_page", nullptr, nullptr, nullptr);
        throw;
    }
}
} // namespace dcn::contracts
