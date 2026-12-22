#include "demand.hpp"

#include <gtest/gtest.h>

namespace dcn::contracts
{
namespace
{
class DemandIndex : public ::testing::Test
{
protected:
    Context c;
    const std::string a = "0x" + std::string(40, 'a'), b = "0x" + std::string(40, 'b');
    const std::string tx = "0x" + std::string(64, 'c'), other = "0x" + std::string(64, 'd');
    std::string hash = "0x" + std::string(64, '1');
    int requests = 0, traces = 0, maxScopes = 10;
    bool empty = false, change = false, badTx = false;
    J single = {{"chain_id", 1}, {"height", 10}};
    J query = {{"chain_id", "1"}, {"height", "10"}};

    J call(uint64_t h, bool child)
    {
        return {{"action", {{"from", child ? b : a}, {"to", child ? a : b}, {"callType", "call"}, {"input", "0x12345678"}}},
                {"type", "call"}, {"blockNumber", h}, {"blockHash", hash}, {"transactionHash", badTx ? other : tx},
                {"transactionPosition", 0}, {"result", {{"gasUsed", "0x10"}, {"output", "0x"}}},
                {"traceAddress", child ? J::array({0}) : J::array()}, {"subtraces", child ? 0 : 1}};
    }

    void SetUp() override
    {
        ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
        sql(c.db, "PRAGMA foreign_keys=ON");
        initDemand(c);
        c.chainId = 1;
        c.confirmations = 2;
        c.rpc = [&](const std::string& method, const J& p) -> J
        {
            ++requests;
            if (method == "eth_chainId") return "0x1";
            if (method == "eth_getBlockByNumber")
            {
                auto tag = p.at(0) == "latest" ? J("0x14") : p.at(0);
                return {{"number", tag}, {"hash", hash}, {"transactions", J::array({tx})}};
            }
            ++traces;
            if (method == "trace_filter")
                return empty ? J::array() : J::array({call(number(p.at(0).at("fromBlock")), true)});
            EXPECT_EQ(method, "trace_block");
            const auto h = number(p.at(0));
            auto result = J::array({call(h, false), call(h, true)});
            if (change) hash = other;
            return result;
        };
        c.reference = c.rpc;
    }
    void TearDown() override { EXPECT_EQ(sqlite3_close(c.db), SQLITE_OK); }
    J post(const J& body) { return demandIndex(c, "POST", body, maxScopes); }
    J get(const J& body) { return demandIndex(c, "GET", body, maxScopes); }
    template<class Work>
    void rejects(Work fn, int status, const std::string& code)
    {
        try
        {
            fn();
            FAIL() << "Expected rejection";
        }
        catch (const Error& e)
        {
            EXPECT_EQ(e.status, status) << e.what();
            EXPECT_EQ(e.code, code) << e.what();
        }
    }
};

TEST_F(DemandIndex, ProbesARealCallAndRejectsAnEmptyOrContradictoryFilter)
{
    const auto original = c.rpc;
    J page = J::array({call(10, false)});
    c.rpc = [&](const std::string& method, const J& p) -> J
    {
        if (method != "trace_filter") return original(method, p);
        const auto& q = p.at(0);
        EXPECT_EQ(q.at("toAddress"), J::array({b}));
        EXPECT_EQ(q.at("fromBlock"), "0xa");
        EXPECT_EQ(q.at("toBlock"), "0xa");
        EXPECT_EQ(q.at("count"), 1);
        EXPECT_EQ(q.at("after"), 0);
        return page;
    };
    auto info = demandReadiness(c, 10, true);
    EXPECT_EQ(info.at("trace_block").at("available"), true);
    EXPECT_EQ(info.at("trace_filter").at("available"), true);
    page[0]["action"]["from"] = b;
    EXPECT_EQ(demandReadiness(c, 10, true).at("trace_filter").at("reason"), "trace_invalid");
    page.clear();
    EXPECT_EQ(demandReadiness(c, 10, true).at("trace_filter").at("reason"), "trace_invalid");
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
}

TEST_F(DemandIndex, ReadinessChecksFullTraceAndRequiresPositiveConfiguredBlock)
{
    const auto original = c.rpc;
    J frames = J::array();
    bool emptyBlock = false;
    c.reference = c.rpc = [&](const std::string& method, const J& p) -> J
    {
        if (method == "trace_block") return frames;
        if (method == "trace_filter") return J::array();
        auto value = original(method, p);
        if (emptyBlock) value["transactions"] = J::array();
        return value;
    };
    EXPECT_EQ(demandReadiness(c, 10, true).at("trace_block").at("reason"), "trace_invalid");
    frames = J::array({call(10, false)}); // Omits the declared child.
    EXPECT_EQ(demandReadiness(c, 10, true).at("trace_block").at("reason"), "trace_invalid");
    frames[0]["blockHash"] = nullptr;
    EXPECT_EQ(demandReadiness(c, 10, true).at("trace_block").at("reason"), "trace_invalid");
    frames.clear();
    emptyBlock = true;
    const auto dynamic = demandReadiness(c, 10, false);
    EXPECT_EQ(dynamic.at("trace_block").at("available"), true);
    EXPECT_EQ(dynamic.at("trace_filter").at("available"), true);
    EXPECT_EQ(demandReadiness(c, 10, true).at("trace_block").at("available"), false);
}

TEST_F(DemandIndex, ReadinessDetectsReorgAndSeparatesTraceFailureCodes)
{
    const auto original = c.rpc;
    bool limited = true;
    c.rpc = [&](const std::string& method, const J& p) -> J
    {
        if (method != "trace_filter") return original(method, p);
        if (!limited) return J::array({call(10, false)});
        Error fault(429, "Quota", "rpc_rate_limited");
        fault.retryAfterSeconds = 300;
        throw fault;
    };
    const auto status = demandReadiness(c, 10, true);
    EXPECT_EQ(status.at("trace_block").at("available"), true);
    EXPECT_EQ(status.at("trace_filter").at("reason"), "rpc_rate_limited");
    EXPECT_EQ(status.at("trace_filter").at("retry_after_seconds"), 300);
    limited = false;
    int headers = 0;
    c.reference = c.rpc = [&, fetch = c.rpc](const std::string& method, const J& p)
    {
        auto value = fetch(method, p);
        if (method == "eth_getBlockByNumber" && ++headers > 2) value["hash"] = other;
        return value;
    };
    rejects([&] { demandReadiness(c, 10, true); }, 409, "reorg");
}

TEST_F(DemandIndex, TraceObservationsRequireAValidatedReadAndIgnoreCacheHits)
{
    J outcomes = J::array();
    const auto observe = [&](const std::string& method, const std::string& reason)
    { outcomes.push_back(J::array({method, reason})); };
    badTx = true;
    rejects([&] { demandIndex(c, "POST", single, maxScopes, observe); }, 502, "trace_invalid");
    badTx = false;
    demandIndex(c, "POST", single, maxScopes, observe);
    demandIndex(c, "POST", single, maxScopes, observe);
    EXPECT_EQ(outcomes, J::array({J::array({"trace_block", "trace_invalid"}), J::array({"trace_block", ""})}));
}

TEST_F(DemandIndex, CacheReadsAreOfflineAndPostRevalidatesWithoutRetracing)
{
    rejects([&] { get(query); }, 404, "not_indexed");
    EXPECT_EQ(requests, 0);
    auto result = post(single);
    EXPECT_EQ(result.at("items").size(), 2u);
    EXPECT_EQ(result.at("complete"), false);
    EXPECT_EQ(result.at("cache_hit"), false);
    EXPECT_EQ(result.at("checked"), true);
    int prior = requests;
    query["address"] = a;
    query["tx_hash"] = tx;
    auto cached = get(query);
    EXPECT_EQ(cached.at("checked"), false);
    ASSERT_EQ(cached.at("items").size(), 1u);
    EXPECT_EQ(cached.at("items").at(0).at("from"), b);
    query["direction"] = "out";
    EXPECT_EQ(get(query).at("items").at(0).at("from"), a);
    query["tx_hash"] = other;
    EXPECT_TRUE(get(query).at("items").empty());
    EXPECT_EQ(requests, prior);
    EXPECT_EQ(post(single).at("cache_hit"), true);
    EXPECT_GT(requests, prior);
    EXPECT_EQ(traces, 1);
}

TEST_F(DemandIndex, CursorPinsSnapshotAndFilters)
{
    single["limit"] = 1;
    auto page = post(single);
    query["cursor"] = page.at("next_cursor");
    auto next = get(query);
    EXPECT_EQ(next.at("next_cursor"), nullptr);
    EXPECT_NE(next.at("items"), page.at("items"));
    auto changed = query;
    changed["address"] = a;
    rejects([&] { get(changed); }, 400, "invalid_request");
    single["refresh"] = true;
    post(single);
    rejects([&] { get(query); }, 409, "stale_cursor");
}

TEST_F(DemandIndex, SparseRangeValidatesTransactionsAndCachesNegativeResults)
{
    J range = {{"chain_id", 1}, {"from_block", 8}, {"to_block", 10}, {"address", a}};
    badTx = true;
    rejects([&] { post(range); }, 502, "trace_invalid");
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
    badTx = false;
    auto result = post(range);
    EXPECT_EQ(result.at("source"), "trace_filter");
    EXPECT_EQ(result.at("items").at(0).at("height"), 8);
    EXPECT_EQ(result.at("items").at(0).at("reverted"), nullptr);
    rejects([&] { get(query); }, 404, "not_indexed");
    range["address"] = b;
    empty = true;
    EXPECT_TRUE(post(range).at("items").empty());
    EXPECT_EQ(post(range).at("cache_hit"), true);
    EXPECT_EQ(traces, 3);
    EXPECT_EQ(demandStats(c).at("scopes"), 2);
}

TEST_F(DemandIndex, ExplicitSourceSelectsIndependentSnapshot)
{
    post(single);
    single["address"] = a;
    EXPECT_EQ(post(single).at("source"), "trace_block");
    single["refresh"] = true;
    EXPECT_EQ(post(single).at("source"), "trace_filter");
    query["address"] = a;
    EXPECT_EQ(get(query).at("source"), "trace_filter");
    query["method"] = "trace_block";
    EXPECT_EQ(get(query).at("source"), "trace_block");
    EXPECT_EQ(traces, 2);
}

TEST_F(DemandIndex, ReorgInvalidatesDescendantsAndRejectsRacingWrite)
{
    post(single);
    single["height"] = 11;
    post(single);
    single["height"] = 10;
    single["refresh"] = true;
    change = true;
    rejects([&] { post(single); }, 409, "reorg");
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_demand_items").at("n"), 0);
    change = false;
    EXPECT_EQ(post(single).at("anchor_hash"), other);
}

TEST_F(DemandIndex, RetentionRemovesOldFramesAndPreservesCurrent)
{
    maxScopes = 1;
    post(single);
    single["height"] = 11;
    post(single);
    rejects([&] { get(query); }, 404, "not_indexed");
    query["height"] = "11";
    EXPECT_EQ(get(query).at("items").size(), 2u);
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_demand_items").at("n"), 2);
}

TEST_F(DemandIndex, BadInputAndUnconfirmedBlocksDoNotTrace)
{
    rejects([&] { post({{"chain_id", 1}, {"from_block", 0}, {"to_block", 2048}, {"address", a}}); }, 400, "invalid_request");
    rejects([&] { post({{"chain_id", 1}, {"from_block", 0}, {"address", a}}); }, 400, "invalid_request");
    rejects([&] { post({{"chain_id", 1}, {"height", 10}, {"method", "trace_filter"}}); }, 400, "invalid_request");
    EXPECT_EQ(requests, 0);
    single["height"] = 19;
    rejects([&] { post(single); }, 409, "not_confirmed");
    EXPECT_EQ(traces, 0);
}

TEST_F(DemandIndex, DisagreementAndBudgetErrorsStopBeforeCommit)
{
    c.reference = [&](const std::string& method, const J& p)
    {
        auto result = c.rpc(method, p);
        if (method == "eth_getBlockByNumber" && p.at(0) == "0xa") result["transactions"] = J::array({other});
        return result;
    };
    rejects([&] { post(single); }, 503, "provider_disagreement");
    c.reference = [](const std::string&, const J&) -> J { fail(429, "Limit", "rpc_budget_exceeded"); };
    rejects([&] { post(single); }, 429, "rpc_budget_exceeded");
    EXPECT_EQ(traces, 0);
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
}

TEST_F(DemandIndex, WorkKeyValidatesAndNormalizesFiltersWithoutRpc)
{
    single["address"] = a;
    const auto key = demandKey(c, single);
    auto defaults = single;
    defaults["address"] = "0x" + std::string(40, 'A');
    defaults["direction"] = "in";
    defaults["limit"] = 100;
    defaults["refresh"] = false;
    EXPECT_EQ(demandKey(c, defaults), key);
    for (const auto& change : {J{{"limit", 20}}, J{{"refresh", true}}, J{{"direction", "out"}},
                               J{{"address", b}}, J{{"method", "trace_filter"}}, J{{"tx_hash", tx}}})
    {
        auto different = single;
        different.update(change);
        EXPECT_NE(demandKey(c, different), key);
    }
    single["cursor"] = "invalid";
    rejects([&] { demandKey(c, single); }, 400, "invalid_request");
    EXPECT_EQ(requests, 0);
}

TEST_F(DemandIndex, ConfirmationsApplyToTheLowerHeadInEitherDirection)
{
    int control = 19;
    bool conflict = false;
    c.reference = [&](const std::string& method, const J& p)
    {
        auto h = c.rpc(method, p);
        if (method == "eth_getBlockByNumber" && p[0] == "latest") h["number"] = quantity(control);
        if (conflict && method == "eth_getBlockByNumber" && p[0] == "0x11") h["hash"] = other;
        return h;
    };
    EXPECT_EQ(tip(c).at("number"), 17);
    single["height"] = 18;
    rejects([&] { post(single); }, 409, "not_confirmed");
    single["height"] = 10;
    conflict = true;
    rejects([&] { post(single); }, 503, "provider_disagreement");
    conflict = false;
    control = 18;
    rejects([&] { post(single); }, 503, "provider_disagreement");
    control = 21;
    c.confirmations = 0;
    rejects([&] { post(single); }, 503, "provider_disagreement");
    EXPECT_EQ(traces, 0);
    c.confirmations = 2;
    EXPECT_EQ(tip(c).at("number"), 18);
    EXPECT_EQ(post(single).at("items").size(), 2u);
    control = 19;
    EXPECT_TRUE(post(single).at("cache_hit").get<bool>());
}

TEST_F(DemandIndex, InterruptedFilterRestartsAtChainIdentityAndPageZero)
{
    const auto original = c.rpc;
    int identity = 0;
    J offsets = J::array();
    c.rpc = [&](const std::string& method, const J& p) -> J
    {
        if (method == "eth_chainId") ++identity;
        if (method != "trace_filter") return original(method, p);
        EXPECT_TRUE(sqlite3_get_autocommit(c.db));
        EXPECT_EQ(demandStats(c).at("scopes"), 0);
        offsets.push_back(p[0].at("after"));
        if (offsets.size() == 2) throw Error(504, "Second page timed out", "rpc_timeout");
        J page = J::array();
        const auto count = offsets.size() == 1 ? 100 : 1;
        for (int i = 0; i < count; ++i)
        {
            auto item = call(10, true);
            item["traceAddress"] = J::array({i});
            page.push_back(std::move(item));
        }
        return page;
    };
    single["address"] = a;
    const auto result = post(single);
    EXPECT_EQ(identity, 2);
    EXPECT_EQ(offsets, J::array({0, 100, 0}));
    EXPECT_EQ(result.at("items").size(), 1u);
    EXPECT_EQ(demandStats(c).at("frames"), 1);
}

TEST_F(DemandIndex, MissingTraceAndRateLimitsDoNotRetryOrReplaceCachedSnapshot)
{
    const auto baseline = post(single).at("items");
    single["refresh"] = true;
    const auto original = c.rpc;
    int attempts = 0;
    Error fault(429, "Rate limited", "rpc_rate_limited");
    c.rpc = [&](const std::string& method, const J& p) -> J
    {
        if (method != "trace_block") return original(method, p);
        ++attempts;
        throw fault;
    };
    rejects([&] { post(single); }, 429, "rpc_rate_limited");
    EXPECT_EQ(attempts, 1);
    fault = Error(503, "Unsupported", "rpc_method_unavailable", -32601);
    rejects([&] { post(single); }, 503, "trace_unavailable");
    EXPECT_EQ(attempts, 2);
    fault = Error(422, "Invalid", "rpc_invalid_request", -32602);
    rejects([&] { post(single); }, 422, "rpc_invalid_request");
    EXPECT_EQ(attempts, 3);
    fault = Error(503, "Disconnected", "node_unavailable");
    rejects([&] { post(single); }, 503, "node_unavailable");
    EXPECT_EQ(attempts, 5);
    EXPECT_EQ(get(query).at("items"), baseline);
}

TEST_F(DemandIndex, ReferenceErrorsKeepTheirMeaningAndTimeoutRetriesAtMostOnce)
{
    int checks = 0;
    c.reference = [&](const std::string&, const J&) -> J
    {
        ++checks;
        if (checks == 1) throw Error(429, "Quota", "rpc_rate_limited");
        throw Error(504, "Timeout", "rpc_timeout");
    };
    rejects([&] { post(single); }, 429, "rpc_rate_limited");
    EXPECT_EQ(checks, 1);
    rejects([&] { post(single); }, 504, "rpc_timeout");
    EXPECT_EQ(checks, 3);
    EXPECT_EQ(traces, 0);
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
}

TEST_F(DemandIndex, AChangedTransactionListAtTheFinalPinBlocksCommit)
{
    const auto original = c.rpc;
    c.reference = c.rpc = [&](const std::string& method, const J& p)
    {
        auto value = original(method, p);
        if (traces && method == "eth_getBlockByNumber" && p[0] == "0xa")
            value["transactions"] = J::array({other});
        return value;
    };
    rejects([&] { post(single); }, 502, "bad_rpc_data");
    EXPECT_EQ(traces, 1);
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
}
} // namespace
} // namespace dcn::contracts
