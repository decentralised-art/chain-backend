#include "event_index.hpp"

#include "graph_internal.hpp"
#include "hex.hpp"
#include "keccak256.hpp"

#include <algorithm>

namespace dcn::contracts
{
namespace
{
using graph_detail::hashValid;
using graph_detail::maxPosition;
using graph_detail::queryFlag;
using graph_detail::queryNumber;

// This position follows every log in a block, including a block with no matching events.
constexpr int64_t afterBlock = maxPosition + 1;

struct EventFilter
{
    std::set<std::string> addresses;
    std::string topic, transaction, binding;
    int64_t from, to, limit;
    bool finalized, data;

    EventFilter(const J& q, const J& state)
        : from(queryNumber(q, "from_block", state.at("start").get<int64_t>()))
        , to(queryNumber(q, "to_block", maxPosition))
        , limit(queryNumber(q, "limit", 50))
        , finalized(queryFlag(q, "finalized"))
        , data(queryFlag(q, "include_data"))
    {
        fields(q, {"address", "topic0", "tx_hash", "from_block", "to_block", "limit", "cursor", "finalized",
                   "include_data"});
        check(limit >= 1 && limit <= 100 && from <= to, "Invalid page size or block interval");
        if (q.contains("address"))
        {
            check(q.at("address").is_string(), "Expected an address list");
            const auto& text = q.at("address").get_ref<const std::string&>();
            check(text.size() <= 4299, "Up to 100 addresses are supported");
            size_t pos = 0;
            while (true)
            {
                const auto comma = text.find(',', pos);
                addresses.insert(address(text.substr(pos, comma - pos)));
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
        }
        if (q.contains("topic0"))
        {
            check(hashValid(q.at("topic0")), "Invalid topic0");
            topic = lower(q.at("topic0").get<std::string>());
        }
        if (q.contains("tx_hash"))
        {
            check(hashValid(q.at("tx_hash")), "Invalid tx_hash");
            transaction = lower(q.at("tx_hash").get<std::string>());
        }
        // Keep the cursor size independent of the number of followed addresses.
        const auto text = J::array({state.at("chain_id"), state.at("genesis"), state.at("start"), addresses,
                                    topic, transaction, from, to, finalized, data}).dump();
        uint8_t digest[32];
        crypto::Keccak256::getHash(reinterpret_cast<const uint8_t*>(text.data()), text.size(), digest);
        binding = chain::bytesToHex(digest);
    }
};

J anchor(sqlite3* db, int64_t height)
{
    auto block = row(db, "SELECT hash FROM event_blocks WHERE height=?", {height});
    return block.is_null() ? J(nullptr) : block.at("hash");
}

[[noreturn]] void stale()
{
    fail(409, "The event window changed. Restart the feed.", "stale_cursor");
}

struct Window
{
    int64_t first, last, height, index, revision;
    J hash;

    Window(sqlite3* db, const J& state, const EventFilter& f, bool forward, const J& params)
        : first(std::max(f.from, state.at("earliest").get<int64_t>()))
        , last(std::min(f.to, state.at(f.finalized ? "finalized" : "tip").get<int64_t>()))
        , height(forward ? first : last)
        , index(forward ? -1 : afterBlock)
        , revision(state.at("revision").get<int64_t>())
    {
        if (params.contains("cursor"))
        {
            const auto& raw = params.at("cursor");
            check(raw.is_string() && raw.get_ref<const std::string&>().size() <= 768, "Invalid event cursor");
            const J token = J::parse(unbase64url(raw.get<std::string>()), nullptr, false);
            const auto valid = [](const J& n) { return n.is_number_integer() && n >= -1 && n <= maxPosition; };
            check(token.is_array() && token.size() == 9 && token[0] == 1 && token[1] == f.binding &&
                      token[2] == forward && valid(token[3]) && valid(token[4]) && valid(token[5]) &&
                      valid(token[6]) && token[7].is_number_integer() && token[7] >= 0 && token[7] <= afterBlock &&
                      (token[8].is_null() || hashValid(token[8])),
                  "Invalid event cursor or changed filters");
            const int64_t savedFirst = token[4], savedLast = token[5];
            height = token[6];
            index = token[7];
            check(height <= savedLast && (index == afterBlock || height >= savedFirst), "Invalid event position");
            if (token[3] != revision || savedLast > last) stale();
            if (forward)
            {
                // Pruning already consumed blocks is safe. Dropping an unread suffix is not.
                const int64_t needed = std::max(savedFirst, height + (index == afterBlock ? 1 : 0));
                if (first > needed) stale();
            }
            else
            {
                // A moving retention floor must not invalidate every scroll on each new block.
                // Keep the original upper bound and report when the older end was truncated.
                if (savedFirst > first || height < first) stale();
                last = savedLast;
            }
            if (savedLast >= first && anchor(db, savedLast) != token[8]) stale();
        }
        hash = anchor(db, last);
    }

