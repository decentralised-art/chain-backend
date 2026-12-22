#include "demand.hpp"
#include "graph_internal.hpp"
#include "quality.hpp"
#include "history_internal.hpp"
#include "sqlite/statement.hpp"
#include "tx_internal.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <tuple>
#include <vector>

namespace dcn::contracts
{
std::string demandEvidenceId(int64_t chain, const J& frame)
{
    // The position belongs to the execution, not to the cache entry or the querying party.
    return "0x" + tx::digest(J::array({"dcn-evm-frame-v1", chain, frame.at("hash"),
                                        frame.at("tx_hash"), frame.at("trace_address")}));
}

namespace
{
constexpr int64_t maxFrames = 32768, maxVertices = 512;

void inconsistent()
{
    fail(409, "Conflicting reports in the requested interval. Refresh the relevant scopes", "evidence_conflict");
}

struct Traversal
{
    Context& c;
    std::string root, direction;
    bool graph, details = false;
    J quality;
    std::string compared = "0";
    int64_t first, last, depth, limit;
    int64_t remaining = maxFrames;
    size_t bytes = execution::blockBudget;
    std::map<int64_t, std::string> hashes;
    std::map<std::pair<int64_t, int64_t>, std::string> transactions;
    std::string binding, revision;
    int64_t skip = 0;

    Traversal(Context& ctx, std::string account, const J& q, bool edges)
        : c(ctx), root(std::move(account)), direction(q.value("direction", "out")), graph(edges)
    {
        if (graph)
            fields(q, {"chain_id", "scope", "direction", "from_block", "to_block", "limit", "cursor", "depth", "quality"});
        else
        {
            fields(q, {"chain_id", "scope", "direction", "from_block", "to_block", "limit", "cursor", "kind"});
            check(q.value("kind", "call") == "call", "Demand observations only support kind=call");
        }
        check(q.at("scope") == "demand" && execution::numeric(q, "chain_id", -1) == c.chainId, "Invalid chain or scope");
        check(direction == "in" || direction == "out", "Invalid direction");
        first = execution::numeric(q, "from_block", -1);
        last = execution::numeric(q, "to_block", -1);
        depth = execution::numeric(q, "depth", 1);
        limit = execution::numeric(q, "limit", 50);
        check(first >= 0 && last >= first && last - first < 2048, "Supply an inclusive range of 1-2048 blocks");
        check(depth >= 1 && depth <= 8 && limit >= 1 && limit <= (graph ? 500 : 200), "Invalid depth or page size");
        binding = tx::digest(J::array({"demand-v1", c.project, c.chainId, graph, root, direction, first, last, depth}));
        details = graph && graph_detail::queryFlag(q, "quality");
        if (details) binding = tx::digest(J::array({binding, "quality-v1"}));
        if (q.contains("cursor"))
        {
            const auto& cursor = q.at("cursor");
            check(cursor.is_string() && cursor.get_ref<const std::string&>().size() <= 512, "Invalid cursor");
            const auto token = J::parse(unbase64url(cursor.get_ref<const std::string&>()), nullptr, false);
            check(token.is_array() && token.size() == 3 && token.at(0) == binding && token.at(1).is_string() &&
                      token.at(1).get_ref<const std::string&>().size() == binding.size() &&
                      token.at(2).is_number_unsigned() && token.at(2) > 0 && token.at(2) <= maxFrames, "Invalid cursor or changed filters");
            revision = token.at(1);
            skip = token.at(2);
        }
    }

    void pin(int64_t height, const std::string& hash)
    {
        if (hashes.try_emplace(height, hash).first->second != hash) inconsistent();
    }

