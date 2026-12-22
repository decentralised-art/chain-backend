#include "demand.hpp"
#include "rpc_budget.hpp"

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
    bool empty = false, changeBlockHash = false, badTx = false;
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
            if (changeBlockHash) hash = other;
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
    J arguments = {{"chain_id", "1"}, {"scope", "demand"}, {"direction", "in"},
                   {"from_block", "10"}, {"to_block", "10"}};
    J dependencies(const std::string& root, const J& params)
    {
        return graph(c, "GET", "/dependencies/" + root, params);
    }
    J observations(const std::string& root, const J& params)
    {
        return history(c, "GET", "/observations/" + root, params);
    }
};

TEST_F(DemandIndex, DemandRelationsAreOfflineAndPreserveBothOrientationsAndTracePositions)
{
    EXPECT_EQ(dependencies(a, arguments).at("cache_coverage"), "none");
    EXPECT_TRUE(observations(a, arguments).at("items").empty());
    EXPECT_EQ(requests, 0);
    const auto raw = post(single).at("items");
    ASSERT_EQ(raw.size(), 2u);
    const auto prior = requests;
    const auto id = raw.at(1).at("evidence_id");
    EXPECT_EQ(id.get<std::string>().size(), 66u);
    EXPECT_NE(id, raw.at(0).at("evidence_id"));
    auto incoming = dependencies(a, arguments);
    EXPECT_EQ(incoming.at("complete"), false);
    EXPECT_EQ(incoming.at("evidence"), "provider_reported");
    EXPECT_EQ(incoming.at("cache_coverage"), "covered");
    ASSERT_EQ(incoming.at("edges").size(), 1u);
    const auto edge = incoming.at("edges").front();
    EXPECT_EQ(edge.at("from"), b);
    EXPECT_EQ(edge.at("to"), a);
    EXPECT_EQ(edge.at("block_hash"), hash);
    EXPECT_EQ(edge.at("evidence_id"), id);
    EXPECT_EQ(observations(a, arguments).at("items").front().at("evidence_id"), id);
    arguments["direction"] = "out";
    EXPECT_EQ(dependencies(b, arguments).at("edges").front(), edge);
    arguments["depth"] = "8";
    const auto graph = dependencies(a, arguments);
    ASSERT_EQ(graph.at("edges").size(), 2u);
    const auto& root = graph.at("edges").at(0);
    const auto& child = graph.at("edges").at(1);
    EXPECT_EQ(root.at("trace_depth"), 0);
    EXPECT_EQ(root.at("depth"), 1);
    EXPECT_EQ(root.at("parent_evidence_id"), nullptr);
    EXPECT_EQ(child.at("trace_depth"), 1);
    EXPECT_EQ(child.at("depth"), 2);
    EXPECT_EQ(child.at("parent_evidence_id"), root.at("evidence_id"));
    EXPECT_EQ(child.at("evidence_id"), id);
    EXPECT_EQ(requests, prior);
}

TEST_F(DemandIndex, SparseOverlapIsDeduplicatedAndConflictsAreExplicit)
{
    const auto report = post({{"chain_id", 1}, {"from_block", 10}, {"to_block", 12}, {"address", a}});
    const auto id = report.at("items").front().at("evidence_id");
    const auto hit = observations(a, arguments);
    EXPECT_EQ(hit.at("cache_coverage"), "covered");
    EXPECT_EQ(hit.at("items").front().at("reverted"), nullptr);
    auto reverse = arguments;
    reverse["direction"] = "out";
    const auto incidental = dependencies(b, reverse);
    EXPECT_EQ(incidental.at("cache_coverage"), "none");
    EXPECT_EQ(incidental.at("edges").front().at("evidence_id"), id);
    arguments["from_block"] = "11";
    arguments["to_block"] = "13";
    const auto noHits = dependencies(a, arguments);
    EXPECT_TRUE(noHits.at("edges").empty());
    EXPECT_EQ(noHits.at("cache_coverage"), "partial");
    post(single);
    arguments["from_block"] = "10";
    auto joined = dependencies(a, arguments);
    ASSERT_EQ(joined.at("edges").size(), 1u);
    EXPECT_EQ(joined.at("edges").front().at("source"), "trace_block");
    EXPECT_EQ(joined.at("edges").front().at("reverted"), false);
    EXPECT_EQ(joined.at("edges").front().at("evidence_id"), id);
    sql(c.db, "UPDATE evm_demand_items SET frame=json_set(frame,'$.selector','0x87654321') WHERE scope_id=1");
    rejects([&] { dependencies(a, arguments); }, 409, "evidence_conflict");
    rejects([&] { observations(a, arguments); }, 409, "evidence_conflict");
}

