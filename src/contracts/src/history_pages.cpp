#include "history_internal.hpp"

#include <algorithm>
#include <charconv>

namespace dcn::contracts::execution
{
int64_t numeric(const J& q, const std::string& field, int64_t fallback)
{
    if (!q.contains(field)) return fallback;
    const auto& value = q.at(field);
    check(value.is_string(), "Invalid " + field);
    const auto& s = value.get_ref<const std::string&>();
    int64_t n = 0;
    const auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), n);
    check(err == std::errc {} && end == s.data() + s.size() && n >= 0 && n <= safeInteger && s.front() != '-' &&
              (s.size() == 1 || s.front() != '0'),
          "Invalid " + field);
    return n;
}

namespace
{
bool flag(const J& q, const std::string& field)
{
    if (!q.contains(field)) return false;
    check(q.at(field) == "true" || q.at(field) == "false", "Invalid " + field + " flag");
    return q.at(field) == "true";
}

J executionByHash(Context& c, const J& q, int64_t last, const J& coverage)
{
    check(q.contains("tx_hash") && hexData(q.at("tx_hash"), 32), "Invalid tx_hash");
    const auto hash = lower(q.at("tx_hash").get<std::string>());
    const bool receiptOnly = flag(q, "receipt_only");
    auto result = row(c.db,
                      R"SQL(
        SELECT t.chain_id,t.tx_hash,t.height AS block_number,b.hash AS block_hash,b.timestamp AS block_timestamp,
        t.tx_index,t.success,t.data,t.value,t.return_data,t.gas_used,(g.height IS NULL) trace_available
        FROM evm_executions t JOIN evm_history_blocks b USING(chain_id,height)
        LEFT JOIN evm_history_gaps g USING(chain_id,height)
        WHERE t.chain_id=? AND t.tx_hash=? AND t.height<=?
    )SQL",
                      {c.chainId, hash, last});
    if (result.is_null()) fail(404, "Transaction absent from verified index. Check coverage.", "not_indexed");
    bool available = result.at("trace_available") != 0;
    if (c.receiptsOnly)
    {
        if (!receiptOnly) fail(409, "Receipts profile does not request verified traces", "trace_not_selected");
        result["trace_state"] = "not_requested";
        available = false;
    }
    else if (!c.traceAddresses.empty())
    {
        auto selected = row(c.db,
                            "SELECT state,error FROM evm_trace_selection WHERE chain_id=? AND height=? AND tx_index=?",
                            {c.chainId, result.at("block_number"), result.at("tx_index")});
        J state = !available ? J("unknown") : selected.is_null() ? J("unselected") : selected.at("state");
        result["trace_state"] = state;
        if (!selected.is_null()) result["trace_error"] = selected.at("error");
        available = state == "verified";
        if (!receiptOnly && state == "unselected")
            fail(409, "Transaction outside the configured trace selection", "trace_not_selected");
    }
    if (!available && !receiptOnly) fail(409, "Receipt available. Trace incomplete.", "trace_pending");
    result["success"] = result.at("success") != 0;
    result["stale"] = coverage.at("stale");
    result["source_state"] = coverage.at("source_state");
    result["trace_available"] = available;
    result["receipt_only"] = receiptOnly;
    result["frames"] = J::array();
    result["accesses"] = J::array();
    if (receiptOnly)
    {
        result.erase("return_data");
        return result;
    }
    const auto observations = rows(c.db,
                                   R"SQL(
        SELECT kind,body FROM evm_observations WHERE chain_id=? AND height=? AND tx_index=? ORDER BY step,ordinal
    )SQL",
                                   {c.chainId, result.at("block_number"), result.at("tx_index")});
    for (const auto& item : observations)
        result[item.at("kind") == "call" ? "frames" : "accesses"].push_back(
            J::parse(item.at("body").get_ref<const std::string&>()));
    return result;
}

bool cursorNumber(const J& n) { return n.is_number_integer() && n >= 0 && n <= safeInteger; }

struct Range
{
    std::string filter;
    int64_t start, end, last;
    bool complete = false;
    J key = J::array({-1, -1, -1, -1});