    std::string coverage()
    {
        if (row(c.db, "SELECT 1 FROM sqlite_schema WHERE name='evm_demand_scopes'").is_null())
            fail(503, "This snapshot has no on-demand index", "demand_unavailable");
        if (details)
        {
            quality = readQuality(c, root, direction, first, last);
            for (const auto& point : quality.at("proxy_history")) pin(point.at("block_number"), point.at("block_hash"));
            for (const auto& edge : quality.at("static_edges"))
                if (edge.at("block_number") >= first) pin(edge.at("block_number"), edge.at("block_hash"));
            if (!row(c.db, "SELECT 1 FROM sqlite_schema WHERE name='evm_demand_dual'").is_null())
                compared = "EXISTS(SELECT 1 FROM evm_demand_dual WHERE scope_id=s.id)";
        }
        // Preserve the legacy scope digest for cursors issued by the previous release.
        const auto extra = details ? ",recorded_at," + compared + " AS verified" : "";
        auto scopes = rows(c.db, "SELECT id,first,last,anchor_hash,account,direction,source" +
                                 extra + R"SQL( FROM evm_demand_scopes s
             WHERE chain_id=? AND last>=? AND first<=? ORDER BY id
        )SQL", {c.chainId, first, last});
        auto current = tx::digest(scopes);
        if (details)
        {
            J version;
            if (!row(c.db, "SELECT 1 FROM sqlite_schema WHERE name='evm_source_units'").is_null())
                version = row(c.db, "SELECT (SELECT max(rowid) FROM evm_source_units) AS units,"
                                    "(SELECT max(rowid) FROM evm_provenance) AS deployments");
            current = tx::digest(J::array({current, quality, version}));
        }
        if (!revision.empty() && revision != current)
            fail(409, "Demand reports changed. Restart traversal", "stale_cursor");
        revision = current;
        std::vector<bool> covered(static_cast<size_t>(last - first + 1));
        std::vector<bool> dual(covered.size());
        for (const auto& scope : scopes)
        {
            const auto end = scope.at("last").get<int64_t>();
            pin(end, scope.at("anchor_hash"));
            if (scope.at("source") == "trace_block" ||
                (scope.at("account") == root && scope.at("direction") == direction))
            {
                const auto begin = std::max(first, scope.at("first").get<int64_t>());
                const auto stop = std::min(last, end) - first + 1;
                std::fill(covered.begin() + (begin - first), covered.begin() + stop, true);
                if (details)
                {
                    if (scope.at("verified") == 1) std::fill(dual.begin() + (begin - first), dual.begin() + stop, true);
                    const auto& time = scope.at("recorded_at");
                    auto& oldest = quality.at("first_checked_at");
                    auto& latest = quality.at("last_checked_at");
                    if (oldest.is_null() || time < oldest) oldest = time;
                    if (latest.is_null() || time > latest) latest = time;
                }
            }
        }
        const auto count = std::count(covered.begin(), covered.end(), true);
        if (details)
        {
            quality["covered_blocks"] = count;
            quality["dual_blocks"] = std::count(dual.begin(), dual.end(), true);
            for (size_t i = 0; i < covered.size();)
            {
                const auto begin = i;
                if (covered[i++]) continue;
                while (i < covered.size() && !covered[i]) ++i;
                quality.at("missing_ranges").push_back({{"from_block", first + begin}, {"to_block", first + i - 1}});
            }
        }
        return count == 0 ? "none" : count == last - first + 1 ? "covered" : "partial";
    }

    using Key = std::tuple<int64_t, int64_t, std::vector<int64_t>>;
    struct Report
    {
        J frame;
        std::string source;
        int64_t recorded;
        bool verified;
    };
    using Reports = std::map<Key, Report>;

    Reports adjacent(const std::string& node)
    {
        // Drive the join from matching scopes, using each scope's sender or target index.
        const std::string column = direction == "in" ? "target" : "sender";
        const std::string statement =
            "SELECT i.frame,s.source,s.recorded_at," + compared + " FROM evm_demand_scopes s CROSS JOIN evm_demand_items i "
            "WHERE s.chain_id=? AND s.last>=? AND s.first<=? AND i.scope_id=s.id AND i." + column +
            "=? AND (s.first=s.last OR (i.frame->>'$.height') BETWEEN ? AND ?) ORDER BY s.id DESC";
        storage::sqlite::Statement stmt(c.db, statement.c_str());
        auto* raw = stmt.get();
        if (sqlite3_bind_int64(raw, 1, c.chainId) || sqlite3_bind_int64(raw, 2, first) ||
            sqlite3_bind_int64(raw, 3, last) || sqlite3_bind_text(raw, 4, node.c_str(), -1, SQLITE_TRANSIENT) ||
            sqlite3_bind_int64(raw, 5, first) || sqlite3_bind_int64(raw, 6, last))
            fail(500, "Cannot prepare demand graph", "internal_error");
        Reports reports;
        int rc;
        while ((rc = stmt.step()) == SQLITE_ROW)
        {
            const auto size = static_cast<size_t>(sqlite3_column_bytes(raw, 0));
            if (--remaining < 0 || bytes < size)
                fail(413, "Narrow the demand interval or depth", "trace_limit");
            bytes -= size;
            auto frame = J::parse(reinterpret_cast<const char*>(sqlite3_column_text(raw, 0)));
            std::string source = reinterpret_cast<const char*>(sqlite3_column_text(raw, 1));
            const auto time = sqlite3_column_int64(raw, 2);
            const bool verified = sqlite3_column_int(raw, 3) == 1;
            const auto height = frame.at("height").get<int64_t>(), tx = frame.at("tx_index").get<int64_t>();
            pin(height, frame.at("hash"));
            if (transactions.try_emplace(std::pair{height, tx}, frame.at("tx_hash").get<std::string>()).first->second !=
                frame.at("tx_hash").get_ref<const std::string&>()) inconsistent();
            Key key {height, tx, frame.at("trace_address").get<std::vector<int64_t>>()};
            auto it = reports.find(key);
            if (it == reports.end())
            {
                reports.emplace(std::move(key), Report{std::move(frame), std::move(source), time, verified});
                continue;
            }

            // Overlapping filters can omit the ancestors that decide whether a call rolled back.
            auto& report = it->second;
            auto& existing = report.frame;
            const auto rollback = existing.at("reverted");
            const auto incoming = frame.at("reverted");
            if (rollback != incoming && !rollback.is_null() && !incoming.is_null()) inconsistent();
            frame["reverted"] = rollback;
            if (existing != frame) inconsistent();
            if ((rollback.is_null() && !incoming.is_null()) ||
                (rollback == incoming && ((verified && !report.verified) ||
                 (verified == report.verified && source == "trace_block" && report.source != source))))
            {
                existing["reverted"] = incoming;
                report.source = std::move(source);
                report.recorded = time;
                report.verified = verified;
            }
        }
        if (rc != SQLITE_DONE) fail(503, "Demand snapshot unavailable", "busy");
        return reports;
    }