    std::string cursor(const EventFilter& f, bool forward, int64_t h, int64_t i) const
    {
        return base64url(J::array({1, f.binding, forward, revision, first, last, h, i, hash}).dump());
    }
};

J selectEvents(sqlite3* db, const Window& w, const EventFilter& f, bool forward)
{
    const auto lo = forward ? std::max(w.first, w.height) : w.first;
    const auto hi = forward ? w.last : std::min(w.last, w.height);
    if (lo > hi) return J::array();
    J args = J::array({lo, hi, w.height, w.index});
    std::string query = "SELECT height,idx FROM event_logs WHERE height BETWEEN ? AND ? AND (height,idx)";
    query += forward ? ">(?,?)" : "<(?,?)";
    if (!f.addresses.empty())
    {
        query += " AND address IN (";
        for (const auto& a : f.addresses)
        {
            args.push_back(a);
            query += "?,";
        }
        query.back() = ')';
    }
    if (!f.topic.empty())
    {
        query += " AND topic0=?";
        args.push_back(f.topic);
    }
    if (!f.transaction.empty())
    {
        query += " AND tx_hash=?";
        args.push_back(f.transaction);
    }
    // Sort only keys when combining the per-emitter indexes, then fetch at most one page of payloads.
    query += forward ? " ORDER BY height,idx LIMIT ?" : " ORDER BY height DESC,idx DESC LIMIT ?";
    args.push_back(f.limit + 1);
    query = R"(SELECT p.height AS block_number,b.hash AS block_hash,b.ts AS timestamp,
                      l.tx_hash AS transaction_hash,l.tx_pos AS transaction_index,p.idx AS log_index,
                      l.address,l.topics FROM ()" + query + R"() AS p
               CROSS JOIN event_logs l ON l.height=p.height AND l.idx=p.idx
               CROSS JOIN event_blocks b ON b.height=p.height)";
    query += forward ? " ORDER BY p.height,p.idx" : " ORDER BY p.height DESC,p.idx DESC";
    return rows(db, query, args);
}

J page(Context& c, const std::string& path, const J& q)
{
    auto* db = c.db;
    J state = row(db, R"(SELECT chain_id,genesis,start,tip,finalized,revision,
                                COALESCE((SELECT MIN(height) FROM event_blocks),start) AS earliest
                         FROM event_state WHERE id=1)");
    if (state.is_null()) fail(503, "Event index is not initialized", "index_unavailable");
    if (state.at("chain_id") != c.chainId || state.at("start") != c.startBlock || state.at("genesis") != c.genesisHash)
        fail(409, "Event index identity changed", "index_identity");
    state["indexed_through"] = state.at("tip") < state.at("start") ? J(nullptr) : state.at("tip");
    if (path == "/event-index")
    {
        fields(q, {});
        state["tip_hash"] = anchor(db, state.at("tip"));
        return state;
    }
    const bool forward = path == "/event-changes";
    if (!forward && path != "/events") fail(404, "Unknown event route", "not_found");
    const EventFilter filter(q, state);
    const Window window(db, state, filter, forward, q);
    J result = selectEvents(db, window, filter, forward);
    size_t bytes = 0, count = 0;
    for (auto& item : result)
    {
        if (count == static_cast<size_t>(filter.limit)) break;
        if (filter.data)
        {
            auto payload = row(db, "SELECT data FROM event_logs WHERE height=? AND idx=?",
                               {item.at("block_number"), item.at("log_index")});
            // Always return at least one match, but avoid aggregating many large logs into one response.
            bytes += payload.at("data").get_ref<const std::string&>().size();
            if (count != 0 && bytes > 2 * 1024 * 1024) break;
            item["data"] = std::move(payload.at("data"));
        }
        item["topics"] = J::parse(item.at("topics").get_ref<const std::string&>());
        item["finalized"] = item.at("block_number") <= state.at("finalized");
        ++count;
    }
    const bool more = count < result.size();
    result.erase(result.begin() + static_cast<J::difference_type>(count), result.end());
    state["has_more"] = more;
    state["range_truncated"] = filter.from < window.first;
    state["through"] = window.last;
    state["next_cursor"] = nullptr;
    if (more)
    {
        const auto& last = result.back();
        state["next_cursor"] = window.cursor(filter, forward, last.at("block_number"), last.at("log_index"));
    }
    if (!forward || !more)
        state[forward ? "next_cursor" : "changes_cursor"] = window.cursor(filter, true, window.last, afterBlock);
    state["items"] = std::move(result);
    return state;
}
} // namespace

J readEventIndex(Context& c, const std::string& path, const J& params)
{
    // One deferred SQLite snapshot covers the retention floor, revision, page and cursor anchor.
    sql(c.db, "SAVEPOINT event_snapshot");
    try
    {
        auto result = page(c, path, params);
        sql(c.db, "RELEASE event_snapshot");
        return result;
    }
    catch (...)
    {
        sqlite3_exec(c.db, "ROLLBACK TO event_snapshot; RELEASE event_snapshot", nullptr, nullptr, nullptr);
        throw;
    }
}
} // namespace dcn::contracts