TEST_F(DemandIndex, ConflictingEndpointsRollBackBeforePublishingEitherDirection)
{
    post(single);
    const auto original = c.rpc;
    const auto target = "0x" + std::string(40, 'e');
    c.rpc = [&](const std::string& method, const J& p) -> J
    {
        auto result = original(method, p);
        if (method == "trace_filter")
        {
            result.front()["action"]["from"] = a;
            result.front()["action"]["to"] = target;
        }
        return result;
    };
    rejects([&] { post({{"chain_id", 1}, {"height", 10}, {"address", target},
                        {"method", "trace_filter"}, {"refresh", true}}); }, 409, "evidence_conflict");
    EXPECT_EQ(demandStats(c).at("scopes"), 1);
    EXPECT_TRUE(dependencies(target, arguments).at("edges").empty());
    EXPECT_EQ(observations(a, arguments).at("items").front().at("from"), b);
    EXPECT_EQ(get(query).at("items").size(), 2u);
}

TEST_F(DemandIndex, DemandGraphCursorBindsFiltersAndRejectsChangedSnapshot)
{
    post(single);
    const auto project = c.project;
    arguments["depth"] = "2";
    arguments["limit"] = "1";
    const auto first = dependencies(a, arguments);
    ASSERT_EQ(first.at("truncated"), true);
    arguments["cursor"] = first.at("next_cursor");
    auto next = dependencies(a, arguments);
    EXPECT_EQ(next.at("edges").front().at("parent_evidence_id"), first.at("edges").front().at("evidence_id"));
    EXPECT_EQ(next.at("next_cursor"), nullptr);
    rejects([&] { dependencies(b, arguments); }, 400, "invalid_request");
    c.project = "another";
    rejects([&] { dependencies(a, arguments); }, 400, "invalid_request");
    c.project = project;
    single["refresh"] = true;
    post(single);
    rejects([&] { dependencies(a, arguments); }, 409, "stale_cursor");
}

TEST_F(DemandIndex, DemandGraphTracksEvictionAndReorgInsideSparseRange)
{
    const auto sparse = post({{"chain_id", 1}, {"from_block", 10}, {"to_block", 12}, {"address", a}});
    hash = other;
    post(single);
    EXPECT_EQ(demandStats(c).at("scopes"), 1);
    const auto current = observations(a, arguments).at("items").front();
    EXPECT_NE(current.at("evidence_id"), sparse.at("items").front().at("evidence_id"));
    EXPECT_EQ(current.at("hash"), other);
    maxScopes = 1;
    post({{"chain_id", 1}, {"height", 14}});
    EXPECT_EQ(dependencies(a, arguments).at("cache_coverage"), "none");
    EXPECT_TRUE(observations(a, arguments).at("items").empty());
}

TEST_F(DemandIndex, DemandEndpointsBoundQueriesAndDistinguishConfirmedEmptyFromMissing)
{
    for (const auto& change : {J{{"depth", "9"}}, J{{"limit", "501"}}, J{{"scope", "mixed"}},
                               J{{"direction", "both"}}, J{{"to_block", "2058"}}, J{{"role", "pt"}}})
    {
        auto body = arguments;
        body.update(change);
        rejects([&] { dependencies(a, body); }, 400, "invalid_request");
    }
    arguments["kind"] = "event";
    rejects([&] { observations(a, arguments); }, 400, "invalid_request");
    arguments.erase("kind");
    arguments.erase("to_block");
    rejects([&] { observations(a, arguments); }, 400, "invalid_request");
    EXPECT_EQ(requests, 0);
    empty = true;
    post({{"chain_id", 1}, {"height", 10}, {"address", a}});
    arguments["to_block"] = "10";
    const auto absent = observations(a, arguments);
    EXPECT_EQ(absent.at("cache_coverage"), "covered");
    EXPECT_EQ(absent.at("complete"), false);
    EXPECT_TRUE(absent.at("items").empty());
}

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
    changeBlockHash = true;
    rejects([&] { post(single); }, 409, "reorg");
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_demand_items").at("n"), 0);
    changeBlockHash = false;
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