    J read()
    {
        J result = {{"chain_id", c.chainId}, {"address", root}, {"direction", direction}, {"scope", "demand"},
                    {"from_block", first}, {"to_block", last}, {"cache_coverage", coverage()},
                    {"evidence", "provider_reported"}, {"complete", false}, {"truncated", false},
                    {"next_cursor", nullptr}};
        if (details) result["quality"] = std::move(quality);
        if (graph) result["depth"] = depth;
        else result["kind"] = "call";
        auto& items = result[graph ? "edges" : "items"] = J::array();
        struct Node { std::string account; int64_t hop; J parent; };
        std::deque<Node> queue {{root, 1, nullptr}};
        std::set<std::string> seen {root};
        std::set<std::string> reported;
        int64_t offset = 0, explored = 0;
        while (!queue.empty())
        {
            if (++explored > maxVertices) fail(413, "Reduce graph depth or interval", "trace_limit");
            const auto node = std::move(queue.front());
            queue.pop_front();
            for (auto& [key, report] : adjacent(node.account))
            {
                if (offset >= skip + limit)
                {
                    result["truncated"] = true;
                    result["next_cursor"] = base64url(J::array({binding, revision, offset}).dump());
                    return result;
                }
                auto& frame = report.frame;
                auto id = demandEvidenceId(c.chainId, frame);
                if (!reported.insert(id).second) inconsistent();
                const auto& next = frame.at(direction == "in" ? "from" : "to");
                if (node.hop < depth && next.is_string() && seen.insert(next.get<std::string>()).second)
                    queue.push_back({next.get<std::string>(), node.hop + 1, id});
                if (offset++ < skip) continue;
                frame["evidence_id"] = id;
                frame["source"] = report.source;
                frame["recorded_at"] = report.recorded;
                if (details) frame["trace_verification"] = report.verified ? "dual" : "single";
                if (graph)
                {
                    frame["block_number"] = frame.at("height");
                    frame["block_hash"] = frame.at("hash");
                    frame["trace_depth"] = frame.at("depth");
                    frame.erase("height");
                    frame.erase("hash");
                    frame["depth"] = node.hop;
                    frame["parent_evidence_id"] = node.parent;
                }
                items.push_back(std::move(frame));
            }
        }
        return result;
    }
};
} // namespace

J demandRelations(Context& c, const std::string& root, const J& request, bool graph)
{
    Traversal query(c, root, request, graph);
    sql(c.db, "SAVEPOINT demand_relations");
    try
    {
        auto result = query.read();
        if (query.details) addSources(c, result);
        sql(c.db, "RELEASE demand_relations");
        return result;
    }
    catch (...)
    {
        sqlite3_exec(c.db, "ROLLBACK TO demand_relations; RELEASE demand_relations", nullptr, nullptr, nullptr);
        throw;
    }
}
} // namespace dcn::contracts
