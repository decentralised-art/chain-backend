#include "graph_internal.hpp"

#include <deque>

namespace dcn::contracts
{
using namespace graph_detail;

J graphStatus(Context& c, const std::string& owner)
{
    auto summary = row(c.db, "SELECT height AS number, hash FROM evm_graph_tip WHERE chain_id=?", {c.chainId});
    J result = {{"chain_id", c.chainId},
                {"tip", field(summary, "number")},
                {"anchor", field(summary, "hash").is_null() ? J(nullptr) : summary}};
    if (owner.empty())
    {
        result.update(row(c.db,
                          R"(SELECT count(*) AS tracked,coalesce(sum(failure),0) AS failed
          FROM evm_dependency_watches w WHERE chain_id=? AND NOT EXISTS
          (SELECT 1 FROM evm_disabled_roles d WHERE d.chain_id=w.chain_id AND d.owner=w.owner AND d.role=w.role))",
                          {c.chainId}));
        return result;
    }
    result["address"] = address(owner);
    auto roles = rows(c.db,
                      R"(SELECT w.role,w.version,w.start_hash,w.start_block AS from_block,
        w.cursor AS indexed_through,w.failure,d.role IS NOT NULL AS disabled
        FROM evm_dependency_watches w LEFT JOIN evm_disabled_roles d USING(chain_id,owner,role)
        WHERE w.chain_id=? AND w.owner=? ORDER BY w.role)",
                      {c.chainId, result.at("address")});
    int tracked = 0, failed = 0;
    for (auto& role : roles)
    {
        role["disabled"] = role.at("disabled") != 0;
        role["failed"] = role.at("failure") != 0;
        role.erase("failure");
        if (role.at("disabled") == false) ++tracked;
        if (role.at("failed") == true) ++failed;
    }
    result.update({{"tracked", tracked}, {"failed", failed}, {"roles", roles}});
    return result;
}

namespace
{
J revisionAt(Context& c, int64_t height)
{
    auto result =
        row(c.db,
            "SELECT revision FROM evm_graph_prefix WHERE chain_id=? AND height<=? ORDER BY height DESC LIMIT 1",
            {c.chainId, height});
    return result.is_null() ? J(0) : result.at("revision");
}

J coverage(Context& c, const std::string& root, int64_t at, bool allRoles, bool history)
{
    // Reverse and multi-hop queries must also cover watches without a first observation.
    return row(c.db,
               R"(WITH coverage AS (
          SELECT owner,role,cursor,failure FROM evm_dependency_watches w
          WHERE chain_id=? AND start_block<=? AND (? OR owner=?) AND NOT EXISTS
          (SELECT 1 FROM evm_disabled_roles d WHERE d.chain_id=w.chain_id AND d.owner=w.owner AND d.role=w.role)
          UNION ALL
          SELECT owner,role,CASE WHEN through>=end_block-1 THEN ? ELSE through END,
                 (canonical=0 OR through IS NULL OR through<min(?,end_block-1))
          FROM evm_role_periods
          WHERE chain_id=? AND start_block<=? AND end_block>start_block AND disabled=0 AND (? OR owner=?)
                AND (? OR end_block>?)
        )
        SELECT count(*) AS roles,min(coalesce(cursor,-1)) AS through,coalesce(sum(failure),0) AS failed FROM coverage)",
               {c.chainId, at, allRoles, root, at, at, c.chainId, at, allRoles, root, history, at});
}

J parseCursor(const J& query, const J& binding, int64_t at)
{
    auto raw = query.at("cursor").get<std::string>();
    requireRule(raw.size() <= 1024, "Invalid graph cursor");
    auto token = J::parse(unbase64url(raw), nullptr, false);
    const auto last = field(token, "last");
    requireRule(field(token, "binding") == binding && last.is_array() && last.size() == 4 && position(last.at(0)) &&
                    last.at(1).is_number_integer() && last.at(1) >= -1 && last.at(1) <= maxPosition &&
                    last.at(2).is_string() && last.at(3).is_string() && position(field(token, "skip")) &&
                    position(field(token, "at")) && (!query.contains("at_block") || token.at("at") == at) &&
                    position(field(token, "revision")),
                "Invalid graph cursor");
    return token;
}

