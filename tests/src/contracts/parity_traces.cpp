#include "parity_traces.hpp"

#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <vector>

namespace dcn::contracts
{
namespace
{
class ParityTraces : public ::testing::Test
{
protected:
    Context c;
    const std::string a = "0x" + std::string(40, 'a'), b = "0x" + std::string(40, 'b'), d = "0x" + std::string(40, 'd');
    const std::string hash = "0x" + std::string(64, 'a'), other = "0x" + std::string(64, 'b'),
                      tx = "0x" + std::string(64, 'c'), next = "0x" + std::string(64, 'd');
    J block, page, last;
    std::string method;
    int requests = 0;

    J call(J path = J::array(), int children = 0)
    {
        return {{"action", {{"from", a}, {"to", b}, {"callType", "call"}, {"input", "0x01Ab23Ff1122"}}},
                {"blockNumber", 42},
                {"blockHash", hash},
                {"transactionHash", tx},
                {"transactionPosition", 0},
                {"result", {{"gasUsed", "0x4000"}, {"output", "0xdeadbeef"}}},
                {"traceAddress", path},
                {"type", "call"},
                {"subtraces", children}};
    }

    void SetUp() override
    {
        block = {{"number", 42}, {"hash", hash}, {"transactions", J::array({tx})}};
        page = J::array({call()});
        c.rpc = [&](const std::string& m, const J& q)
        {
            ++requests;
            method = m;
            last = q;
            return page;
        };
    }

    J read() { return fetchTraces(c, "trace_block", block, "", ""); }