    Range(Context& c, const J& q, const J& cover, int64_t verified, const J& filters)
        : filter(filters.dump())
        , start(numeric(q, "from_block", c.startBlock))
        , end(numeric(q, "to_block", cover.at("tip").get<int64_t>()))
        , last(std::min(end, verified))
    {
        if (!c.traceAddresses.empty())
        {
            std::string packed = "0x";
            for (const auto& address : c.traceAddresses)
                packed += address.substr(2);
            filter += hashHex(packed);
        }
        if (q.contains("cursor"))
        {
            const auto& value = q.at("cursor");
            check(value.is_string() && value.get_ref<const std::string&>().size() <= 2048, "Invalid history cursor");
            const auto cursor = J::parse(unbase64url(value.get<std::string>()), nullptr, false);
            check(cursor.is_object() && cursor.contains("filter") && cursor.at("filter") == J(filter) &&
                      cursor.contains("key") && cursor.at("key").is_array() && cursor.at("key").size() == 4 &&
                      std::ranges::all_of(cursor.at("key"), cursorNumber) && cursor.contains("end") &&
                      cursorNumber(cursor.at("end")) && cursor.contains("last") && cursorNumber(cursor.at("last")) &&
                      cursor.contains("anchor") && hexData(cursor.at("anchor"), 32) && cursor.contains("revision") &&
                      cursorNumber(cursor.at("revision")),
                  "Invalid history cursor");
            if (cursor.at("revision") != cover.at("revision"))
                fail(409, "Indexed history changed. Restart the query.", "stale_cursor");
            key = cursor.at("key");
            last = cursor.at("last").get<int64_t>();
            end = cursor.at("end").get<int64_t>();
            if (last > verified || end > cover.at("tip") || cursor.at("anchor") != stored(c, last))
                fail(409, "Requested snapshot cannot be verified", "stale_cursor");
            check(key[0] >= start && key[0] <= last && (!q.contains("to_block") || end == numeric(q, "to_block", end)),
                  "Invalid history cursor");
        }
        check(end >= start && last <= end && last <= verified, "Invalid block range");
        complete = c.traceAddresses.empty() && start >= c.startBlock && end <= last && cover.at("stale") == false &&
                   (cover.at("gap_count") == 0 ||
                    row(c.db,
                        "SELECT 1 FROM evm_history_gaps WHERE chain_id=? AND height BETWEEN ? AND ? LIMIT 1",
                        {c.chainId, start, end})
                        .is_null());
        if (flag(q, "strict") && !complete)
            fail(409, "Selected range is outside verified coverage", "incomplete_range");
    }

    J result(Context& c, const J& coverage, J items, size_t limit) const
    {
        const bool truncated = items.size() > limit;
        J cursor;
        if (truncated)
        {
            items.erase(items.end() - 1);
            const auto& final = items.back();
            const auto nextKey =
                J::array({final.at("block_number"), final.at("tx_index"), final.at("step"), final.at("ordinal")});
            J page = {{"filter", filter},
                      {"revision", coverage.at("revision")},
                      {"end", end},
                      {"last", last},
                      {"anchor", stored(c, last)},
                      {"key", nextKey}};
            cursor = base64url(page.dump());
        }
        for (auto& item : items)
        {
            item[item.value("kind", "call") == "call" ? "frame" : "access"] =
                J::parse(item.at("body").get_ref<const std::string&>());
            item.erase("body");
            item.erase("step");
            item.erase("ordinal");
        }
        J out = {{"chain_id", c.chainId},
                 {"coverage", coverage},
                 {"complete", complete},
                 {"truncated", truncated},
                 {"next_cursor", cursor}};
        out["items"] = std::move(items);
        return out;
    }
};

J observations(Context& c, const std::string& root, const J& q, int64_t last, const J& coverage, size_t limit)
{
    const auto direction = q.value("direction", "out");
    const auto kind = q.value("kind", "call");
    check((direction == "in" || direction == "out") && (kind == "call" || kind == "access" || kind == "all"),
          "Unknown direction or kind");
    const auto offset = numeric(q, "offset", 0);
    check(!q.contains("cursor") || !offset, "Use cursor or offset");
    const J end = q.contains("to_block") ? J(numeric(q, "to_block", 0)) : J(nullptr);
    const Range range(c,
                      q,
                      coverage,
                      last,
                      J::array({c.chainId,
                                c.startBlock,
                                root,
                                direction,
                                kind,
                                numeric(q, "from_block", c.startBlock),
                                end,
                                flag(q, "strict")}));
    std::string where = " WHERE o.chain_id=? AND ";
    where += direction == "out" ? "o.sender" : "o.target";
    where += "=? AND o.height BETWEEN ? AND ?";
    J args = J::array({c.chainId, root, range.start, range.last});
    if (coverage.at("gap_count") != 0)
        where += " AND NOT EXISTS (SELECT 1 FROM evm_history_gaps g WHERE g.chain_id=o.chain_id AND g.height=o.height)";
    if (kind != "all")
    {
        where += " AND o.kind=?";
        args.push_back(kind);
    }
    const auto total = row(c.db, "SELECT count(*) n FROM evm_observations o" + where, args).at("n");
    for (const auto& key : range.key)
        args.push_back(key);
    args.push_back(limit + 1);
    args.push_back(offset);
    auto items = rows(c.db,
                      R"SQL(
        SELECT t.tx_hash,b.hash AS block_hash,o.height AS block_number,o.tx_index,o.step,o.ordinal,o.kind,o.body
        FROM evm_observations o JOIN evm_executions t USING(chain_id,height,tx_index)
        JOIN evm_history_blocks b USING(chain_id,height)
    )SQL" + where + R"SQL(
        AND (o.height,o.tx_index,o.step,o.ordinal)>(?,?,?,?)
        ORDER BY o.height,o.tx_index,o.step,o.ordinal LIMIT ? OFFSET ?
    )SQL",
                      args);
    auto result = range.result(c, coverage, std::move(items), limit);
    result.update({{"address", root},
                   {"direction", direction},
                   {"kind", kind},
                   {"from_block", range.start},
                   {"to_block", range.end},
                   {"total", total}});
    return result;
}