J traverse(Context& c, const std::string& root, const J& query, int64_t confirmed, const J& anchor, bool canonical)
{
    auto direction = query.value("direction", "out");
    auto depth = queryNumber(query, "depth", 1), limit = queryNumber(query, "limit", 500);
    auto at = queryNumber(query, "at_block", confirmed);
    const bool history = queryFlag(query, "history"), strict = queryFlag(query, "strict");
    const bool reverse = direction == "in";
    requireRule(reverse || direction == "out", "Direction must be in or out");
    requireRule(depth >= 1 && depth <= 8 && limit >= 1 && limit <= 500, "Invalid depth or page size");
    requireRule(!history || depth == 1, "History requires depth 1");

    const auto binding = J::array({c.chainId, root, direction, depth, history});
    auto last = J::array({-1, -1, "", ""});
    int64_t skip = 0;
    if (query.contains("cursor"))
    {
        auto cursor = parseCursor(query, binding, at);
        at = cursor.at("at");
        if (cursor.at("revision") != revisionAt(c, at))
            fail(409, "Graph changed. Start a fresh traversal", "stale_cursor");
        if (depth == 1)
            last = cursor.at("last");
        else
            skip = cursor.at("skip");
    }
    if (at > confirmed) fail(409, "Requested height exceeds the confirmed tip", "future_block");
    const auto revision = revisionAt(c, at);
    const auto watched = coverage(c, root, at, reverse || depth > 1, history);
    auto bound = anchor.is_null() ? int64_t(-1) : std::min(confirmed, anchor.at("number").get<int64_t>());
    if (!watched.at("through").is_null()) bound = std::min(bound, watched.at("through").get<int64_t>());
    const bool complete = canonical && bound >= at && watched.at("failed") == 0;
    if (!complete && strict) fail(409, "Graph does not cover the requested snapshot", "incomplete_range");
    J result = {{"chain_id", c.chainId},
                {"address", root},
                {"direction", direction},
                {"edges", J::array()},
                {"truncated", false},
                {"scope", "registered_roles"},
                {"tip", confirmed},
                {"anchor", anchor},
                {"at_block", at},
                {"revision", revision},
                {"complete", complete},
                {"indexed_through", bound < 0 ? J(nullptr) : J(bound)},
                {"tracked", watched.at("roles")},
                {"failed", watched.at("failed")},
                {"next_cursor", nullptr}};

    // Single-hop pages use a keyset. Deeper traversals reconstruct the same breadth-first queue on the pinned prefix.
    std::string statement = R"(SELECT owner AS "from",target AS "to",role,start_block AS block_number,block_hash,
        evidence AS source,tx_hash,CASE WHEN end_block<=? THEN end_block END AS end_block,sequence,version
        FROM evm_dependency_edges WHERE chain_id=? AND )";
    statement += reverse ? "target" : "owner";
    statement += R"(=? AND start_block<=? AND (?=1 OR end_block IS NULL OR end_block>?)
        AND (start_block,sequence,owner,role) > (?,?,?,?)
        ORDER BY start_block,sequence,owner,role LIMIT ?)";
    std::set<std::string> seen {root};
    std::deque<std::pair<std::string, int>> queue {{root, 1}};
    int64_t visited = 0;
    auto& edges = result.at("edges");
    auto positionOf = [](const J& edge)
    { return J::array({edge.at("block_number"), edge.at("sequence"), edge.at("from"), edge.at("role")}); };
    while (!queue.empty())
    {
        auto [node, level] = queue.front();
        queue.pop_front();
        auto after = last;
        for (;;)
        {
            // A deep page may need to replay a large fan-out. Bound every SQLite result independently of the cursor.
            const auto pageSize = std::min<int64_t>(501, skip + limit + 1 - visited);
            const auto batch = rows(
                c.db,
                statement,
                {at, c.chainId, node, at, history, at, after.at(0), after.at(1), after.at(2), after.at(3), pageSize});
            for (const auto& edge : batch)
            {
                if (edges.size() == static_cast<size_t>(limit))
                {
                    const J token = {{"binding", binding},
                                     {"revision", revision},
                                     {"at", at},
                                     {"skip", visited},
                                     {"last", positionOf(edges.back())}};
                    result["truncated"] = true;
                    result["next_cursor"] = base64url(token.dump());
                    return result;
                }
                if (visited++ >= skip) edges.push_back(edge);
                const auto& next = edge.at(reverse ? "from" : "to");
                if (level < depth && next.is_string() && seen.insert(next).second) queue.emplace_back(next, level + 1);
            }
            if (batch.size() < static_cast<size_t>(pageSize)) break;
            after = positionOf(batch.back());
        }
    }
    return result;
}
} // namespace

J graph_detail::snapshot(Context& c, const std::string& owner, const J& query)
{
    fields(query, {"chain_id", "direction", "at_block", "history", "depth", "limit", "cursor", "strict"});
    const auto confirmed = tip(c).at("number").get<int64_t>();
    const auto previous = readAnchor(c);
    const bool canonical = !previous.is_null() && previous.at("number") <= confirmed &&
                           previous.at("hash") == blockHash(c, previous.at("number"));

    // All pages, revisions and coverage checks within this request share one read snapshot.
    sql(c.db, "SAVEPOINT graph_snapshot");
    try
    {
        const auto anchor = readAnchor(c);
        auto result = traverse(c, owner, query, confirmed, anchor, canonical && previous == anchor);
        sql(c.db, "RELEASE graph_snapshot");
        return result;
    }
    catch (...)
    {
        sqlite3_exec(c.db, "ROLLBACK TO graph_snapshot; RELEASE graph_snapshot", nullptr, nullptr, nullptr);
        throw;
    }
}
} // namespace dcn::contracts