    template<class Work>
    void rejects(Work fn, int status = 502, const std::string& code = "trace_invalid")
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

TEST_F(ParityTraces, SortsAndRollsBackSubtreesWithoutLeakingPayloads)
{
    auto root = call(J::array(), 2);
    auto parent = call({0}, 1);
    parent["error"] = "Reverted";
    parent["result"] = nullptr;
    parent["action"]["callType"] = "delegatecall";
    auto child = call({0, 0});
    child["action"]["callType"] = "STATICCALL";
    child["action"]["input"] = "0xFF";
    auto sibling = call({1});
    sibling["action"]["callType"] = "callcode";
    sibling["transactionPosition"] = "0x0";
    sibling["blockNumber"] = "0x2a";
    sibling["traceAddress"] = {"0x1"};
    page = J::array({sibling, parent, child, root});
    auto out = read();
    EXPECT_EQ(requests, 1);
    EXPECT_EQ(method, "trace_block");
    EXPECT_EQ(last, J::array({"0x2a"}));
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[0].at("op"), "CALL");
    EXPECT_EQ(out[0].at("selector"), "0x01ab23ff");
    EXPECT_EQ(out[0].at("reverted"), false);
    EXPECT_EQ(out[1].at("op"), "DELEGATECALL");
    EXPECT_EQ(out[1].at("success"), false);
    EXPECT_EQ(out[1].at("reverted"), true);
    EXPECT_EQ(out[2].at("op"), "STATICCALL");
    EXPECT_EQ(out[2].at("trace_address"), J::array({0, 0}));
    EXPECT_EQ(out[2].at("depth"), 2);
    EXPECT_EQ(out[2].at("selector"), nullptr);
    EXPECT_EQ(out[2].at("success"), true);
    EXPECT_EQ(out[2].at("reverted"), true);
    EXPECT_EQ(out[3].at("op"), "CALLCODE");
    EXPECT_EQ(out[3].at("reverted"), false);
    EXPECT_EQ(out[3].at("tx_index"), 0);
    EXPECT_EQ(out[3].at("tx_hash"), tx);
    EXPECT_EQ(out.dump().find("1122"), std::string::npos);
    EXPECT_EQ(out.dump().find("deadbeef"), std::string::npos);
}

TEST_F(ParityTraces, CreationDestructionAndSystemRecords)
{
    auto create = call({0});
    create["type"] = "create";
    create["action"] = {{"from", b}, {"creationMethod", "create2"}};
    create["result"] = {{"address", d}};
    auto suicide = call({1});
    suicide["type"] = "suicide";
    suicide["action"] = {{"address", d}, {"refundAddress", a}};
    suicide["result"] = nullptr;
    auto failed = call();
    failed["transactionPosition"] = 1;
    failed["transactionHash"] = next;
    failed["action"] = {{"from", a}};
    failed["type"] = "create";
    failed["error"] = "out of gas";
    failed.erase("result");
    block["transactions"].push_back(next);
    J reward = {{"type", "reward"},
                {"transactionPosition", nullptr},
                {"transactionHash", nullptr},
                {"blockHash", hash},
                {"blockNumber", 42}};
    auto system = reward;
    system["type"] = "call";
    system["action"] = {{"from", "0xfffffffffffffffffffffffffffffffffffffffe"}};
    page = J::array({reward, call(J::array(), 2), create, suicide, failed, system});
    auto out = read();
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[1].at("op"), "CREATE2");
    EXPECT_EQ(out[1].at("from"), b);
    EXPECT_EQ(out[1].at("to"), d);
    EXPECT_EQ(out[2].at("op"), "SELFDESTRUCT");
    EXPECT_EQ(out[2].at("from"), d);
    EXPECT_EQ(out[2].at("to"), a);
    EXPECT_EQ(out[3].at("op"), "CREATE");
    EXPECT_EQ(out[3].at("to"), nullptr);
    EXPECT_EQ(out[3].at("reverted"), true);
    block["transactions"] = J::array();
    page = J::array({reward, system});
    EXPECT_TRUE(read().empty());
}

TEST_F(ParityTraces, RejectsInvalidBlocksFramesAndIncompleteTrees)
{
    const J badFields = {{"blockNumber", 43},
                         {"blockHash", other},
                         {"transactionHash", next},
                         {"type", "unexpected"},
                         {"subtraces", 1},
                         {"transactionPosition", -1},
                         {"result", nullptr},
                         {"error", false},
                         {"traceAddress", J::array({0})}};
    for (const auto& [key, value] : badFields.items())
    {
        page = J::array({call()});
        page[0][key] = value;
        rejects([&] { read(); });
    }
    for (const auto& invalid : J::array({nullptr, 0.5, -1, "0xaaz", std::numeric_limits<uint64_t>::max()}))
    {
        page = J::array({call()});
        page[0]["transactionPosition"] = invalid;
        rejects([&] { read(); });
    }
    page = J::array({call(), call()});
    rejects([&] { read(); });
    page = J::array({call(J::array(), 1), call({1})});
    rejects([&] { read(); });
    page = J::array({call(J::array(), 1), call({0, 0})});
    rejects([&] { read(); });
    page = J::array();
    rejects([&] { read(); });
    page = J::array({call()});
    page[0]["action"]["input"] = "0xabc";
    rejects([&] { read(); });
    page[0].erase("action");
    rejects([&] { read(); });
    page = J::object();
    rejects([&] { read(); });
}

TEST_F(ParityTraces, SparseFilterDoesNotInventParentStatus)
{
    page = J::array({call({2, 0})});
    auto out = fetchTraces(c, "trace_filter", block, b, "in");
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].at("reverted"), nullptr);
    EXPECT_EQ(method, "trace_filter");
    EXPECT_EQ(last[0].at("toAddress"), J::array({b}));
    EXPECT_FALSE(last[0].contains("fromAddress"));
    EXPECT_EQ(last[0].at("fromBlock"), "0x2a");
    EXPECT_EQ(last[0].at("toBlock"), "0x2a");
    EXPECT_EQ(last[0].at("after"), 0);
    EXPECT_EQ(last[0].at("count"), 100);
    page[0]["error"] = "Reverted";
    out = fetchTraces(c, "trace_filter", block, a, "out");
    EXPECT_EQ(last[0].at("fromAddress"), J::array({a}));
    EXPECT_FALSE(last[0].contains("toAddress"));
    EXPECT_EQ(out[0].at("reverted"), true);
    rejects([&] { fetchTraces(c, "trace_filter", block, b, "out"); });
    rejects([&] { fetchTraces(c, "trace_filter", block, d, "in"); });
    page = J::array();
    EXPECT_TRUE(fetchTraces(c, "trace_filter", block, b, "in").empty());
}