// Each invocation belongs to the most recent successful creation at that
// address, also when a contract is recreated within the same transaction.
std::string invocation(bool match)
{
    return std::string(R"SQL(
        EXISTS (SELECT 1 FROM evm_invocations i WHERE i.chain_id=c.chain_id AND i.target=c.target
        AND (i.height,i.tx_index,i.step)>(c.height,c.tx_index,c.step) AND i.height<=?
    )SQL") +
           (match ? " AND i.selector=? " : "") + R"SQL(
        AND NOT EXISTS (
            SELECT 1 FROM evm_created n WHERE n.chain_id=c.chain_id AND n.target=c.target
            AND (n.height,n.tx_index,n.step)>(c.height,c.tx_index,c.step)
            AND (n.height,n.tx_index,n.step)<(i.height,i.tx_index,i.step)
        ))
    )SQL";
}

J creations(Context& c, const J& q, int64_t last, const J& coverage, size_t limit)
{
    const auto scope = q.value("selector_scope", "any");
    check(scope == "any" || scope == "creation" || scope == "usage", "Invalid selector_scope");
    check(q.contains("selector") || scope == "any", "Selector scope requires a selector");
    J method;
    if (q.contains("selector"))
    {
        const auto selector = lower(q.at("selector").get<std::string>());
        check(hexData(selector, 4), "Invalid selector");
        method = selector;
    }
    const J used = q.contains("used") ? J(flag(q, "used")) : J(nullptr);
    if (!c.traceAddresses.empty() && used == false)
        fail(409, "Negative usage search requires full execution history", "incomplete_range");
    J filters = J::object();
    if (q.contains("creator")) filters["sender"] = address(q.at("creator").get<std::string>());
    if (q.contains("address")) filters["target"] = address(q.at("address").get<std::string>());
    const Range range(
        c,
        q,
        coverage,
        last,
        J::array({c.chainId, c.startBlock, "creations", filters, method, scope, used, flag(q, "strict")}));
    std::string query = R"SQL(
        SELECT t.tx_hash,b.hash block_hash,c.height block_number,c.tx_index,c.step,0 ordinal,
               c.sender creator,c.target address,c.selector,c.body,
    )SQL";
    query += invocation(false) + " used,";
    query += method.is_null() ? "0" : invocation(true);
    query += R"SQL(
        matched_usage FROM evm_created c JOIN evm_executions t USING(chain_id,height,tx_index)
        JOIN evm_history_blocks b USING(chain_id,height)
        WHERE c.chain_id=? AND c.height<=?
    )SQL";
    J args = J::array({range.last});
    if (!method.is_null())
    {
        args.push_back(range.last);
        args.push_back(method);
    }
    args.push_back(c.chainId);
    args.push_back(range.last);
    for (const auto& [key, value] : filters.items())
    {
        query += " AND c." + key + "=?";
        args.push_back(value);
    }
    if (!method.is_null())
    {
        if (scope == "usage")
            query += " AND matched_usage=1";
        else
        {
            query += scope == "creation" ? " AND c.selector=?" : " AND (c.selector=? OR matched_usage=1)";
            args.push_back(method);
        }
    }
    if (!used.is_null())
    {
        query += " AND used=?";
        args.push_back(used);
    }
    for (size_t i = 0; i < 3; ++i)
        args.push_back(range.key[i]);
    args.push_back(limit + 1);
    query += " AND (c.height,c.tx_index,c.step)>(?,?,?) ORDER BY c.height,c.tx_index,c.step LIMIT ?";
    auto result = range.result(c, coverage, rows(c.db, query, args), limit);
    for (auto& item : result.at("items"))
    {
        item["used"] = item.at("used") != 0;
        item["matched_usage"] = item.at("matched_usage") != 0;
        if (!c.traceAddresses.empty())
        {
            if (item.at("used") == false) item["used"] = nullptr;
            if (item.at("matched_usage") == false) item["matched_usage"] = nullptr;
        }
        item["source"] = "execution_index";
        if (!c.metadataDb) continue;
        auto metadata = row(c.metadataDb,
                            R"SQL(
            SELECT revision,version,digest,json_extract(detail,'$.description') description
            FROM declarations WHERE address=? AND block_number=? AND block_hash=? ORDER BY revision DESC LIMIT 1
        )SQL",
                            {item.at("address"), item.at("block_number"), item.at("block_hash")});
        if (!metadata.is_null())
        {
            metadata["source"] = "operator_declared";
            item["metadata"] = std::move(metadata);
        }
    }
    return result;
}
} // namespace

J readPage(Context& c, const std::string& path, const J& q, int64_t last, const J& coverage)
{
    if (path == "/execution") return executionByHash(c, q, last, coverage);
    auto limit = numeric(q, "limit", 50);
    check(limit >= 1 && limit <= 200, "Invalid limit");
    if (path == "/creations") return creations(c, q, last, coverage, limit);
    return observations(c, address(path.substr(std::string_view("/observations/").size())), q, last, coverage, limit);
}
} // namespace dcn::contracts::execution