TEST_F(DemandIndex, ReferenceVerificationPreservesLocalJobErrors)
{
    c.reference = [](const std::string&, const J&) -> J { fail(409, "Stop", "job_cancelled"); };
    rejects([&] { post(single); }, 409, "job_cancelled");
    c.reference = [](const std::string&, const J&) -> J { fail(503, "Offline", "job_store_unavailable"); };
    rejects([&] { post(single); }, 503, "job_store_unavailable");
    EXPECT_EQ(traces, 0);
}

TEST_F(DemandIndex, CancellationDuringBackoffPreventsSecondAttempt)
{
    int attempts = 0;
    c.rpc = [&](const std::string&, const J&) -> J
    {
        ++attempts;
        fail(504, "Timeout", "rpc_timeout");
    };
    RpcBudget::Scope scope("client", {}, {}, [&]
    { if (attempts) fail(409, "Stop", "job_cancelled"); });
    rejects([&] { post(single); }, 409, "job_cancelled");
    EXPECT_EQ(attempts, 1);
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
}

TEST_F(DemandIndex, CancellationBeforePublicationRollsBackUpdatedFrames)
{
    const auto prior = post(single).at("items");
    single["refresh"] = true;
    RpcBudget::Scope scope("client", {}, {}, [&]
    { if (!sqlite3_get_autocommit(c.db)) fail(409, "Stop", "job_cancelled"); });
    rejects([&] { post(single); }, 409, "job_cancelled");
    EXPECT_TRUE(sqlite3_get_autocommit(c.db));
    EXPECT_EQ(get(query).at("items"), prior);
    EXPECT_EQ(row(c.db, "SELECT id FROM evm_demand_scopes").at("id"), 1);
}

TEST_F(DemandIndex, VerificationAndProxyTriggersAreBoundToWorkIdentity)
{
    const auto key = demandKey(c, single);
    single["verify_traces"] = false;
    EXPECT_EQ(demandKey(c, single), key);
    single["verify_traces"] = true;
    const auto dual = demandKey(c, single);
    EXPECT_NE(dual, key);
    single["proxy_address"] = a;
    const auto proxy = demandKey(c, single);
    EXPECT_NE(proxy, dual);
    single["proxy_address"] = "0x" + std::string(40, 'A');
    EXPECT_EQ(demandKey(c, single), proxy);
    single["proxy_address"] = b;
    EXPECT_NE(demandKey(c, single), proxy);
    single["proxy_address"] = nullptr;
    rejects([&] { post(single); }, 400, "invalid_request");
    single["proxy_address"] = "0x1";
    rejects([&] { post(single); }, 400, "invalid_address");
    single.erase("proxy_address");
    single["verify_traces"] = 1;
    rejects([&] { post(single); }, 400, "invalid_request");
    query["proxy_address"] = a;
    rejects([&] { get(query); }, 400, "invalid_request");
    query.erase("proxy_address");
    query["verify_traces"] = "true";
    rejects([&] { get(query); }, 400, "invalid_request");
    EXPECT_EQ(requests, 0);
}

TEST_F(DemandIndex, DemandVerificationUpgradesSingleAndPinsDualEvidenceToSnapshot)
{
    auto prior = post(single);
    EXPECT_EQ(prior.at("trace_verification"), "single");
    single["verify_traces"] = true;
    single["limit"] = 1;
    int compared = 0;
    c.reference = [&](const std::string& method, const J& p)
    {
        auto result = c.rpc(method, p);
        if (method == "trace_block")
        {
            ++compared;
            std::swap(result.at(0), result.at(1));
            result.at(1)["action"]["callType"] = "CALL";
        }
        return result;
    };
    auto verified = post(single);
    EXPECT_EQ(verified.at("cache_hit"), false);
    EXPECT_EQ(verified.at("trace_verification"), "dual");
    EXPECT_EQ(verified.at("complete"), false);
    EXPECT_EQ(post(single).at("cache_hit"), true);
    EXPECT_EQ(compared, 1);
    EXPECT_EQ(traces, 3);
    query["cursor"] = verified.at("next_cursor");
    auto next = get(query);
    EXPECT_EQ(next.at("trace_verification"), "dual");
    EXPECT_EQ(next.at("items").front(), prior.at("items").back());
    hash = other;
    single["verify_traces"] = false;
    EXPECT_EQ(post(single).at("trace_verification"), "single");
    rejects([&] { get(query); }, 409, "stale_cursor");
    EXPECT_TRUE(rows(c.db, "SELECT * FROM evm_demand_dual").empty());
}

