#include "demand.hpp"
#include "graph.hpp"
#include "history_internal.hpp"
#include "tx.hpp"
#include "tx_internal.hpp"
#include "unified.hpp"

#include <chrono>
namespace dcn::contracts
{
namespace
{
int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace
// Transport counters include syntactically valid but unusable provider responses.
// Demand availability is measured after checking transaction identities and trace data.
void Stats::observeTrace(const std::string& method, const std::string& failure)
{
    std::lock_guard lock(guard);
    auto& seen = observations[method];
    if (failure.empty())
        seen["last_success_ms"] = nowMs();
    else
    {
        seen["last_failure_ms"] = nowMs();
        seen["last_error"] = failure;
    }
}
J Stats::traceTimes()
{
    std::lock_guard lock(guard);
    J status = J::object();
    for (const std::string method : {"trace_block", "trace_filter"})
    {
        J counters = observations.value(method, J::object());
        status[method] = {{"last_success_ms", counters.value("last_success_ms", J(nullptr))},
                          {"last_failure_ms", counters.value("last_failure_ms", J(nullptr))},
                          {"last_error", counters.value("last_error", J(nullptr))}};
    }
    return status;
}
J probe(Context& c, const J& profile)
{
    if (profile.is_null()) return {{"analysis", c.chainId == 31337}};
    check(profile.at("format") == "structLogs-v1" && lower(profile.at("genesis")) == c.genesisHash, "Wrong profile");
    const auto h = profile.at("block");
    check(h.is_number_integer() && h >= 0 && h <= tip(c).at("number"), "Invalid probe height");
    auto block = header(c.rpc, h);
    block["parent"] = block.at("parentHash");
    check(block.at("hash") == lower(profile.at("block_hash")), "Probe block changed");
    const auto to = address(profile.at("to")), hash = lower(profile.at("tx_hash"));
    check(execution::hexData(hash, 32) && execution::hexData(profile.at("data")), "Invalid profile transaction");
    J call = {{"to", to}, {"data", profile.at("data")}, {"gas", quantity(3000000)}};
    check(pinned(c.rpc, "eth_getCode", {to}, block) != "0x", "Probe code missing");
    const auto output = pinned(c.rpc, "eth_call", J::array({call}), block);
    check(output == profile.at("output"), "Unexpected historical call result");
    auto tx = call;
    tx["success"] = true;
    bool tracedCall = false, tracedTx = false;
    try
    {
        auto result = execution::traceEvidence(c, block, tx, false, call);
        tracedCall = result.at("steps") > 0 && result.at("success") == true && result.at("raw") == output;
    }
    catch (const Error&)
    {
    }
    try
    {
        auto r = c.rpc("eth_getTransactionReceipt", {hash});
        check(r.at("blockHash") == block.at("hash") && r.at("transactionHash") == hash && number(r.at("status")) == 1,
              "Probe receipt mismatch");
        tx = {{"txHash", hash},
              {"from", lower(r.at("from"))},
              {"to", r.at("to")},
              {"contractAddress", r.at("contractAddress")},
              {"txIndex", number(r.at("transactionIndex"))},
              {"success", true},
              {"gas", number(r.at("gasUsed"))}};
        auto result = execution::traceEvidence(c, block, tx, false);
        tracedTx = result.at("steps") > 0 && result.at("gas") == tx.at("gas");
    }
    catch (const Error&)
    {
    }
    check(header(c.rpc, h).at("hash") == block.at("hash"), "Historical probe block changed");
    return {{"analysis", tracedCall && tracedTx},
            {"historical_call", true},
            {"trace_call", tracedCall},
            {"trace_transaction", tracedTx}};
}
Stats::Stats(const Settings& s)
    : totals({{"project", s.base.project},
              {"started_at", nowMs()},
              {"requests", 0},
              {"errors", 0},
              {"units", 0},
              {"operations", J::object()},
              {"jobs", J::object()},
              {"status", J::object()}})
{
}
void Stats::track(const std::string& op, int status, int cost, int64_t ms)
{
    std::lock_guard g(guard);
    auto& count = totals["operations"][op];
    if (count.is_null()) count = J::object();
    auto add = [](J& v, const std::string& k, int64_t n) { v[k] = v.value(k, int64_t {}) + n; };
    add(totals, "requests", 1);
    add(totals, "errors", status >= 400);
    add(totals, "units", cost);
    add(totals["status"], std::to_string(status), 1);
    add(count, "calls", 1);
    add(count, "errors", status >= 400);
    add(count, "ms", ms);
    count["max_ms"] = std::max(ms, count.value("max_ms", int64_t {}));
    if (!count.contains("latency_ms")) count["latency_ms"] = J::object();
    add(count["latency_ms"],
        ms <= 50     ? "le_50"
        : ms <= 250  ? "le_250"
        : ms <= 1000 ? "le_1000"
        : ms <= 5000 ? "le_5000"
                     : "gt_5000",
        1);
}
void Stats::startJob(const std::string& name)
{
    std::lock_guard g(guard);
    totals["jobs"][name]["running_since"] = nowMs();
}
void Stats::job(const std::string& name, bool success)
{
    std::lock_guard g(guard);
    auto& j = totals["jobs"][name];
    if (j.is_null()) j = J::object();
    j.erase("running_since");
    j[success ? "last_success" : "last_error"] = nowMs();
    j["calls"] = j.value("calls", 0) + 1;
    j["errors"] = j.value("errors", 0) + !success;
}
J Stats::snapshot(const Settings& s, Context& c, int active)
{
    auto state = row(c.db,
                     "SELECT revision,(SELECT min(height) FROM evm_history_gaps WHERE chain_id=?) first_gap,"
                     "(SELECT coalesce(max(height),-1) FROM evm_history_blocks WHERE "
                     "chain_id=evm_history_progress.chain_id) latest FROM evm_history_progress WHERE chain_id=?",
                     {c.chainId, c.chainId});
    J pending = row(c.db, "SELECT count(*) n FROM evm_recovery WHERE chain_id=?", {c.chainId}).at("n");
    int64_t revision = state.is_null() ? 0 : state.at("revision").get<int64_t>();
    J result;
    {
        std::lock_guard g(guard);
        result = totals;
        const int64_t latest = state.is_null() ? -1 : state.at("latest").get<int64_t>();
        if (lastRevision != revision || latest != lastHeight)
        {
            lastHeight = latest;
            lastProgress = nowMs();
            lastRevision = revision;
        }
        const int64_t sec = (nowMs() - lastProgress) / 1000;
        J gap = state.is_null() ? J(nullptr) : state.at("first_gap");
        result["queue"] = {{"active", active},
                           {"oldest_gap", gap},
                           {"ledger_pending", pending},
                           {"index_unchanged_seconds", sec},
                           {"stalled", sec > 300 && !gap.is_null()}};
    }
    for (const std::string name : {"ledger", "graph", "history", "events"})
    {
        if (name == "events" && !s.eventsEnabled) continue;
        const auto& jobs = result.at("jobs");
        result["queue"][name + "_running"] = jobs.contains(name) && jobs.at(name).contains("running_since");
    }
    result["rpc_budget"] = s.rpcBudget ? s.rpcBudget->snapshot() : J(nullptr);
    result["database_readable"] = true;
    if (s.onDemand) result["trace_methods"] = traceTimes();
    result["demand"] = demandStats(c);
    result["demand"]["only"] = s.onDemand;
    result["demand"]["max_scopes"] = s.demandScopes;
    result["rpc"] = s.primary.snapshot();
    if (s.control.snapshot)
    {
        auto other = s.control.snapshot();
        for (auto& [key, v] : other.items())
            result["rpc"]["control:" + key] = v;
    }
    for (size_t i = 0; i < s.eventStandbys.size(); ++i)
    {
        auto standby = s.eventStandbys[i].snapshot();
        for (auto& [key, v] : standby.items())
            result["rpc"]["event_spare_" + std::to_string(i + 2) + ":" + key] = v;
    }
    auto sum = [](const J& values)
    {
        J out = J::object();
        for (auto key : {"calls", "bytes", "ms", "errors"})
        {
            uint64_t n = 0;
            for (auto& v : values)
                n += v.value(key, uint64_t {});
            out[key] = n;
        }
        return out;
    };
    auto primary = s.indexPrimary.snapshot ? sum(s.indexPrimary.snapshot()) : sum(J::object());
    auto control = s.indexControl.snapshot ? sum(s.indexControl.snapshot()) : sum(J::object());
    auto worker = sum(J::array({primary, control}));
    result["rpc_total"] = sum(J::array({sum(result.at("rpc")), worker}));
    worker["primary"] = primary;
    worker["control"] = control;
    result["index_worker"] = worker;
    auto free = std::filesystem::space(s.dbPath).available;
    std::error_code ec;
    auto wal = std::filesystem::file_size(s.dbPath + "-wal", ec);
    if (!c.traceAddresses.empty()) result["trace_queue"] = selectionStatus(c, 9007199254740991LL);
    result["disk"] = {{"free_bytes", free}, {"db_bytes", std::filesystem::file_size(s.dbPath) + (ec ? 0 : wal)}};
    return result;
}
J Stats::ready(const Settings& s, Context& c, int active)
{
    J r = {{"ready", false},
           {"chain_id", c.chainId},
           {"version", "0.4.0"},
           {"project", c.project},
           {"profile", s.profile.is_null() ? J("hardhat-31337") : s.profile.at("format")},
           {"control_node", bool(c.reference)},
           {"confirmations", c.confirmations},
           {"limits",
            {{"trace_steps", 100000},
             {"heavy_trace_steps", 250000},
             {"heavy_trace_bytes", 64 << 20},
             {"trace_bytes", 32 << 20},
             {"index_batch", 128},
             {"graph_page", 500},
             {"max_lag", s.maxLag}}},
           {"capabilities", {{"read", false}, {"compile", s.mode != "off"}, {"relay", false}, {"analysis", false}}}};
    // The local log follower does not run the full execution history scanner.
    const bool eventsOnly = s.eventsEnabled && s.eventInterval && !s.interval && c.receiptsOnly && !s.onDemand;
    r["event_only"] = eventsOnly;
    r["on_demand"] = s.onDemand;
    try
    {
        r["database_readable"] = false;
        r["chain_verified"] = false;
        r["database_readable"] = row(c.db, "SELECT COUNT(*) AS n FROM evm_project").at("n") == 1;
        if (s.onDemand) r["trace_methods"] = traceTimes();
        int64_t head = tx::verifyChain(c, true);
        r["chain_verified"] = true;
        r["tip"] = head;
        auto& features = r["capabilities"];
        features["read"] = true;
        features["relay"] = c.relay;
        auto probes = c.receiptsOnly ? J {{"analysis", false}} : probe(c, s.profile);
        features["live_calls"] = !eventsOnly;
        features["demand"] = bool(s.rpcBudget) && !s.readOnly && !eventsOnly;
        features["analysis"] = probes.at("analysis");
        probes.erase("analysis");
        r["probes"] = s.profile.is_null() || c.receiptsOnly ? J(nullptr) : probes;
        if (s.onDemand || eventsOnly)
        {
            auto metrics = snapshot(s, c, active);
            r["queue"] = metrics.at("queue");
            r["alerts"] = J::array();
            if (!r.at("database_readable").get<bool>()) r["alerts"].push_back("database_unavailable");
            if (s.onDemand && !s.readOnly)
            {
                const auto height = std::min(head, s.profile.value("probe_height", head));
                const bool fixed = s.profile.contains("probe_height") && s.profile.at("probe_height") == height;
                auto demandProbes = demandReadiness(c, height, fixed);
                for (const auto& [method, item] : demandProbes.items())
                    observeTrace(method, item.value("reason", ""));
                r["trace_methods"] = traceTimes();
                for (auto& [method, item] : demandProbes.items())
                {
                    r["trace_methods"][method].update(item);
                    if (!item.at("available").get<bool>())
                    {
                        r["alerts"].push_back(method + "_unavailable");
                        if (!r.contains("reason")) r["reason"] = item.at("reason");
                        if (item.contains("retry_after_seconds")) r["retry_after_seconds"] = item.at("retry_after_seconds");
                        features["demand"] = false;
                    }
                }
            }
            if (s.readOnly || !row(c.db, "SELECT hold FROM evm_lineage WHERE hold IS NOT NULL").is_null())
                r["alerts"].push_back("recovery_blocked");
            if (metrics["disk"]["free_bytes"] < 64 * 1024 * 1024) r["alerts"].push_back("disk_low");
            r["ready"] = r.at("alerts").empty();
            return r;
        }
        auto idx = historyStatus(c), watch = graphStatus(c);
        r["index"] = idx;
        r["watch"] = watch;
        auto n = c.traceAddresses.empty() && !c.receiptsOnly ? idx.at("indexed_through")
                                                             : idx.at("verified_through").at("receipts");
        const auto covered = n.is_null() ? c.startBlock - 1 : n.get<int64_t>();
        int64_t lag = std::max<int64_t>(0, head - covered);
        r["lag"] = lag;
        auto metrics = snapshot(s, c, active);
        auto& alerts = r["alerts"] = J::array();
        if (c.receiptsOnly)
        {
            // An operator-supplied prefix or replay never establishes full live coverage.
            if (n.is_null() || !row(c.db,
                                    R"SQL(
                SELECT 1 FROM evm_history_blocks b LEFT JOIN evm_geth_blocks g
                  ON g.chain_id=b.chain_id AND g.height=b.height AND g.source='geth_live'
                WHERE b.chain_id=? AND b.height<=? AND
                      (g.height IS NULL OR g.covered_transactions!=b.tx_count) LIMIT 1
            )SQL",
                                    {c.chainId, n})
                                    .is_null())
                alerts.push_back("live_calls_incomplete");
        }
        else if (features.at("analysis") == false)
        {
            alerts.push_back("trace_unavailable");
            r["reason"] = "trace_unavailable";
        }
        if (s.readOnly || !row(c.db, "SELECT hold FROM evm_lineage WHERE hold IS NOT NULL").is_null())
            alerts.push_back("recovery_blocked");
        try
        {
            r["catalogue_anchor"] = assertCatalogue(c);
        }
        catch (...)
        {
            alerts.push_back("catalogue_stale");
        }
        if (watch.contains("anchor") && !watch.at("anchor").is_null())
        {
            auto& a = watch.at("anchor");
            if (a.at("number") > head || header(c.rpc, a.at("number")).at("hash") != a.at("hash"))
                alerts.push_back("graph_stale");
        }
        auto& queue = r["queue"] = metrics.at("queue");
        if (lag && queue.at("index_unchanged_seconds") > 300) queue["stalled"] = true;
        if (queue.at("stalled") == true) alerts.push_back("history_stalled");
        if (!idx.at("failed_block").is_null() || idx.at("gap_count") > 0 || idx.at("stale") == true)
            alerts.push_back("history_incomplete");
        if (lag > s.maxLag) alerts.push_back("history_lag");
        if (!c.traceAddresses.empty())
        {
            const auto& selection = idx.at("selection");
            if (selection.at("failed") != 0) alerts.push_back("selected_trace_failed");
            if (selection.at("pending") != 0) alerts.push_back("selected_trace_pending");
        }
        if (watch.value("failed", 0) > 0) alerts.push_back("watch_failed");
        auto oldest = row(c.db,
                          "SELECT min(coalesce(cursor,start_block-1)) height FROM evm_dependency_watches w WHERE "
                          "chain_id=? AND NOT EXISTS (SELECT 1 FROM evm_disabled_roles d WHERE d.chain_id=w.chain_id "
                          "AND d.owner=w.owner AND d.role=w.role)",
                          {c.chainId})
                          .at("height");
        r["watch_lag"] = oldest.is_null() ? 0 : std::max<int64_t>(0, head - oldest.get<int64_t>());
        if (r["watch_lag"] > s.maxLag) alerts.push_back("watch_lag");
        if (watch.value("tracked", 0) > 0 && watch.at("tip") > head) alerts.push_back("provider_behind");
        auto unknown =
            row(c.db,
                "SELECT count(*) n,coalesce(max(unixepoch()-coalesce(a.started_at,o.updated_at)),0) age FROM "
                "evm_outcomes o LEFT JOIN evm_attempts a ON a.id=o.id AND a.ordinal=1 WHERE o.state='unknown'");
        r["unknown_submissions"] = unknown.at("n");
        r["oldest_unknown_seconds"] = unknown.at("age");
        if (unknown.at("age") > 300) alerts.push_back("unknown_submission");
        for (auto& [name, j] : metrics.at("jobs").items())
            if (j.value("last_error", int64_t {}) > j.value("last_success", int64_t {}))
                alerts.push_back(name + "_error");
        if (metrics["disk"]["free_bytes"] < 64 * 1024 * 1024) alerts.push_back("disk_low");
        r["ready"] = alerts.empty();
    }
    catch (const Error& e)
    {
        r["reason"] = e.code;
        if (e.retryAfterSeconds > 0) r["retry_after_seconds"] = e.retryAfterSeconds;
        if (s.onDemand) r["capabilities"]["demand"] = false;
    }
    catch (...)
    {
        r["reason"] = "upstream_or_storage_unavailable";
    }
    return r;
}
} // namespace dcn::contracts
