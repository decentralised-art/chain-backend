#include "history.hpp"

#include "live_calls.hpp"
#include "tx.hpp"

#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace dcn::contracts
{
namespace
{
using std::string;
const string sender = "0x" + string(40, 'a');
const string contract = "0x" + string(40, 'b');
const string other = "0x" + string(40, 'c');

string hashOf(size_t n)
{
    auto digits = quantity(n).substr(2);
    return "0x" + string(64 - digits.size(), '0') + digits;
}

J step(int pc, const string& op, J stack = J::array(), int depth = 1)
{
    return {{"pc", pc}, {"op", op}, {"stack", std::move(stack)}, {"depth", depth}};
}

J trace(J logs, bool failed = false)
{
    return {{"structLogs", std::move(logs)}, {"gas", 30000}, {"returnValue", ""}, {"failed", failed}};
}

J writeTrace()
{
    return trace({step(0, "PUSH1"), step(2, "PUSH0", {"2a"}), step(3, "SSTORE", {"2a", "0"}), step(4, "STOP")});
}

template<typename F>
void rejects(const string& code, F action)
{
    try
    {
        action();
        FAIL() << "Expected error " << code;
    }
    catch (const Error& e)
    {
        EXPECT_EQ(e.code, code) << e.what();
    }
}

class ContractHistory : public ::testing::Test
{
protected:
    Context c;
    std::vector<J> blocks;
    std::map<string, J> receipts, traces;
    J simulated = writeTrace();
    J balance = "0xffffffffffffffff", nonce = "0x0", code = "0x600100", output = "0x";
    std::atomic_int blockReceipts = 0, singleReceipts = 0;
    size_t height = 0, serial = 1;

    void SetUp() override
    {
        ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
        c.profileEnabled = true;
        append();
        c.genesisHash = blocks[0].at("hash");
        c.rpc = [this](const string& method, const J& params) { return respond(method, params); };
        initTransactions(c);
        initHistory(c);
    }

    void TearDown() override { ASSERT_EQ(sqlite3_close(c.db), SQLITE_OK); }

    void append()
    {
        height = blocks.size();
        auto parent = blocks.empty() ? J(hashOf(0)) : blocks.back().at("hash");
        blocks.push_back({{"number", quantity(height)},
                          {"hash", hashOf(serial++)},
                          {"parentHash", parent},
                          {"timestamp", quantity(1000 + height)},
                          {"transactions", J::array()},
                          {"baseFeePerGas", "0x7"}});
    }

    string submit(J result = writeTrace(), J to = contract, const string& data = "0xabcd1234", J created = nullptr)
    {
        auto& current = blocks.back();
        auto& txs = current.at("transactions");
        const auto id = hashOf(serial++);
        J common = {{"from", sender},
                    {"to", to},
                    {"blockNumber", current.at("number")},
                    {"transactionIndex", quantity(txs.size())},
                    {"blockHash", current.at("hash")}};
        J tx = common;
        tx.update({{"hash", id}, {"input", data}, {"value", "0x1"}});
        txs.push_back(std::move(tx));
        common.update({{"transactionHash", id},
                       {"status", result.at("failed") == true ? "0x0" : "0x1"},
                       {"gasUsed", quantity(30000)},
                       {"logs", J::array()},
                       {"contractAddress", created}});
        receipts.emplace(id, std::move(common));
        traces.emplace(id, std::move(result));
        return id;
    }

    J respond(const string& method, const J& params)
    {
        if (method == "eth_chainId") return quantity(c.chainId);
        if (method == "eth_getBlockByNumber")
        {
            auto n = params[0] == "latest" ? height : number(params[0]);
            if (n > height) return nullptr;
            auto block = blocks.at(n);
            if (params[1] == false)
                for (auto& tx : block.at("transactions"))
                    tx = J(tx.at("hash"));
            return block;
        }
        if (method == "eth_getBlockTransactionCountByHash")
        {
            for (const auto& block : blocks)
                if (block.at("hash") == params[0]) return quantity(block.at("transactions").size());
            return nullptr;
        }
        if (method == "eth_getTransactionReceipt")
        {
            ++singleReceipts;
            return receipts.at(params[0].get<string>());
        }
        if (method == "eth_getBlockReceipts")
        {
            ++blockReceipts;
            J result = J::array();
            for (const auto& tx : blocks.at(number(params[0])).at("transactions"))
                result.push_back(receipts.at(tx.at("hash").get<string>()));
            return result;
        }
        if (method == "debug_traceTransaction") return traces.at(params[0].get<string>());
        if (method == "debug_traceCall") return simulated;
        if (method == "eth_getCode") return code;
        if (method == "eth_call") return output;
        if (method == "eth_getBalance") return balance;
        if (method == "eth_getTransactionCount") return nonce;
        throw Error(502, method, "node_unavailable");
    }

    J advance(int limit = 16, bool force = false)
    {
        return history(c, "POST", "/index", {{"chain_id", c.chainId}, {"max_blocks", limit}, {"retry_heavy", force}});
    }

    J get(const string& path, J args = J::object())
    {
        args["chain_id"] = std::to_string(c.chainId);
        return history(c, "GET", path, args);
    }

    J byHash(const string& id, bool receiptOnly = false)
    {
        return get("/execution", {{"tx_hash", id}, {"receipt_only", receiptOnly ? "true" : "false"}});
    }

    J simulate(J body)
    {
        body["chain_id"] = c.chainId;
        return history(c, "POST", "/simulate", body);
    }
};

TEST_F(ContractHistory, MissingTraceRetainsWholeReceiptSetAndLaterHistory)
{
    append();
    auto first = submit(), second = submit();
    traces[second] = nullptr;
    append();
    auto later = submit();
    auto partial = advance();
    EXPECT_EQ(partial.at("gap_count"), 1);
    EXPECT_EQ(partial.at("verified_through").at("receipts"), 2);
    EXPECT_EQ(partial.at("verified_through").at("frames"), 0);
    EXPECT_EQ(partial.at("indexed_through"), 0);
    EXPECT_EQ(partial.at("transactions"), 1);
    EXPECT_EQ(partial.at("receipt_count"), 3);
    EXPECT_EQ(partial.at("error"), "incomplete_evidence");
    rejects("trace_pending", [&] { byHash(first); });
    auto receipt = byHash(second, true);
    EXPECT_FALSE(receipt.contains("return_data"));
    EXPECT_EQ(receipt.at("trace_available"), false);
    EXPECT_EQ(byHash(later).at("accesses")[0].at("value"), J(hashOf(42)));
    auto path = "/observations/" + contract;
    rejects("incomplete_range", [&] { get(path, {{"kind", "access"}, {"strict", "true"}}); });
    auto known = get(path, {{"kind", "access"}, {"strict", "true"}, {"from_block", "2"}});
    EXPECT_EQ(known.at("total"), 1);
    EXPECT_EQ(known.at("items")[0].at("tx_hash"), J(later));
    initHistory(c);
    traces[second] = writeTrace();
    auto repaired = advance();
    EXPECT_EQ(repaired.at("complete"), true);
    EXPECT_EQ(repaired.at("transactions"), 3);
    EXPECT_EQ(repaired.at("receipt_count"), 3);
    EXPECT_GT(repaired.at("revision"), partial.at("revision"));
    EXPECT_EQ(get(path, {{"kind", "access"}}).at("total"), 3);
    EXPECT_EQ(byHash(second).at("tx_index"), 1);
}

TEST_F(ContractHistory, ReceiptMismatchIsAGapAndDoesNotMaskLaterBlocks)
{
    append();
    auto bad = submit();
    auto receipt = receipts.at(bad);
    receipts[bad]["transactionIndex"] = "0x1";
    append();
    auto good = submit();
    auto incomplete = advance();
    EXPECT_EQ(incomplete.at("verified_through").at("headers"), 2);
    EXPECT_EQ(incomplete.at("verified_through").at("receipts"), 0);
    EXPECT_EQ(incomplete.at("receipt_count"), 1);
    EXPECT_EQ(incomplete.at("gaps")[0].at("receipts"), false);
    rejects("not_indexed", [&] { byHash(bad, true); });
    EXPECT_EQ(byHash(good).at("success"), true);
    receipts[bad] = receipt;
    EXPECT_EQ(advance().at("complete"), true);
    EXPECT_EQ(byHash(bad).at("block_number"), 1);
}

TEST_F(ContractHistory, RetreatKeepsStoredSuffixAndConfirmedReorgRewindsOnce)
{
    append();
    auto first = submit();
    append();
    auto orphan = submit();
    append();
    EXPECT_EQ(advance().at("complete"), true);
    auto page = get("/observations/" + sender, {{"limit", "1"}});
    EXPECT_EQ(page.at("total"), 2);
    height = 1;
    auto stale = advance();
    EXPECT_EQ(stale.at("source_state"), "provider_behind");
    EXPECT_EQ(stale.at("transactions"), 1);
    EXPECT_EQ(byHash(first).at("stale"), true);
    rejects("not_indexed", [&] { byHash(orphan); });
    height = 3;
    EXPECT_EQ(byHash(orphan).at("stale"), false);
    blocks.resize(2);
    append();
    auto replacement = submit();
    auto branch = get("/index");
    EXPECT_EQ(branch.at("source_state"), "reorg_pending");
    EXPECT_EQ(branch.at("indexed_through"), 1);
    rejects("not_indexed", [&] { byHash(orphan); });
    auto fresh = advance();
    EXPECT_EQ(fresh.at("complete"), true);
    EXPECT_GT(fresh.at("revision"), branch.at("revision"));
    EXPECT_EQ(byHash(replacement).at("success"), true);
    rejects("not_indexed", [&] { byHash(orphan); });
    rejects("stale_cursor", [&] { get("/observations/" + sender, {{"cursor", page.at("next_cursor")}}); });
}

TEST_F(ContractHistory, PagesRemainPinnedAcrossAppendsAndRespectSelectorLifetime)
{
    const auto factory = trace({step(0, "PUSH0"),
                                step(1, "PUSH0", {"0"}),
                                step(2, "PUSH0", {"0", "0"}),
                                step(3, "CREATE", {"0", "0", "0"}),
                                step(4, "STOP", {other})});
    append();
    auto first = submit(factory);
    append();
    submit(writeTrace(), other, "0x12345678");
    append();
    auto second = submit(factory);
    auto status = advance();
    ASSERT_EQ(status.at("complete"), true) << status;
    const auto page = get("/creations", {{"creator", contract}, {"limit", "1"}});
    ASSERT_EQ(page.at("items").size(), 1u);
    EXPECT_EQ(page.at("items")[0].at("tx_hash"), J(first));
    EXPECT_EQ(page.at("items")[0].at("used"), true);
    const auto obs = get("/observations/" + contract, {{"limit", "1"}});
    append();
    submit(factory);
    EXPECT_EQ(advance().at("complete"), true);
    const auto next = get("/creations", {{"creator", contract}, {"cursor", page.at("next_cursor")}});
    ASSERT_EQ(next.at("items").size(), 1u);
    EXPECT_EQ(next.at("items")[0].at("tx_hash"), J(second));
    EXPECT_EQ(next.at("items")[0].at("used"), false);
    EXPECT_EQ(next.at("truncated"), false);
    EXPECT_EQ(get("/observations/" + contract, {{"cursor", obs.at("next_cursor")}}).at("total"), 2);
    rejects("invalid_request", [&] { get("/creations", {{"creator", sender}, {"cursor", page.at("next_cursor")}}); });
    auto uses = get("/creations", {{"selector", "0x12345678"}, {"selector_scope", "usage"}, {"strict", "true"}});
    ASSERT_EQ(uses.at("items").size(), 1u);
    EXPECT_EQ(uses.at("items")[0].at("matched_usage"), true);
    EXPECT_EQ(uses.at("items")[0].at("selector"), "0xabcd1234");
    EXPECT_EQ(get("/creations", {{"selector", "0x12345678"}, {"selector_scope", "creation"}}).at("items").size(), 0u);
    EXPECT_EQ(get("/creations", {{"selector", "0xabcd1234"}, {"used", "false"}}).at("items").size(), 2u);
    EXPECT_EQ(get("/observations/" + other, {{"direction", "in"}, {"offset", "2"}}).at("items").size(), 2u);
}

TEST_F(ContractHistory, ComparisonRequiresReplayAndChecksControlFlow)
{
    append();
    const auto id = submit();
    auto initial = advance();
    ASSERT_EQ(initial.at("complete"), true);
    c.reference = [this](const string& method, const J& args)
    {
        auto result = respond(method, args);
        if (method == "debug_traceTransaction") result["structLogs"][1]["op"] = "CALLVALUE";
        return result;
    };
    rejects("index_profile", [&] { get("/index"); });
    initHistory(c);
    EXPECT_EQ(get("/index").at("gap_count"), 1);
    auto mismatch = advance();
    EXPECT_EQ(mismatch.at("error"), "incomplete_evidence");
    EXPECT_EQ(mismatch.at("evidence_source"), "compared");
    EXPECT_EQ(byHash(id, true).at("trace_available"), false);
    c.reference = c.rpc;
    EXPECT_EQ(advance(1, true).at("complete"), true);
    EXPECT_EQ(byHash(id).at("trace_available"), true);
    c.reference = {};
    initHistory(c);
    EXPECT_EQ(get("/index").at("complete"), true);
}
TEST_F(ContractHistory, ExploratorySimulationDoesNotPublishAndChecksPinnedOutput)
{
    append();
    ASSERT_EQ(advance().at("complete"), true);
    const auto status = get("/index");
    J request = {{"from", sender}, {"to", contract}, {"data", "0x01"}, {"value", "15"}};
    const auto result = simulate(request);
    EXPECT_EQ(result.at("mode"), "exploratory");
    EXPECT_EQ(result.at("assumptions").at("value"), "15");
    EXPECT_EQ(result.at("success"), true);
    EXPECT_EQ(result.at("accesses")[0].at("value"), J(hashOf(42)));
    EXPECT_EQ(result.at("accesses")[0].at("to"), J(contract));
    EXPECT_EQ(result.at("return_data"), "0x");
    output = "0xdead";
    rejects("incomplete_evidence", [&] { simulate(request); });
    simulated = trace({step(0, "PUSH0"), step(1, "PUSH0", {"0"}), step(2, "REVERT", {"0", "0"})}, true);
    const auto reverted = simulate(request);
    EXPECT_EQ(reverted.at("success"), false);
    EXPECT_EQ(reverted.at("frames")[0].at("reverted"), true);
    EXPECT_EQ(reverted.at("result"), J::array());
    EXPECT_EQ(get("/index"), status);
    simulated = writeTrace();
    simulated["structLogs"].erase(1);
    rejects("incomplete_evidence", [&] { simulate(request); });
    simulated = trace(J::array());
    rejects("incomplete_evidence", [&] { simulate(request); });
}

TEST_F(ContractHistory, PreparedSimulationBindsFeesBalanceNonceAndCreation)
{
    J t = {{"to", nullptr},
           {"from", sender},
           {"value", "9"},
           {"data", "0x600100"},
           {"nonce", 0},
           {"gas_limit", "50000"},
           {"max_fee_per_gas", "12"},
           {"max_priority_fee_per_gas", "2"}};
    const auto id = hashOf(990);
    const J payload = {{"transaction", t}};
    sql(c.db,
        "INSERT INTO evm_intents(id,chain_id,expires_at,payload) VALUES(?,?,?,?)",
        {id, c.chainId, 4102444800LL, payload.dump()});
    const J request = {{"intent_id", id}};
    nonce = "0x1";
    rejects("nonce_context", [&] { simulate(request); });
    nonce = "0x0";
    balance = "0x10";
    rejects("insufficient_funds", [&] { simulate(request); });
    balance = "0x100000";
    simulated = trace({step(0, "GASPRICE"), step(1, "BASEFEE", {"9"}), step(2, "STOP", {"9", "0"})});
    rejects("incomplete_evidence", [&] { simulate(request); });
    simulated["structLogs"][2]["stack"][1] = "7";
    const auto result = simulate(request);
    EXPECT_EQ(result.at("mode"), "prepared");
    EXPECT_EQ(result.at("predicted_address"), J(createAddress(sender, 0)));
    EXPECT_EQ(result.at("frames")[0].at("to"), result.at("predicted_address"));
    EXPECT_EQ(result.at("to"), nullptr);
    EXPECT_EQ(result.at("assumptions").at("max_total_cost"), "600009");
    EXPECT_EQ(result.at("assumptions").at("effective_gas_price"), "9");
    blocks[0]["baseFeePerGas"] = "0xd";
    rejects("fee_context", [&] { simulate(request); });
    sql(c.db, "UPDATE evm_intents SET expires_at=1");
    rejects("expired", [&] { simulate(request); });
}

TEST_F(ContractHistory, HeavyRetryBudgetIsScopedAndRateLimited)
{
    append();
    auto id = submit();
    append();
    auto later = submit();
    bool blocked = true;
    std::vector<int> budgets;
    c.rpc = [&](const string& method, const J& params)
    {
        if (method == "debug_traceTransaction" && params[0] == J(id))
        {
            budgets.push_back(traceBudgetMiB);
            if (blocked) fail(502, "Response too large", "too_large");
        }
        return respond(method, params);
    };
    const auto partial = advance();
    EXPECT_EQ(partial.at("gaps")[0].at("category"), "limit");
    EXPECT_EQ(byHash(id, true).at("trace_available"), false);
    EXPECT_EQ(byHash(later).at("trace_available"), true);
    EXPECT_EQ(advance().at("gaps")[0].at("attempts"), 2);
    EXPECT_EQ(traceBudgetMiB, 32);
    blocked = false;
    EXPECT_EQ(advance().at("gap_count"), 1);
    EXPECT_EQ(advance(1, true).at("complete"), true);
    EXPECT_EQ(traceBudgetMiB, 32);
    EXPECT_EQ(budgets, (std::vector<int> {32, 64, 64}));
}

TEST_F(ContractHistory, BulkReceiptsAndBoundedParallelTracesPreserveOrder)
{
    append();
    std::vector<string> hashes;
    for (int i = 0; i < 9; ++i)
        hashes.push_back(submit());
    c.parallelRpc = true;
    std::atomic_int peak = 0, active = 0;
    std::atomic_bool wrongBudget = false;
    c.rpc = [&](const string& method, const J& args)
    {
        if (method == "debug_traceTransaction")
        {
            const auto running = ++active;
            int previous = peak;
            while (previous < running && !peak.compare_exchange_weak(previous, running))
            {
            }
            if (traceBudgetMiB != 8 && args[0] != J(hashes.back())) wrongBudget = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            --active;
        }
        return respond(method, args);
    };
    const auto status = advance();
    EXPECT_EQ(status.at("complete"), true);
    EXPECT_EQ(blockReceipts.load(), 1);
    EXPECT_EQ(singleReceipts.load(), 0);
    EXPECT_FALSE(wrongBudget);
    EXPECT_EQ(active.load(), 0);
    EXPECT_GE(peak.load(), 1);
    EXPECT_LE(peak.load(), 4);
    const auto items = get("/observations/" + sender).at("items");
    ASSERT_EQ(items.size(), hashes.size());
    for (size_t i = 0; i < hashes.size(); ++i)
        EXPECT_EQ(items[i].at("tx_hash"), J(hashes[i]));
}

TEST_F(ContractHistory, InvalidFlagsRangesAndProfileAreRejected)
{
    advance();
    rejects("invalid_request", [&] { get("/observations/" + sender, {{"limit", "01"}}); });
    rejects("invalid_request", [&] { get("/observations/" + sender, {{"strict", "yes"}}); });
    rejects("invalid_request", [&] { get("/observations/" + sender, {{"from_block", "2"}, {"to_block", "1"}}); });
    rejects("invalid_request", [&] { get("/creations", {{"selector_scope", "creation"}}); });
    rejects("invalid_request", [&] { get("/creations", {{"used", "1"}}); });
    rejects("invalid_request", [&] { get("/creations", {{"cursor", "-invalid-"}}); });
    rejects("invalid_request", [&] { advance(129); });
    c.startBlock = 1;
    rejects("index_identity", [&] { get("/index"); });
    c.profileEnabled = false;
    rejects("unsupported_chain", [&] { advance(); });
}

TEST(ContractTrace, HandlesDelegationPendingCallsAndAncestorRollback)
{
    const J tx = {{"from", sender}, {"to", contract}};
    auto result = decodeTrace(trace({step(0, "DELEGATECALL", {other, "ffff"}),
                                     step(0, "TSTORE", {"123", "1"}, 2),
                                     step(1, "STATICCALL", {"1", "ffff"}, 2),
                                     step(2, "STOP", {"1"}, 2),
                                     step(1, "REVERT", {"0", "1"})},
                                    true),
                              tx);
    const auto& frames = result.at("frames");
    ASSERT_EQ(frames.size(), 3u);
    EXPECT_EQ(frames[1].at("to"), J(other));
    EXPECT_EQ(frames[1].at("context"), J(contract));
    EXPECT_EQ(frames[2].at("from"), J(contract));
    EXPECT_EQ(frames[2].at("entered"), false);
    EXPECT_EQ(frames[2].at("path"), J::array({0, 0}));
    EXPECT_EQ(frames[2].at("success"), true);
    EXPECT_EQ(frames[2].at("reverted"), true);
    EXPECT_EQ(result.at("accesses")[0].at("to"), J(contract));
    EXPECT_EQ(result.at("accesses")[0].at("value"), J(hashOf(0x123)));
    EXPECT_EQ(result.at("accesses")[0].at("reverted"), true);
}

TEST(ContractTrace, FailedCreationUnknownContextAndTruncatedContinuations)
{
    const J tx = {{"from", sender}, {"to", contract}};
    const auto create = step(0, "CREATE2", {"1", "1", "0", "0"});
    const auto store = step(0, "SSTORE", {"1", "4"}, 2);
    const auto revert = step(1, "REVERT", {"0", "0"}, 2);
    const auto stop = step(1, "STOP", {"0"});
    const auto decoded = decodeTrace(trace({create, store, revert, stop}), tx);
    EXPECT_EQ(decoded.at("frames")[1].at("to"), nullptr);
    EXPECT_EQ(decoded.at("accesses")[0].at("from"), nullptr);
    EXPECT_EQ(decoded.at("accesses")[0].at("reverted"), true);
    rejects("invalid_trace", [&] { decodeTrace(trace({create, store, stop}), tx); });
    rejects("invalid_trace", [&] { decodeTrace(trace({create, store, revert, step(2, "STOP", {"0"})}), tx); });
    rejects("invalid_trace", [&] { decodeTrace(trace({step(0, "SSTORE", {"0"}), stop}), tx); });
    rejects("invalid_trace", [&] { decodeTrace(trace({step(0, "CALL", {other, "1"}), step(1, "STOP", {"2"})}), tx); });
    rejects("invalid_trace", [&] { decodeTrace(trace({step(0, "SLOAD", {"0"})}, true), tx); });
}

TEST_F(ContractHistory, BatchesAdjacentHeadersAndRejectsChangedEndpoint)
{
    c.parallelRpc = true;
    for (int i = 1; i <= 8; ++i)
    {
        append();
        submit();
    }
    int checks = 0;
    c.rpc = [&](const string& method, const J& params)
    {
        auto result = respond(method, params);
        if (method == "eth_getBlockByNumber" && params[0] != "latest" && params[1] == false) ++checks;
        return result;
    };
    EXPECT_EQ(advance().at("complete"), true);
    EXPECT_EQ(checks, 2);
    append();
    const auto good = submit();
    append();
    const auto disputed = submit();
    c.rpc = [&](const string& method, const J& params)
    {
        auto result = respond(method, params);
        if (method == "eth_getBlockByNumber" && params[0] == "0xa" && params[1] == false) result["hash"] = hashOf(911);
        return result;
    };
    const auto fork = advance();
    EXPECT_EQ(fork.at("failed_block"), 10);
    EXPECT_EQ(fork.at("error"), "reorg");
    EXPECT_EQ(fork.at("indexed_through"), 9);
    EXPECT_EQ(byHash(good).at("success"), true);
    rejects("not_indexed", [&] { byHash(disputed); });
}

TEST_F(ContractHistory, UnsupportedBulkReceiptsAreProbedOncePerAdvance)
{
    c.parallelRpc = true;
    for (int i = 0; i < 4; ++i)
    {
        append();
        for (int j = 0; j < 4; ++j)
            submit();
    }
    int probes = 0;
    c.rpc = [&](const string& method, const J& args)
    {
        if (method == "eth_getBlockReceipts")
        {
            ++probes;
            throw Error(422, "Method unavailable", "rpc_rejected", -32601);
        }
        return respond(method, args);
    };
    EXPECT_EQ(advance(4).at("transactions"), 12);
    EXPECT_EQ(probes, 1);
    EXPECT_EQ(singleReceipts.load(), 12);
    c.rpc = [this](const string& method, const J& args) { return respond(method, args); };
    EXPECT_EQ(advance().at("complete"), true);
    EXPECT_EQ(blockReceipts.load(), 1);
    EXPECT_EQ(singleReceipts.load(), 12);
}

TEST_F(ContractHistory, ReceiptsOnlyPinsCoverageWithoutProbingOrTracingAnyExecution)
{
    c.chainId = 1;
    c.receiptsOnly = true;
    c.profileEnabled = false;
    c.parallelRpc = true;
    std::atomic_int probes = 0;
    c.rpc = [&](const string& method, const J& params)
    {
        if (method.starts_with("debug_"))
        {
            ++probes;
            throw Error(502, "No execution RPC", "rpc_error", -32601);
        }
        return respond(method, params);
    };
    c.reference = c.rpc;
    initHistory(c);
    append();
    const auto tx = submit();
    const auto failed = submit(trace(J::array(), true));
    append();
    const auto later = submit();

    const auto indexed = advance();
    EXPECT_EQ(indexed.at("receipt_only"), true);
    EXPECT_EQ(indexed.at("verified_through").at("headers"), 2);
    EXPECT_EQ(indexed.at("verified_through").at("receipts"), 2);
    EXPECT_EQ(indexed.at("verified_through").at("frames"), nullptr);
    EXPECT_EQ(indexed.at("verified_through").at("accesses"), nullptr);
    EXPECT_EQ(indexed.at("indexed_through"), nullptr);
    EXPECT_EQ(indexed.at("block_hash"), nullptr);
    EXPECT_EQ(indexed.at("complete"), false);
    EXPECT_EQ(indexed.at("transactions"), 0);
    EXPECT_EQ(indexed.at("receipt_count"), 3);
    EXPECT_EQ(indexed.at("gap_count"), 0);
    EXPECT_FALSE(indexed.contains("selection"));
    for (const auto& id : {tx, failed, later})
    {
        const auto receipt = byHash(id, true);
        EXPECT_EQ(receipt.at("success"), id != failed);
        EXPECT_EQ(receipt.at("trace_state"), "not_requested");
        EXPECT_EQ(receipt.at("trace_available"), false);
        EXPECT_TRUE(receipt.at("frames").empty());
        EXPECT_TRUE(receipt.at("accesses").empty());
        EXPECT_FALSE(receipt.contains("return_data"));
        rejects("trace_not_selected", [&] { byHash(id); });
    }
    rejects("unsupported_chain", [&] { get("/observations/" + sender); });
    rejects("unsupported_chain", [&] { get("/creations"); });
    rejects("unsupported_chain", [&] { simulate(J::object()); });
    EXPECT_EQ(advance(16, true).at("transactions"), 0);
    EXPECT_EQ(historyStatus(c).at("receipt_count"), 3);
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_trace_selection").at("n"), 0);
    EXPECT_EQ(probes.load(), 0);
}

TEST_F(ContractHistory, ReceiptsOnlyProfileCannotBeSilentlyReinterpretedOnReopen)
{
    append();
    submit();
    ASSERT_EQ(advance().at("complete"), true);
    c.receiptsOnly = true;
    c.profileEnabled = false;
    rejects("index_profile", [&] { initHistory(c); });

    c.chainId = 1;
    initHistory(c);
    ASSERT_EQ(advance().at("receipt_count"), 1);
    initHistory(c);
    verifyHistoryPolicy(c);
    c.reference = c.rpc;
    rejects("index_profile", [&] { initHistory(c); });
    rejects("index_profile", [&] { verifyHistoryPolicy(c); });
    c.reference = {};
    c.receiptsOnly = false;
    c.profileEnabled = true;
    rejects("index_profile", [&] { initHistory(c); });
    c.traceAddresses = {contract};
    rejects("index_profile", [&] { initHistory(c); });
    c.traceAddresses.clear();
    c.receiptsOnly = true;
    c.profileEnabled = false;
    initHistory(c);
    EXPECT_EQ(historyStatus(c).at("receipt_count"), 1);
    EXPECT_EQ(historyStatus(c).at("complete"), false);
}

TEST_F(ContractHistory, GethReportSurvivesSameBlockRepairButNotCanonicalReorganization)
{
    initLiveCalls(c);
    append();
    const auto id = submit();
    traces[id] = nullptr;
    ASSERT_EQ(advance().at("gap_count"), 1);
    const J call = {{"depth", 0},
                    {"op", "CALL"},
                    {"from", sender},
                    {"to", contract},
                    {"selector", "0xabcd1234"},
                    {"success", true},
                    {"reverted", false}};
    const J tx = {
        {"tx_index", 0}, {"tx_hash", id}, {"gas_used", 30000}, {"success", true}, {"calls", J::array({call})}};
    const J report = {{"version", 1},
                      {"chain_id", c.chainId},
                      {"height", 1},
                      {"hash", blocks[1].at("hash")},
                      {"parent", blocks[1].at("parentHash")},
                      {"source", "geth_live"},
                      {"transactions", J::array({tx})}};
    const J q = {{"chain_id", std::to_string(c.chainId)}, {"height", "1"}};
    ASSERT_EQ(liveCalls(c, "POST", report).at("inserted_calls"), 1);
    const auto before = liveCalls(c, "GET", q);
    ASSERT_EQ(before.at("items").size(), 1u);
    EXPECT_EQ(before.at("items")[0].at("tx_hash"), id);
    EXPECT_EQ(before.at("evidence"), "operator_reported");
    rejects("trace_pending", [&] { byHash(id); });

    traces[id] = writeTrace();
    auto& data = blocks.back().at("transactions")[0].at("input");
    const auto original = data;
    data = "0xffffffff";
    rejects("reorg", [&] { advance(16, true); });
    EXPECT_EQ(liveCalls(c, "GET", q), before);
    EXPECT_EQ(byHash(id, true).at("data"), original);
    data = original;
    const auto repaired = advance(16, true);
    EXPECT_EQ(repaired.at("complete"), true);
    EXPECT_EQ(repaired.at("receipt_count"), 1);
    EXPECT_EQ(repaired.at("transactions"), 1);
    EXPECT_EQ(byHash(id).at("trace_available"), true);
    EXPECT_EQ(liveCalls(c, "GET", q), before);
    EXPECT_EQ(liveCalls(c, "POST", report).at("inserted_calls"), 0);

    blocks.resize(1);
    append();
    const auto replacement = submit();
    ASSERT_EQ(advance().at("receipt_count"), 1);
    EXPECT_EQ(byHash(replacement).at("trace_available"), true);
    EXPECT_TRUE(liveCalls(c, "GET", q).at("items").empty());
    EXPECT_TRUE(liveCalls(c, "GET", q).at("blocks").empty());
    rejects("live_block_mismatch", [&] { liveCalls(c, "POST", report); });
    EXPECT_TRUE(row(c.db, "PRAGMA foreign_key_check").is_null());
}

TEST_F(ContractHistory, SelectiveDirectCreationAndEmitterMatchesAreDeduplicated)
{
    c.traceAddresses = {contract};
    c.parallelRpc = true;
    initHistory(c);
    append();
    const auto direct = submit();
    const auto creation = submit(writeTrace(), nullptr, "0x6000", contract);
    const auto emitted = submit(writeTrace(), other);
    const auto skipped = submit(writeTrace(), other);
    for (const auto& id : {direct, emitted})
    {
        auto& receipt = receipts.at(id);
        receipt["logs"] = J::array({{{"address", contract},
                                     {"transactionHash", id},
                                     {"transactionIndex", receipt.at("transactionIndex")},
                                     {"blockNumber", receipt.at("blockNumber")},
                                     {"blockHash", receipt.at("blockHash")},
                                     {"logIndex", id == direct ? "0x0" : "0x1"},
                                     {"removed", false},
                                     {"topics", J::array()},
                                     {"data", "0x"}}});
    }
    std::atomic_int calls = 0;
    c.rpc = [&](const string& method, const J& params)
    {
        if (method == "debug_traceTransaction") ++calls;
        return respond(method, params);
    };
    const auto status = advance();
    ASSERT_TRUE(status.contains("selection")) << status;
    const auto& selection = status.at("selection");
    EXPECT_EQ(selection.at("addresses"), J::array({contract}));
    EXPECT_EQ(selection.at("candidates"), 3);
    EXPECT_EQ(selection.at("verified"), 3);
    EXPECT_EQ(selection.at("complete"), true);
    EXPECT_EQ(selection.at("through"), 1);
    EXPECT_EQ(status.at("complete"), false);
    EXPECT_EQ(status.at("indexed_through"), nullptr);
    EXPECT_EQ(status.at("verified_through").at("receipts"), 1);
    EXPECT_EQ(status.at("receipt_count"), 4);
    EXPECT_EQ(status.at("transactions"), 3);
    EXPECT_EQ(status.at("gap_count"), 0);
    EXPECT_EQ(calls.load(), 3);
    EXPECT_EQ(blockReceipts.load(), 1);
    EXPECT_EQ(singleReceipts.load(), 0);
    for (const auto& id : {direct, creation, emitted})
    {
        const auto tx = byHash(id);
        EXPECT_EQ(tx.at("trace_available"), true);
        EXPECT_EQ(byHash(id, true).at("trace_state"), "verified");
        ASSERT_EQ(tx.at("accesses").size(), 1u);
    }
    const auto receipt = byHash(skipped, true);
    EXPECT_EQ(receipt.at("trace_state"), "unselected");
    EXPECT_EQ(receipt.at("trace_available"), false);
    EXPECT_FALSE(receipt.contains("return_data"));
    rejects("trace_not_selected", [&] { byHash(skipped); });
    const auto page = get("/observations/" + sender);
    EXPECT_EQ(page.at("complete"), false);
    EXPECT_EQ(page.at("total"), 3);
    rejects("incomplete_range", [&] { get("/observations/" + sender, {{"strict", "true"}}); });
    rejects("incomplete_range", [&] { get("/creations", {{"strict", "true"}}); });
}

TEST_F(ContractHistory, SelectiveReceiptLogIdentityMustMatchBeforeEnqueue)
{
    c.traceAddresses = {contract};
    initHistory(c);
    append();
    const auto id = submit(writeTrace(), other);
    auto& receipt = receipts.at(id);
    receipt["logs"] = J::array({{{"address", contract},
                                 {"transactionHash", hashOf(992)},
                                 {"transactionIndex", "0x0"},
                                 {"blockNumber", receipt.at("blockNumber")},
                                 {"blockHash", receipt.at("blockHash")},
                                 {"logIndex", "0x0"},
                                 {"removed", false},
                                 {"topics", J::array()},
                                 {"data", "0x"}}});
    const auto invalid = advance();
    EXPECT_EQ(invalid.at("gap_count"), 1);
    EXPECT_EQ(invalid.at("receipt_count"), 0);
    EXPECT_EQ(invalid.at("selection").at("candidates"), 0);
    EXPECT_EQ(invalid.at("selection").at("complete"), false);
    rejects("not_indexed", [&] { byHash(id, true); });
    receipt["logs"][0]["transactionHash"] = id;
    const auto repaired = advance(16, true);
    EXPECT_EQ(repaired.at("gap_count"), 0);
    EXPECT_EQ(repaired.at("selection").at("verified"), 1);
    EXPECT_EQ(byHash(id, true).at("trace_state"), "verified");
}

TEST_F(ContractHistory, SelectiveBatchResumesWithoutLosingReceiptsOrRepeatingTraces)
{
    c.traceAddresses = {contract};
    c.traceBatchSize = 1;
    initHistory(c);
    append();
    const auto first = submit();
    const auto second = submit();
    const auto third = submit();
    std::atomic_int calls = 0;
    c.rpc = [&](const string& method, const J& params)
    {
        if (method == "debug_traceTransaction") ++calls;
        return respond(method, params);
    };
    const auto partial = advance();
    EXPECT_EQ(partial.at("selection").at("verified"), 1);
    EXPECT_EQ(partial.at("selection").at("pending"), 2);
    EXPECT_EQ(partial.at("selection").at("complete"), false);
    EXPECT_EQ(partial.at("receipt_count"), 3);
    EXPECT_EQ(partial.at("gap_count"), 0);
    EXPECT_EQ(calls.load(), 1);
    EXPECT_EQ(byHash(first, true).at("trace_state"), "verified");
    EXPECT_EQ(byHash(third, true).at("trace_state"), "pending");
    rejects("trace_pending", [&] { byHash(third); });
    initHistory(c);
    EXPECT_EQ(advance().at("selection").at("verified"), 2);
    EXPECT_EQ(byHash(second).at("trace_available"), true);
    const auto finished = advance();
    EXPECT_EQ(finished.at("selection").at("verified"), 3);
    EXPECT_EQ(finished.at("selection").at("pending"), 0);
    EXPECT_EQ(finished.at("selection").at("complete"), true);
    EXPECT_EQ(finished.at("transactions"), 3);
    EXPECT_EQ(byHash(third).at("trace_available"), true);
    advance();
    EXPECT_EQ(calls.load(), 3);
    EXPECT_EQ(singleReceipts.load(), 3);
}

TEST_F(ContractHistory, SelectiveUnavailableMethodPausesAndRetriesFromStoredReceipts)
{
    c.traceAddresses = {contract};
    initHistory(c);
    std::atomic_int fullBlocks = 0, calls = 0;
    int unavailable = -32601;
    c.rpc = [&](const string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[1] == true) ++fullBlocks;
        if (method == "debug_traceTransaction")
        {
            ++calls;
            if (unavailable) throw Error(422, "Unsupported", "rpc_rejected", unavailable);
        }
        return respond(method, params);
    };
    append();
    const auto first = submit();
    const auto blocked = advance();
    EXPECT_EQ(blocked.at("selection").at("failed"), 1);
    EXPECT_EQ(blocked.at("gap_count"), 0);
    EXPECT_EQ(byHash(first, true).at("trace_state"), "failed");
    rejects("trace_pending", [&] { byHash(first); });
    append();
    const auto later = submit();
    const auto paused = advance();
    EXPECT_EQ(calls.load(), 1);
    EXPECT_EQ(paused.at("scanned_through"), 2);
    EXPECT_EQ(paused.at("receipt_count"), 2);
    EXPECT_EQ(byHash(later, true).at("trace_state"), "pending");
    const auto fullBeforeRetry = fullBlocks.load();
    const auto receiptsBeforeRetry = singleReceipts.load();
    unavailable = -32004;
    advance(16, true);
    EXPECT_EQ(calls.load(), 2);
    advance();
    EXPECT_EQ(calls.load(), 2);
    unavailable = 0;
    const auto recovered = advance(16, true);
    EXPECT_EQ(recovered.at("selection").at("verified"), 2);
    EXPECT_EQ(recovered.at("selection").at("failed"), 0);
    EXPECT_EQ(recovered.at("selection").at("complete"), true);
    EXPECT_EQ(recovered.at("receipt_count"), 2);
    EXPECT_EQ(fullBlocks.load(), fullBeforeRetry);
    EXPECT_EQ(singleReceipts.load(), receiptsBeforeRetry);
    EXPECT_EQ(calls.load(), 4);
}

TEST_F(ContractHistory, SelectiveComparedEvidenceIsIndependentWithinOneBlock)
{
    c.traceAddresses = {contract};
    c.reference = [this](const string& method, const J& args) { return respond(method, args); };
    initHistory(c);
    append();
    const auto first = submit();
    const auto broken = submit();
    const auto last = submit();
    c.reference = [&](const string& method, const J& args)
    {
        auto result = respond(method, args);
        if (method == "debug_traceTransaction" && args[0] == J(broken)) result["structLogs"][1]["op"] = "CALLVALUE";
        return result;
    };
    const auto partial = advance();
    EXPECT_EQ(partial.at("selection").at("verified"), 2);
    EXPECT_EQ(partial.at("selection").at("failed"), 1);
    EXPECT_EQ(partial.at("selection").at("complete"), false);
    EXPECT_EQ(partial.at("transactions"), 2);
    EXPECT_EQ(partial.at("gap_count"), 0);
    EXPECT_EQ(byHash(first).at("trace_available"), true);
    EXPECT_EQ(byHash(last).at("trace_available"), true);
    EXPECT_EQ(byHash(broken, true).at("trace_state"), "failed");
    rejects("trace_pending", [&] { byHash(broken); });
    const auto path = "/observations/" + sender;
    const auto page = get(path, {{"limit", "1"}});
    ASSERT_EQ(page.at("total"), 2);
    c.reference = c.rpc;
    const auto healed = advance(16, true);
    EXPECT_EQ(healed.at("selection").at("verified"), 3);
    EXPECT_EQ(healed.at("selection").at("complete"), true);
    EXPECT_EQ(healed.at("transactions"), 3);
    EXPECT_EQ(get(path).at("total"), 3);
    rejects("stale_cursor", [&] { get(path, {{"cursor", page.at("next_cursor")}}); });
}

TEST_F(ContractHistory, SelectiveReorgDropsVerifiedAndQueuedOrphans)
{
    c.traceAddresses = {contract};
    c.traceBatchSize = 1;
    initHistory(c);
    append();
    const auto verified = submit();
    const auto queued = submit();
    ASSERT_EQ(advance().at("selection").at("pending"), 1);
    EXPECT_EQ(byHash(verified).at("trace_available"), true);
    blocks.resize(1);
    append();
    const auto replacement = submit(writeTrace(), other);
    const auto state = advance();
    EXPECT_EQ(state.at("selection").at("candidates"), 0);
    EXPECT_EQ(state.at("selection").at("verified"), 0);
    EXPECT_EQ(state.at("transactions"), 0);
    EXPECT_EQ(state.at("receipt_count"), 1);
    EXPECT_EQ(byHash(replacement, true).at("trace_state"), "unselected");
    rejects("not_indexed", [&] { byHash(verified, true); });
    rejects("not_indexed", [&] { byHash(queued, true); });
    EXPECT_EQ(get("/observations/" + sender).at("total"), 0);
    EXPECT_TRUE(row(c.db, "PRAGMA foreign_key_check").is_null());
}

TEST_F(ContractHistory, SelectivePolicyCannotRelabelPreviouslyIndexedHistory)
{
    c.traceAddresses = {contract};
    initHistory(c);
    append();
    const auto id = submit();
    ASSERT_EQ(advance().at("selection").at("verified"), 1);
    c.traceAddresses = {other};
    rejects("index_profile", [&] { initHistory(c); });
    c.traceAddresses.clear();
    rejects("index_profile", [&] { initHistory(c); });
    c.traceAddresses = {contract};
    initHistory(c);
    EXPECT_EQ(byHash(id).at("trace_available"), true);
}

TEST_F(ContractHistory, SelectivePolicyRejectsPopulatedFullIndex)
{
    append();
    submit();
    ASSERT_EQ(advance().at("complete"), true);
    c.traceAddresses = {contract};
    rejects("index_profile", [&] { initHistory(c); });
}
} // namespace
} // namespace dcn::contracts