TEST_F(DemandIndex, DualDisagreementAndMissingReferenceNeverPromoteOrReplaceCachedReports)
{
    const auto initial = post(single);
    single["verify_traces"] = true;
    c.reference = {};
    rejects([&] { post(single); }, 503, "trace_reference_unavailable");
    EXPECT_EQ(traces, 1);
    int fault = 1;
    c.reference = [&](const std::string& method, const J& p)
    {
        auto result = c.rpc(method, p);
        if (method != "trace_block") return result;
        if (fault == 1) fail(503, "Unavailable", "rpc_method_unavailable");
        if (fault == 2) fail(429, "Quota", "rpc_budget_exceeded");
        if (fault == 3) result.at(1)["action"]["input"] = "0x1234567800";
        return result;
    };
    rejects([&] { post(single); }, 503, "trace_reference_unavailable");
    fault = 2;
    rejects([&] { post(single); }, 429, "rpc_budget_exceeded");
    fault = 3;
    rejects([&] { post(single); }, 409, "trace_disagreement");
    EXPECT_EQ(get(query).at("items"), initial.at("items"));
    EXPECT_EQ(get(query).at("trace_verification"), "single");
    EXPECT_TRUE(rows(c.db, "SELECT * FROM evm_demand_dual").empty());
    fault = 0;
    EXPECT_EQ(post(single).at("trace_verification"), "dual");
    single["refresh"] = true;
    fault = 3;
    rejects([&] { post(single); }, 409, "trace_disagreement");
    EXPECT_EQ(get(query).at("trace_verification"), "dual");
    EXPECT_EQ(row(c.db, "SELECT id FROM evm_demand_scopes").at("id"), 2);
}

TEST_F(DemandIndex, VerifiedRangeRequiresBothReportsIncludingNegativeResults)
{
    J range = {{"chain_id", 1}, {"from_block", 8}, {"to_block", 10}, {"address", a}, {"verify_traces", true}};
    c.reference = [&](const std::string& method, const J& p)
    {
        return method == "trace_filter" ? J::array() : c.rpc(method, p);
    };
    rejects([&] { post(range); }, 409, "trace_disagreement");
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
    empty = true;
    auto verified = post(range);
    EXPECT_EQ(verified.at("trace_verification"), "dual");
    EXPECT_EQ(verified.at("complete"), false);
    EXPECT_TRUE(verified.at("items").empty());
    empty = false;
    range["refresh"] = true;
    c.reference = [&](const std::string& method, const J& p)
    {
        auto result = c.rpc(method, p);
        if (method == "trace_filter") result.front()["subtraces"] = 1;
        return result;
    };
    rejects([&] { post(range); }, 409, "trace_disagreement");
    c.reference = c.rpc;
    verified = post(range);
    EXPECT_EQ(verified.at("trace_verification"), "dual");
    EXPECT_EQ(verified.at("items").at(0).at("height"), 8);
}

TEST_F(DemandIndex, VerificationChecksBothProvidersBeyondTheFirstPage)
{
    auto original = c.rpc;
    J offsets = J::array();
    auto provider = [&](bool reference) -> Rpc
    {
        return [&, reference](const std::string& method, const J& p)
        {
            if (method != "trace_filter") return original(method, p);
            const int offset = p.at(0).at("after");
            offsets.push_back(J::array({reference, offset}));
            J result = J::array();
            const int count = offset == 0 ? 100 : (reference ? 0 : 1);
            for (int i = 0; i < count; ++i)
            {
                auto item = call(10, true);
                item["traceAddress"] = J::array({i + offset});
                result.push_back(std::move(item));
            }
            return result;
        };
    };
    c.rpc = provider(false);
    c.reference = provider(true);
    single["address"] = a;
    single["verify_traces"] = true;
    rejects([&] { post(single); }, 409, "trace_disagreement");
    EXPECT_EQ(offsets, J::array({J::array({false, 0}), J::array({false, 100}),
                                 J::array({true, 0}), J::array({true, 100})}));
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
}

TEST_F(DemandIndex, SnapshotWithoutVerificationTableNeverClaimsDualVerification)
{
    post(single);
    sql(c.db, "DROP TABLE evm_demand_dual");
    EXPECT_EQ(get(query).at("trace_verification"), "single");
    initDemand(c);
    EXPECT_EQ(get(query).at("trace_verification"), "single");
    single["verify_traces"] = true;
    EXPECT_EQ(post(single).at("trace_verification"), "dual");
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