TEST_F(ParityTraces, RangeIsSparseAndHasConsistentAnchors)
{
    auto otherItem = call();
    otherItem["blockNumber"] = 100;
    otherItem["blockHash"] = other;
    otherItem["transactionHash"] = next;
    page = J::array({otherItem, call()});
    const auto out = fetchTraceRange(c, 40, 120, b, "in");
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(requests, 1);
    EXPECT_EQ(last[0].at("fromBlock"), "0x28");
    EXPECT_EQ(last[0].at("toBlock"), "0x78");
    EXPECT_EQ(out[0].at("height"), 42);
    EXPECT_EQ(out[0].at("hash"), hash);
    EXPECT_EQ(out[1].at("height"), 100);
    EXPECT_EQ(out[1].at("hash"), other);
    rejects([&] { fetchTraceRange(c, 40, 80, b, "in"); });
    page[0]["blockNumber"] = 42;
    rejects([&] { fetchTraceRange(c, 40, 80, b, "in"); });
    page[0]["blockHash"] = hash;
    page[0]["traceAddress"] = {1};
    rejects([&] { fetchTraceRange(c, 40, 80, b, "in"); });
    rejects([&] { fetchTraceRange(c, 40, 80, d, "in"); });
}

TEST_F(ParityTraces, FollowsAndBoundsPages)
{
    page = J::array();
    for (int i = 0; i < 100; ++i)
        page.push_back(call({i}));
    auto tail = call({100});
    c.rpc = [&](const auto& m, const J& p)
    {
        EXPECT_EQ(m, "trace_filter");
        EXPECT_EQ(p[0].at("after"), requests * 100);
        EXPECT_EQ(p[0].at("count"), 100);
        ++requests;
        return requests == 1 ? page : J::array({tail});
    };
    auto out = fetchTraceRange(c, 42, 42, b, "in");
    EXPECT_EQ(out.size(), 101u);
    EXPECT_EQ(requests, 2);
    requests = 0;
    c.rpc = [&](const auto&, const J&)
    {
        ++requests;
        return page;
    };
    rejects([&] { fetchTraceRange(c, 42, 42, b, "in"); });
    EXPECT_EQ(requests, 2);
    page.push_back(tail);
    rejects([&] { fetchTraceRange(c, 42, 42, b, "in"); });
    page = J::array({call(std::vector<int>(1026, 0))});
    rejects([&] { fetchTraceRange(c, 42, 42, b, "in"); }, 413, "trace_limit");
}

TEST_F(ParityTraces, UnsupportedAndQuotaErrorsStayDistinct)
{
    c.rpc = [](const auto&, const J&) -> J { throw Error(422, "method not found", "rpc_rejected", -32601); };
    rejects([&] { read(); }, 503, "trace_unavailable");
    c.rpc = [](const auto&, const J&) -> J { throw Error(429, "limit", "rpc_budget_exceeded"); };
    rejects([&] { fetchTraceRange(c, 42, 42, b, "in"); }, 429, "rpc_budget_exceeded");
}

TEST_F(ParityTraces, InvalidFiltersFailBeforeAnyRpc)
{
    EXPECT_THROW(fetchTraceRange(c, 2, 1, b, "in"), Error);
    EXPECT_THROW(fetchTraceRange(c, 0, 10000, b, "in"), Error);
    EXPECT_THROW(fetchTraceRange(c, -1, 42, b, "in"), Error);
    EXPECT_THROW(fetchTraceRange(c, 1, 1, b, "unknown"), Error);
    EXPECT_THROW(fetchTraceRange(c, 1, 1, "0x1", "in"), Error);
    EXPECT_THROW(fetchTraces(c, "eth_call", block, "", ""), Error);
    EXPECT_THROW(fetchTraces(c, "trace_filter", block, "", "in"), Error);
    EXPECT_THROW(fetchTraces(c, "trace_block", block, b, "in"), Error);
    EXPECT_EQ(requests, 0);
}
} // namespace
} // namespace dcn::contracts
