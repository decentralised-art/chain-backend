#include "demand.hpp"

#include "history_internal.hpp"
#include "parity_traces.hpp"
#include "quality.hpp"
#include "rpc_budget.hpp"
#include "tx_internal.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <thread>

namespace dcn::contracts
{
namespace
{
// Sparse observations have no contiguous history cursor. A scope, including a
// negative result, is replaced as a unit. Never merge paths across providers.
constexpr auto schema = R"SQL(
CREATE TABLE IF NOT EXISTS evm_demand_scopes (
  id INTEGER PRIMARY KEY AUTOINCREMENT, chain_id INTEGER NOT NULL,
  first INTEGER NOT NULL, last INTEGER NOT NULL, anchor_hash TEXT NOT NULL,
  source TEXT NOT NULL, account TEXT NOT NULL, direction TEXT NOT NULL,
  recorded_at INTEGER NOT NULL, frames INTEGER NOT NULL,
  UNIQUE(chain_id,first,last,source,account,direction)
);
CREATE INDEX IF NOT EXISTS evm_demand_anchor ON evm_demand_scopes(chain_id,last);
CREATE TABLE IF NOT EXISTS evm_demand_dual (
  scope_id INTEGER PRIMARY KEY REFERENCES evm_demand_scopes(id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS evm_demand_items (
  scope_id INTEGER NOT NULL REFERENCES evm_demand_scopes(id) ON DELETE CASCADE,
  ordinal INTEGER NOT NULL, tx_hash TEXT NOT NULL, sender TEXT NOT NULL, target TEXT, frame TEXT NOT NULL,
  PRIMARY KEY(scope_id,ordinal)
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS evm_demand_in ON evm_demand_items(scope_id,target,ordinal);
CREATE INDEX IF NOT EXISTS evm_demand_out ON evm_demand_items(scope_id,sender,ordinal);
CREATE INDEX IF NOT EXISTS evm_demand_tx ON evm_demand_items(scope_id,tx_hash,ordinal);
CREATE INDEX IF NOT EXISTS evm_demand_position ON evm_demand_items(
    (frame->>'$.height'),(frame->>'$.tx_index'),(frame->>'$.trace_address')
);
)SQL";

struct Query
{
    int64_t first, last, limit;
    std::string account, direction, method, tx, proxyAddress;
    bool refresh, verify;
    J cursor, binding;
    Query(Context& c, const J& body, bool post)
    {
        fields(body, {"chain_id", "height", "from_block", "to_block", "address", "direction", "method",
                      "limit", "cursor", "tx_hash", "refresh", "verify_traces", "proxy_address"});
        auto integer = [&](const std::string& field, int64_t fallback) -> int64_t
        {
            if (!post) return execution::numeric(body, field, fallback);
            if (!body.contains(field)) return fallback;
            const auto& n = body.at(field);
            check(n.is_number_integer() && n >= 0 && n.get<uint64_t>() <= execution::safeInteger, "Invalid " + field);
            return n.get<int64_t>();
        };
        check(integer("chain_id", -1) == c.chainId, "Wrong chain");
        if (body.contains("height"))
        {
            check(!body.contains("from_block") && !body.contains("to_block"), "Choose height or range");
            first = last = integer("height", -1);
        }
        else
        {
            first = integer("from_block", -1);
            last = integer("to_block", -1);
            check(body.contains("address"), "An address is required for a range");
        }
        check(first >= 0 && first <= last && last - first < 2048, "Expected 1-2048 blocks");
        if (body.contains("address"))
        {
            account = address(body.at("address"));
            direction = body.value("direction", "");
            if (!body.contains("direction")) direction = "in";
            check(direction == "in" || direction == "out", "Invalid direction");
        }
        else check(!body.contains("direction"), "Direction requires an address");
        method = body.value("method", "");
        check(!body.contains("method") || (method == "trace_block" && first == last) ||
                  (method == "trace_filter" && !account.empty()), "Invalid method for scope");
        if (body.contains("tx_hash"))
        {
            check(execution::hexData(body.at("tx_hash"), 32), "Invalid transaction hash");
            tx = lower(body.at("tx_hash"));
        }
        limit = integer("limit", 100);
        check(limit >= 1 && limit <= 500, "Expected limit 1-500");
        check(!body.contains("refresh") || (post && body.at("refresh").is_boolean()), "Invalid refresh flag");
        refresh = body.value("refresh", false);
        check(!body.contains("verify_traces") || (post && body.at("verify_traces").is_boolean()),
              "Expected a boolean verify_traces for POST");
        verify = body.value("verify_traces", false);
        if (body.contains("proxy_address"))
        {
            check(post && body.at("proxy_address").is_string(), "Expected a proxy_address for POST");
            proxyAddress = address(body.at("proxy_address"));
        }
        binding = J::array({1, c.chainId, first, last, account, direction, method, tx});
        if (body.contains("cursor"))
        {
            const auto& token = body.at("cursor");
            check(!post && token.is_string() && token.get_ref<const std::string&>().size() <= 512,
                  "Only GET accepts a cursor");
            cursor = J::parse(unbase64url(token.get_ref<const std::string&>()), nullptr, false);
            check(cursor.is_array() && cursor.size() == 3 && cursor.at(0) == binding &&
                      cursor.at(1).is_number_unsigned() && cursor.at(1) <= execution::safeInteger &&
                      cursor.at(2).is_number_unsigned() && cursor.at(2) <= 65536, "Invalid cursor or changed filters");
        }
    }

    std::string source() const
    {
        if (!method.empty()) return method;
        return account.empty() ? "trace_block" : "trace_filter";
    }
};

J lookup(Context& c, const Query& q)
{
    // A block report can answer address queries. The opposite is never safe.
    const bool tracked = !row(c.db, "SELECT 1 FROM sqlite_schema WHERE name='evm_demand_dual'").is_null();
    const std::string compared = tracked ? "EXISTS(SELECT 1 FROM evm_demand_dual WHERE scope_id=s.id)" : "0";
    return row(c.db, "SELECT s.*," + compared + R"SQL( AS verified FROM evm_demand_scopes s
            WHERE chain_id=? AND first=? AND last=? AND (?=0 OR verified=1)
            AND (source='trace_block' OR (account=? AND direction=?))
            AND (?='' OR source=?) AND (? IS NULL OR id=?)
        ORDER BY id DESC LIMIT 1
    )SQL", {c.chainId, q.first, q.last, q.verify, q.account, q.direction, q.method, q.method,
            q.cursor, q.cursor.is_null() ? J(nullptr) : q.cursor.at(1)});
}

J page(Context& c, const Query& q, bool hit, bool checked)
{
    auto scope = lookup(c, q);
    if (scope.is_null())
    {
        if (!q.cursor.is_null()) fail(409, "Snapshot expired, restart the query", "stale_cursor");
        fail(404, "Requested scope is not cached", "not_indexed");
    }
    const auto& id = scope.at("id");
    J result = {{"chain_id", c.chainId}, {"from_block", q.first}, {"to_block", q.last},
                {"anchor_hash", scope.at("anchor_hash")}, {"recorded_at", scope.at("recorded_at")},
                {"trace_verification", scope.at("verified") == 1 ? "dual" : "single"},
                {"source", scope.at("source")}, {"cache_hit", hit}, {"checked", checked},
                {"evidence", "provider_reported"}, {"complete", false}, {"items", J::array()},
                {"next_cursor", nullptr}};
    std::string stmt = "SELECT ordinal,frame FROM evm_demand_items WHERE scope_id=? AND ordinal>?";
    J args = J::array({id, q.cursor.is_null() ? J(-1) : q.cursor.at(2)});
    if (!q.account.empty())
    {
        stmt += q.direction == "in" ? " AND target=?" : " AND sender=?";
        args.push_back(q.account);
    }
    if (!q.tx.empty())
    {
        stmt += " AND tx_hash=?";
        args.push_back(q.tx);
    }
    args.push_back(q.limit + 1);
    auto matches = rows(c.db, stmt + " ORDER BY ordinal LIMIT ?", args);
    if (matches.size() > static_cast<size_t>(q.limit))
    {
        matches.erase(matches.end() - 1);
        result["next_cursor"] = base64url(J::array({q.binding, id, matches.back().at("ordinal")}).dump());
    }
    for (const auto& entry : matches)
    {
        auto frame = J::parse(entry.at("frame").get_ref<const std::string&>());
        frame["evidence_id"] = demandEvidenceId(c.chainId, frame);
        result["items"].push_back(std::move(frame));
    }
    return result;
}

J readBlock(Context& c, int64_t height)
{
    auto read = [&](const Rpc& node)
    {
        auto raw = node("eth_getBlockByNumber", J::array({quantity(height), false}));
        if (!raw.is_object() || !raw.contains("number") || number(raw.at("number")) != static_cast<uint64_t>(height) ||
            !raw.contains("hash") || !execution::hexData(raw.at("hash"), 32) ||
            !raw.contains("transactions") || !raw.at("transactions").is_array() ||
            raw.at("transactions").size() > 32768)
            fail(502, "Block identity unavailable", "block_unavailable");
        std::set<std::string> seen;
        for (auto& tx : raw.at("transactions"))
        {
            if (!execution::hexData(tx, 32) || !seen.insert(lower(tx)).second)
                fail(502, "Invalid transaction list", "bad_rpc_data");
            tx = lower(tx);
        }
        return J {{"number", height}, {"hash", lower(raw.at("hash"))},
                  {"transactions", std::move(raw.at("transactions"))}};
    };
    J block = read(c.rpc);
    if (c.reference && read(c.reference) != block)
        fail(503, "Block or transaction order differs between nodes", "provider_disagreement");
    return block;
}

void invalidate(Context& c, int64_t height, const J& hash)
{
    // A changed anchor also invalidates later snapshots that may descend from it.
    // A sparse range may contain this height as an interior match.
    if (!row(c.db, R"SQL(
        SELECT 1 FROM evm_proxy_samples WHERE chain_id=?1 AND height=?2 AND hash<>?3
        UNION ALL
        SELECT 1 FROM evm_demand_scopes WHERE chain_id=?1 AND last=?2 AND anchor_hash<>?3
        UNION ALL
        SELECT 1 FROM evm_demand_items i CROSS JOIN evm_demand_scopes s
         WHERE (i.frame->>'$.height')=?2 AND (i.frame->>'$.hash')<>?3
               AND s.id=i.scope_id AND s.chain_id=?1 AND s.last>?2
         LIMIT 1
    )SQL", {c.chainId, height, hash}).is_null())
        atomic(c.db, [&]
        {
            sql(c.db, "DELETE FROM evm_demand_scopes WHERE chain_id=? AND last>=?", {c.chainId, height});
            sql(c.db, "DELETE FROM evm_proxy_samples WHERE chain_id=? AND height>=?", {c.chainId, height});
        });
}

J report(Context& c, const Query& q, const J& block)
{
    if (q.first == q.last)
    {
        const auto method = q.source();
        auto frames = fetchTraces(c, method, block, method == "trace_block" ? "" : q.account, q.direction, q.verify);
        for (auto& frame : frames)
        {
            frame["height"] = q.last;
            frame["hash"] = block.at("hash");
        }
        return frames;
    }
    return fetchTraceRange(c, q.first, q.last, q.account, q.direction, q.verify);
}

J load(Context& c, const Query& q, const J& block)
{
    auto frames = report(c, q, block);
    if (q.verify)
    {
        RpcBudget::checkpoint();
        Context control = c;
        control.rpc = c.reference;
        // Each provider starts at page zero. Parity decoding orders frames by canonical
        // position and normalizes addresses, operation names, selectors and rollback.
        try
        {
            if (report(control, q, block) != frames)
                fail(409, "Trace reports disagree on the requested scope", "trace_disagreement");
        }
        catch (const Error& e)
        {
            if (e.code == "trace_unavailable")
                fail(503, "Reference does not support the requested trace method", "trace_reference_unavailable");
            throw;
        }
        // Calldata and child-count comparisons are local to the two provider reports.
        for (auto& frame : frames)
        {
            frame.erase("_payload");
            frame.erase("_children");
        }
    }
    if (q.first == q.last) return frames;
    std::set<int64_t> heights;
    for (const auto& frame : frames)
        heights.insert(frame.at("height").get<int64_t>());
    if (heights.size() > 64) fail(413, "Narrow the range to at most 64 matching blocks", "trace_limit");
    // Only the requested end and actual hits require transaction lists.
    J earlier;
    int64_t prior = -1;
    for (const auto& frame : frames)
    {
        const auto n = frame.at("height").get<int64_t>();
        if (n != q.last && n != prior) earlier = readBlock(c, n);
        prior = n;
        const auto& hdr = n == q.last ? block : earlier;
        const auto& txs = hdr.at("transactions");
        const auto i = frame.at("tx_index").get<size_t>();
        if (frame.at("hash") != hdr.at("hash") || i >= txs.size() || txs.at(i) != frame.at("tx_hash"))
            fail(502, "Trace disagrees with canonical block", "trace_invalid");
    }
    return frames;
}

void save(Context& c, const Query& q, const J& anchor, const J& frames, const J& sample, int maxScopes)
{
    RpcBudget::checkpoint();
    const auto source = q.source();
    const auto account = source == "trace_filter" ? q.account : "";
    const auto direction = source == "trace_filter" ? q.direction : "";
    const auto data = frames.dump();
    if (data.size() > execution::blockBudget) fail(413, "Narrow this request", "trace_limit");
    atomic(c.db, [&]
    {
        // Check the earlier, independently verified hits before publishing the new range.
        int64_t previous = -1;
        if (q.first != q.last)
            for (const auto& frame : frames)
            {
                const auto n = frame.at("height").get<int64_t>();
                if (n != q.last && n != previous) invalidate(c, n, frame.at("hash"));
                previous = n;
            }
        sql(c.db, "DELETE FROM evm_demand_scopes WHERE chain_id=? AND first=? AND last=? AND source=? "
                  "AND account=? AND direction=?", {c.chainId, q.first, q.last, source, account, direction});
        sql(c.db, R"SQL(
            INSERT INTO evm_demand_scopes(chain_id,first,last,anchor_hash,source,account,direction,recorded_at,frames)
            VALUES(?,?,?,?,?,?,?,unixepoch(),?)
        )SQL", {c.chainId, q.first, q.last, anchor, source, account, direction, frames.size()});
        const int64_t id = sqlite3_last_insert_rowid(c.db);
        if (q.verify) sql(c.db, "INSERT INTO evm_demand_dual(scope_id) VALUES(?)", {id});
        saveProxy(c, sample);
        sql(c.db, R"SQL(
            INSERT INTO evm_demand_items(scope_id,ordinal,tx_hash,sender,target,frame)
            SELECT ?, key, value->>'$.tx_hash',value->>'$.from',value->>'$.to',value FROM json_each(?)
        )SQL", {id, data});

        // A position is unique even if reports disagree on the sender or target. Resolve
        // conflicts before the row can become visible in either address index. A filtered
        // frame can lack ancestor rollback information, so null is compatible with a verdict.
        if (!row(c.db, R"SQL(
            SELECT 1 FROM evm_demand_items a
              CROSS JOIN evm_demand_items b
              CROSS JOIN evm_demand_scopes s
             WHERE a.scope_id=? AND b.scope_id<>a.scope_id
               AND (b.frame->>'$.height')=(a.frame->>'$.height')
               AND (b.frame->>'$.tx_index')=(a.frame->>'$.tx_index')
               AND (b.frame->>'$.trace_address')=(a.frame->>'$.trace_address')
               AND s.id=b.scope_id AND s.chain_id=?
               AND (json_remove(a.frame,'$.reverted')<>json_remove(b.frame,'$.reverted')
                    OR (a.frame->>'$.reverted')<>(b.frame->>'$.reverted'))
             LIMIT 1
        )SQL", {id, c.chainId}).is_null())
            fail(409, "Trace conflicts with a retained observation", "evidence_conflict");

        sql(c.db, R"SQL(
            DELETE FROM evm_demand_scopes WHERE id IN (
              SELECT id FROM (
                SELECT id,row_number() OVER (ORDER BY id DESC) position,
                       sum(frames) OVER (ORDER BY id DESC) total
                FROM evm_demand_scopes WHERE chain_id=?
              ) WHERE position>? OR total>500000
            )
        )SQL", {c.chainId, maxScopes});
        RpcBudget::checkpoint();
    });
}

bool installed(Context& c)
{
    return !row(c.db, "SELECT name FROM sqlite_master WHERE type='table' AND name='evm_demand_scopes'").is_null();
}

bool refreshScope(Context& c, Query& q, int maxScopes, const TraceObservation& observe)
{
    if (q.verify && !c.reference)
        fail(503, "Independent trace reference required", "trace_reference_unavailable");
    const auto tipHeight = tx::verifyChain(c, true);
    if (static_cast<uint64_t>(q.last) > tipHeight)
        fail(409, "Requested block is not confirmed", "not_confirmed");
    const auto block = readBlock(c, q.last);
    const auto& anchor = block.at("hash");
    invalidate(c, q.last, anchor);
    const bool hit = !q.refresh && !lookup(c, q).is_null();
    if (hit && q.proxyAddress.empty()) return true;

    J frames, sample;
    try
    {
        if (!hit) frames = load(c, q, block);
        sample = sampleProxy(c, q.proxyAddress, q.last, anchor);
        const auto checked = readBlock(c, q.last);
        if (checked.at("hash") != anchor)
        {
            invalidate(c, q.last, checked.at("hash"));
            fail(409, "Block changed during trace", "reorg");
        }
        if (checked.at("transactions") != block.at("transactions"))
            fail(502, "Transaction list changed for the same block hash", "bad_rpc_data");
    }
    catch (const Error& e)
    {
        if (!hit && observe && e.code != "job_cancelled" && e.code != "job_store_unavailable" &&
            e.code != "job_budget_exceeded" && !e.code.starts_with("team_"))
            observe(q.source(), e.code);
        throw;
    }
    if (hit)
    {
        atomic(c.db, [&]
        {
            saveProxy(c, sample);
            RpcBudget::checkpoint();
        });
        return true;
    }
    if (observe) observe(q.source(), {});
    save(c, q, anchor, frames, sample, maxScopes);
    // An explicit refresh selects the requested source even when a
    // different cached provider method could also answer the query.
    q.method = q.source();
    return false;
}
} // namespace

J demandReadiness(Context& c, int64_t height, bool fixedSample)
{
    const auto block = readBlock(c, height);
    J status = J::object(), frames = J::array();
    for (const std::string method : {"trace_block", "trace_filter"})
    {
        J item = {{"available", false}, {"height", height}};
        try
        {
            if (method == "trace_block")
                frames = fetchTraces(c, method, block, "", "");
            else
                probeTraceFilter(c, block, frames);
            if (fixedSample && frames.empty())
                fail(502, "Configured trace probe has no verified transactions", "trace_invalid");
            item["available"] = true;
        }
        catch (const Error& e)
        {
            item["reason"] = e.code == "trace_unavailable" ? "rpc_method_unavailable" : e.code;
            if (e.retryAfterSeconds > 0) item["retry_after_seconds"] = e.retryAfterSeconds;
        }
        status[method] = std::move(item);
    }
    // Both methods were sampled on the same block. Discard both outcomes if it changed.
    if (status.at("trace_block").at("available") == true && status.at("trace_filter").at("available") == true &&
        readBlock(c, height) != block)
        fail(409, "Probe block changed during trace", "reorg");
    return status;
}

std::string demandKey(Context& c, const J& request)
{
    const Query q(c, request, true);
    auto key = J::array({q.binding, q.limit, q.refresh});
    if (q.verify || !q.proxyAddress.empty()) key.push_back(J::array({q.verify, q.proxyAddress}));
    return key.dump();
}

void initDemand(Context& c)
{
    atomic(c.db, [&]
    {
        sql(c.db, schema);
        initQuality(c);
    });
}

J demandStats(Context& c)
{
    if (!installed(c)) return {{"scopes", 0}, {"frames", 0}};
    return row(c.db, "SELECT count(*) scopes, coalesce(sum(frames),0) frames FROM evm_demand_scopes WHERE chain_id=?",
               {c.chainId});
}

J demandIndex(Context& c, const std::string& method, const J& request, int maxScopes, const TraceObservation& observe)
{
    const bool post = method == "POST";
    check(post || method == "GET", "Invalid method", 405);
    Query q(c, request, post);
    if (!installed(c)) fail(503, "This snapshot has no on-demand index", "demand_unavailable");
    bool hit = true;
    if (post)
    {
        try
        {
            hit = refreshScope(c, q, maxScopes, observe);
        }
        catch (const Error& e)
        {
            // Restart from chain identity and page zero once. Never mix pages
            // across attempts or replay a rate limit, budget or consistency fault.
            if (e.code != "rpc_timeout" && e.code != "node_unavailable") throw;
            for (int i = 0; i < 4; ++i)
            {
                RpcBudget::checkpoint();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            RpcBudget::checkpoint();
            hit = refreshScope(c, q, maxScopes, observe);
        }
    }
    sql(c.db, "SAVEPOINT demand_snapshot");
    try
    {
        auto result = page(c, q, hit, post);
        sql(c.db, "RELEASE demand_snapshot");
        return result;
    }
    catch (...)
    {
        sqlite3_exec(c.db, "ROLLBACK TO demand_snapshot; RELEASE demand_snapshot", nullptr, nullptr, nullptr);
        throw;
    }
}
} // namespace dcn::contracts
