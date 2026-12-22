#include "event_index.hpp"
#include "event_rpc.hpp"

#include <gtest/gtest.h>
#include <vector>

namespace dcn::contracts
{
namespace
{
class EventSync : public ::testing::Test
{
protected:
    Context c;
    std::vector<J> chain, logs;
    J filters = J::array();
    int64_t serial = 1, finalized = -1;
    int64_t maxSpan = 128;
    bool changeOnRead = false, missingTag = false;

    static std::string id(int64_t value)
    {
        auto digits = quantity(value).substr(2);
        return "0x" + std::string(64 - digits.size(), '0') + digits;
    }

    void append(size_t count = 0)
    {
        const auto n = chain.size();
        auto hash = id(serial++), tx = id(serial++);
        const auto parent = n ? chain.back().at("hash") : J(id(0));
        chain.push_back({{"number", quantity(n)}, {"timestamp", quantity(1000 + n)}, {"hash", hash},
                         {"parentHash", parent}, {"transactions", J::array({tx})}});
        logs.push_back(J::array());
        for (size_t i = 0; i < count; ++i)
            logs.back().push_back({{"blockNumber", quantity(n)},
                                   {"blockHash", hash},
                                   {"transactionIndex", "0x0"},
                                   {"transactionHash", tx},
                                   {"logIndex", quantity(i)},
                                   {"address", "0x" + std::string(40, 'A')},
                                   {"data", "0xabCD"},
                                   {"topics", i ? J::array() : J::array({id(9), id(8)})}});
    }

    void resetTo(size_t height)
    {
        chain.resize(height + 1);
        logs.resize(height + 1);
    }

    J respond(const std::string& method, const J& params)
    {
        EXPECT_TRUE(sqlite3_get_autocommit(c.db));
        if (method == "eth_chainId") return quantity(c.chainId);
        if (method == "eth_getBlockByNumber")
        {
            EXPECT_EQ(params[1], false);
            if (params[0] == "latest") return chain.back();
            if (params[0] == "finalized")
            {
                if (missingTag) throw Error(422, "Unknown tag", "rpc_rejected", -32602);
                return finalized < 0 ? J(nullptr) : chain.at(static_cast<size_t>(finalized));
            }
            return chain.at(number(params[0]));
        }
        if (method != "eth_getLogs") throw Error(502, "Unexpected RPC " + method);
        const auto& filter = params.at(0);
        EXPECT_EQ(filter.size(), 2u);
        filters.push_back(filter);
        auto a = number(filter.at("fromBlock")), b = number(filter.at("toBlock"));
        if (b - a + 1 > static_cast<uint64_t>(maxSpan))
            throw Error(422, "block range too wide", "rpc_rejected", -32005);
        J result = J::array();
        for (; a <= b; ++a)
            for (const auto& event : logs.at(a)) result.push_back(event);
        if (changeOnRead) chain.back()["hash"] = id(serial++);
        return result;
    }

    void SetUp() override
    {
        ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
        append();
        c.genesisHash = chain[0].at("hash");
        c.rpc = [this](const auto& method, const J& params) { return respond(method, params); };
        initEventIndex(c);
    }

    void TearDown() override { ASSERT_EQ(sqlite3_close(c.db), SQLITE_OK); }
    J sync(int64_t n = 8, int64_t keep = 0) { return syncEventIndex(c, n, keep); }
    J state() { return row(c.db, "SELECT * FROM event_state"); }
    J records() { return rows(c.db, "SELECT * FROM event_logs ORDER BY height,idx"); }

    void reject(const std::string& code)
    {
        const auto saved = state(), events = records();
        try
        {
            sync();
            FAIL() << "Expected rejection " << code;
        }
        catch (const Error& e)
        {
            EXPECT_EQ(e.code, code) << e.what();
        }
        EXPECT_EQ(saved, state());
        EXPECT_EQ(events, records());
        EXPECT_TRUE(sqlite3_get_autocommit(c.db));
    }
};

TEST_F(EventSync, IncrementalResumeIncludesEmptyBlocksAndAnonymousLogs)
{
    append(2);
    std::swap(logs.back().at(0), logs.back().at(1));
    append();
    EXPECT_EQ(sync().at("indexed"), 3);
    const auto events = records();
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].at("topic0"), id(9));
    EXPECT_EQ(events[0].at("address"), "0x" + std::string(40, 'a'));
    EXPECT_EQ(events[0].at("data"), "0xabcd");
    EXPECT_TRUE(events[1].at("topic0").is_null());
    EXPECT_EQ(events[1].at("topics"), "[]");
    initEventIndex(c);
    EXPECT_EQ(sync().at("indexed"), 0);
    ASSERT_EQ(filters.size(), 1u);
    append(1);
    EXPECT_EQ(sync().at("indexed"), 1);
    EXPECT_EQ(filters.back().at("fromBlock"), "0x3");
    EXPECT_EQ(records().size(), 3u);
}

TEST_F(EventSync, ReorgToEmptyBlockAndReplacementWithNonemptySuffix)
{
    append(1);
    append(2);
    append(1);
    sync();
    const auto first = records().at(0);
    resetTo(2);
    append();
    EXPECT_EQ(sync().at("rolled_back"), 1);
    EXPECT_EQ(records().size(), 3u);
    EXPECT_EQ(state().at("revision"), 1);
    resetTo(1);
    append(1);
    append();
    append(2);
    auto result = sync(1);
    EXPECT_EQ(result.at("rolled_back"), 2);
    EXPECT_EQ(result.at("more"), true);
    EXPECT_EQ(state().at("revision"), 2);
    EXPECT_EQ(records().size(), 2u);
    EXPECT_EQ(records().at(0), first);
    EXPECT_EQ(records().at(1).at("tx_hash"), logs.at(2).at(0).at("transactionHash"));
    EXPECT_EQ(sync().at("indexed"), 2);
    EXPECT_EQ(records().size(), 4u);
}

TEST_F(EventSync, PruningKeepsTheFinalAnchorAndAllUnconfirmedBlocks)
{
    for (int i = 0; i < 6; ++i) append(1);
    c.confirmations = 2;
    finalized = 6;
    sync(8, 2);
    EXPECT_EQ(state().at("finalized"), 4);
    EXPECT_EQ(records().size(), 3u);
    EXPECT_EQ(records().at(0).at("height"), 4);
    initEventIndex(c);
    resetTo(3);
    append(1);
    append(1);
    append(1);
    reject("finality_conflict");
}

TEST_F(EventSync, MissingFinalityTagDoesNotSealNewestBlocks)
{
    missingTag = true;
    append(1);
    append(1);
    sync();
    EXPECT_EQ(state().at("finalized"), -1);
    c.confirmations = 1;
    sync();
    EXPECT_EQ(state().at("finalized"), 1);
    EXPECT_EQ(filters.size(), 1u);
    resetTo(1);
    reject("provider_behind");
}

TEST_F(EventSync, TransientFinalityErrorsNeverAuthorizePruning)
{
    append(1);
    append(1);
    c.confirmations = 1;
    sync(8, 1);
    EXPECT_EQ(state().at("finalized"), -1);
    append();
    c.rpc = [this](const std::string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[0] == "finalized")
            throw Error(422, "Finalized node is synchronizing", "rpc_rejected", -32000);
        return respond(method, params);
    };
    reject("rpc_rejected");
}

TEST_F(EventSync, ControlNodeMustAgreeWithTheIndexedRange)
{
    append(1);
    c.reference = [this](const std::string& method, const J& params)
    {
        auto result = respond(method, params);
        if (method == "eth_getBlockByNumber" && params[0] == "0x1") result["hash"] = id(1234);
        return result;
    };
    reject("provider_disagreement");
}

TEST_F(EventSync, ConfirmedPairIndexesOnlyThroughTheLowerObservedHead)
{
    for (int i = 0; i < 4; ++i) append(1);
    c.confirmations = 2;
    missingTag = true;
    auto behind = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[0] == "latest") return chain.at(3);
        return respond(method, params);
    };
    c.reference = behind;
    auto result = sync();
    EXPECT_EQ(result.at("head"), 3);
    EXPECT_EQ(result.at("tip"), 3);
    EXPECT_EQ(result.at("finalized"), 1);
    EXPECT_EQ(filters.back().at("toBlock"), "0x3");
    EXPECT_EQ(records().size(), 3u);
    std::swap(c.rpc, c.reference);
    EXPECT_EQ(sync().at("indexed"), 0);
    c.rpc = c.reference;
    EXPECT_EQ(sync().at("indexed"), 1);
    EXPECT_EQ(records().size(), 4u);
}

TEST_F(EventSync, HashConflictsInsidePermittedDriftAreNeverRetriedOnSpare)
{
    for (int i = 0; i < 4; ++i) append(1);
    c.confirmations = 2;
    int calls = 0;
    Provider spare;
    spare.call = [&](const std::string& method, const J& params)
    {
        ++calls;
        return respond(method, params);
    };
    for (const std::string point : {"0x1", "0x3"})
    {
        c.reference = [&, point](const std::string& method, const J& params)
        {
            if (method == "eth_getBlockByNumber" && params[0] == "latest") return chain.at(3);
            auto h = respond(method, params);
            if (method == "eth_getBlockByNumber" && params[0] == point) h["hash"] = id(1234);
            return h;
        };
        EventRpcPool pool(c, {spare}, std::chrono::minutes(1));
        EXPECT_THROW(pool.sync(c, 8, 0), Error);
        EXPECT_EQ(pool.snapshot().at("head_retries"), 0);
        EXPECT_EQ(pool.snapshot().at("switches"), 0);
        EXPECT_EQ(state().at("tip"), -1);
        EXPECT_TRUE(records().empty());
    }
    EXPECT_EQ(calls, 0);
}

TEST_F(EventSync, FasterPrimaryCannotAdvanceFinalityPastTheCommonConfirmationDepth)
{
    for (int i = 0; i < 4; ++i) append(1);
    c.confirmations = 2;
    finalized = 4;
    c.reference = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[0] == "latest") return chain.at(3);
        return respond(method, params);
    };
    const auto parent = chain.back().at("parentHash");
    chain.back()["parentHash"] = id(1234);
    reject("reorg");
    chain.back()["parentHash"] = parent;
    const auto committed = sync();
    EXPECT_EQ(committed.at("tip"), 3);
    EXPECT_EQ(committed.at("finalized"), 1);
}

TEST_F(EventSync, HeadSkewBeyondOneBlockRejectsTheEntireRead)
{
    for (int i = 0; i < 4; ++i) append(1);
    c.confirmations = 2;
    c.reference = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[0] == "latest") return chain.at(2);
        return respond(method, params);
    };
    reject("provider_disagreement");
    EXPECT_TRUE(filters.empty());
}

TEST_F(EventSync, RateLimitNeverTriggersRangeSplitting)
{
    append(1);
    append(1);
    int calls = 0;
    c.rpc = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getLogs")
        {
            ++calls;
            throw Error(429, "Rate limited", "rpc_rate_limited", -32005);
        }
        return respond(method, params);
    };
    reject("rpc_rate_limited");
    EXPECT_EQ(calls, 1);
}

TEST_F(EventSync, ControlTransactionOrderMustMatchEvenForAnEmptyBlockOfLogs)
{
    append();
    chain.back()["transactions"].push_back(id(500));
    c.reference = [&](const std::string& method, const J& params)
    {
        auto block = respond(method, params);
        if (method == "eth_getBlockByNumber" && params[0] == "0x1")
            std::swap(block["transactions"][0], block["transactions"][1]);
        return block;
    };
    reject("provider_disagreement");
}

TEST_F(EventSync, RestartRejectsHolesInRetainedHistory)
{
    append(1);
    append(1);
    sync();
    sql(c.db, "DELETE FROM event_blocks WHERE height=1");
    EXPECT_THROW(initEventIndex(c), Error);
}

TEST_F(EventSync, ProviderLimitShortensRangeAndSingleBlockFailurePreservesCursor)
{
    append(1);
    append(1);
    append(1);
    maxSpan = 2;
    EXPECT_EQ(sync().at("more"), true);
    EXPECT_EQ(state().at("tip"), 1);
    ASSERT_EQ(filters.size(), 2u);
    EXPECT_EQ(filters.back().at("toBlock"), "0x1");
    maxSpan = 0;
    reject("rpc_rejected");
    maxSpan = 2;
    EXPECT_EQ(sync().at("more"), false);
    EXPECT_EQ(records().size(), 3u);
}

TEST_F(EventSync, InvalidBatchNeverAdvances)
{
    sync();
    append(2);
    auto original = logs.back();
    const J invalid = {{"blockHash", id(300)}, {"transactionHash", id(900)}, {"logIndex", "0x1"},
                                      {"topics", J::array({id(1), id(2), id(3), id(4), id(5)})},
                                      {"address", "0x1234"}, {"data", "0xgg"}, {"removed", true},
                                      {"blockNumber", "0x1xx"}, {"transactionIndex", "0x5"}};
    for (const auto& [key, value] : invalid.items())
    {
        logs.back() = original;
        logs.back()[0][key] = value;
        reject("bad_rpc_data");
    }
    logs.back() = original;
    logs.back().erase(logs.back().begin());
    reject("bad_rpc_data");
    logs.back() = J::array();
    chain.back()["logsBloom"] = "0x" + std::string(512, 'a');
    reject("bad_rpc_data");
}

TEST_F(EventSync, ChangedEmptyBlockRejectedBeforeCommit)
{
    sync();
    append();
    changeOnRead = true;
    reject("reorg");
}

TEST_F(EventSync, FailedReplacementTransactionRestoresPreviousRowsAndRevision)
{
    append(2);
    sync();
    const auto before = state(), previous = records();
    resetTo(0);
    append(1);
    sql(c.db, "CREATE TRIGGER stop_event BEFORE INSERT ON event_logs BEGIN SELECT RAISE(ABORT,'stopped'); END;");
    EXPECT_THROW(sync(), std::runtime_error);
    EXPECT_EQ(state(), before);
    EXPECT_EQ(records(), previous);
    sql(c.db, "DROP TRIGGER stop_event");
    EXPECT_EQ(sync().at("rolled_back"), 1);
    EXPECT_EQ(records().size(), 1u);
}

TEST_F(EventSync, MismatchedGenesisOrStartingPointDoesNotOverwriteState)
{
    const auto saved = state();
    c.startBlock = 10;
    EXPECT_THROW(initEventIndex(c), Error);
    c.startBlock = 0;
    c.genesisHash = id(10000);
    EXPECT_THROW(initEventIndex(c), Error);
    EXPECT_EQ(state(), saved);
}

TEST_F(EventSync, PublicRangeRestrictionFallsBackToSingleBlocks)
{
    append(1);
    c.rpc = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getLogs" && params[0]["fromBlock"] != params[0]["toBlock"])
            throw Error(422, "Please specify an address", "rpc_rejected", -32701);
        return respond(method, params);
    };
    EXPECT_EQ(sync().at("indexed"), 1);
    EXPECT_EQ(sync().at("tip"), 1);
    EXPECT_EQ(records().size(), 1u);
}

TEST_F(EventSync, RetryRestartsAnEntireBatchAndUsesOriginalPairAfterCooldown)
{
    append(2);
    c.reference = c.rpc;
    bool failing = true;
    int dataCalls = 0, spareIdentity = 0;
    c.rpc = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getLogs")
        {
            ++dataCalls;
            if (failing) throw Error(502, "timeout", "node_unavailable");
        }
        return respond(method, params);
    };
    Provider spare;
    spare.call = [&](const std::string& method, const J& params)
    {
        if (method == "eth_chainId") ++spareIdentity;
        return respond(method, params);
    };
    EventRpcPool pool(c, {spare}, std::chrono::milliseconds(0));
    EXPECT_EQ(pool.sync(c, 8, 0).at("logs"), 2);
    EXPECT_EQ(pool.snapshot().at("primary_slot"), 2);
    EXPECT_EQ(pool.snapshot().at("reference_slot"), 1);
    EXPECT_EQ(spareIdentity, 1);
    failing = false;
    append(1);
    EXPECT_EQ(pool.sync(c, 8, 0).at("logs"), 1);
    EXPECT_EQ(pool.snapshot().at("primary_slot"), 0);
    EXPECT_EQ(pool.snapshot().at("switches"), 2);
    EXPECT_EQ(dataCalls, 2);
    EXPECT_EQ(records().size(), 3u);
}

TEST_F(EventSync, ControlFailureAtLastCheckReplaysAndNeverDuplicates)
{
    append(1);
    int attempts = 0;
    c.reference = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[0] == "0x1")
        {
            ++attempts;
            throw Error(422, "Service unavailable", "rpc_rejected", -32603);
        }
        return respond(method, params);
    };
    EventRpcPool pool(c, {{c.rpc, {}, {}}}, std::chrono::minutes(1));
    EXPECT_EQ(pool.sync(c, 8, 0).at("tip"), 1);
    EXPECT_EQ(pool.snapshot().at("reference_slot"), 2);
    EXPECT_EQ(pool.snapshot().at("primary_slot"), 0);
    EXPECT_EQ(filters.size(), 2u);
    EXPECT_EQ(records().size(), 1u);
    append(2);
    EXPECT_EQ(pool.sync(c, 8, 0).at("logs"), 2);
    EXPECT_EQ(attempts, 1);
    EXPECT_EQ(records().size(), 3u);
}

TEST_F(EventSync, BothUnavailableCannotShareOneSpare)
{
    append(1);
    const auto saved = state();
    Provider spare{c.rpc, {}, {}};
    c.rpc = c.reference = [](const auto&, const J&) -> J { throw Error(502, "timeout", "node_unavailable"); };
    EventRpcPool pool(c, {spare}, std::chrono::minutes(1));
    EXPECT_THROW(pool.sync(c, 8, 0), Error);
    EXPECT_THROW(pool.sync(c, 8, 0), Error);
    EXPECT_EQ(pool.snapshot().at("failures"), 2);
    EXPECT_EQ(state(), saved);
    EXPECT_TRUE(records().empty());
    EventRpcPool two(c, {spare, spare}, std::chrono::minutes(1));
    EXPECT_EQ(two.sync(c, 8, 0).at("tip"), 1);
    EXPECT_EQ(two.snapshot().at("primary_slot"), 2);
    EXPECT_EQ(two.snapshot().at("reference_slot"), 3);
}
TEST_F(EventSync, ConflictingHashAndInvalidDataDoNotRotate)
{
    append(1);
    int contacted = 0;
    Provider spare;
    spare.call = [&](const std::string& method, const J& params)
    {
        ++contacted;
        return respond(method, params);
    };
    const auto saved = state();
    c.reference = [&](const std::string& method, const J& params)
    {
        auto result = respond(method, params);
        if (method == "eth_getBlockByNumber" && params[0] == "latest") result["hash"] = id(999);
        return result;
    };
    EventRpcPool conflict(c, {spare}, std::chrono::minutes(1));
    EXPECT_THROW(conflict.sync(c, 8, 0), Error);
    c.reference = c.rpc;
    logs.back()[0]["blockHash"] = id(1234);
    EventRpcPool invalid(c, {spare}, std::chrono::minutes(1));
    EXPECT_THROW(invalid.sync(c, 8, 0), Error);
    EXPECT_EQ(contacted, 0);
    EXPECT_EQ(state(), saved);
}

TEST_F(EventSync, WrongNetworkOrGenesisOnSpareStopsWithoutCyclingThroughOtherNodes)
{
    append(1);
    const auto saved = state();
    Provider good{c.rpc, {}, {}};
    c.reference = c.rpc;
    c.rpc = [](const auto&, const J&) -> J { throw Error(502, "timeout", "node_unavailable"); };
    for (bool wrongChain : {true, false})
    {
        Provider bad;
        bad.call = [&](const std::string& method, const J& params) -> J
        {
            if (wrongChain && method == "eth_chainId") return "0x1";
            auto r = respond(method, params);
            if (method == "eth_getBlockByNumber" && params[0] == "0x0") r["hash"] = id(340);
            return r;
        };
        EventRpcPool pool(c, {bad, good}, std::chrono::minutes(1));
        EXPECT_THROW(pool.sync(c, 8, 0), Error);
        EXPECT_EQ(pool.snapshot().at("failures"), 1);
        EXPECT_EQ(state(), saved);
    }
}

TEST_F(EventSync, TransientHeadRaceGetsOneFreshSampleAndPersistentLagRequiresCommonHash)
{
    append(1);
    int reads = 0;
    bool persistent = false, conflict = false;
    c.reference = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[0] == "latest" && (++reads == 1 || persistent))
            return chain.at(chain.size() - 2);
        auto block = respond(method, params);
        if (conflict && method == "eth_getBlockByNumber" && params[0] == "0x1") block["hash"] = id(500);
        return block;
    };
    EventRpcPool pool(c, {{c.rpc, {}, {}}}, std::chrono::minutes(1));
    EXPECT_EQ(pool.sync(c, 8, 0).at("tip"), 1);
    EXPECT_EQ(pool.snapshot().at("head_retries"), 1);
    EXPECT_EQ(pool.snapshot().at("switches"), 0);
    persistent = conflict = true;
    append(2);
    EXPECT_THROW(pool.sync(c, 8, 0), Error);
    EXPECT_EQ(pool.snapshot().at("switches"), 0);
    EXPECT_EQ(state().at("tip"), 1);
    conflict = false;
    EXPECT_EQ(pool.sync(c, 8, 0).at("tip"), 2);
    EXPECT_EQ(pool.snapshot().at("reference_slot"), 2);
    EXPECT_EQ(records().size(), 3u);
}

TEST_F(EventSync, RejectedConfigurationAndSingleSourceLocalRecovery)
{
    const std::string a = "http://127.0.0.1:8501", b = "http://127.0.0.1:8502";
    for (auto list : {J("bad"), J::array({a + "/"}), J::array({b}), J::array({"http://127.0.0.1:8503/?token=x"}),
                      J::array({"https://example.org"}), J::array({1}), J::array({b, b, b, b, b})})
        EXPECT_THROW(eventSpares(a, b, list), Error);
    Provider spare{c.rpc, {}, {}};
    c.rpc = [](const auto&, const J&) -> J { throw Error(502, "timeout", "node_unavailable"); };
    EventRpcPool pool(c, {spare}, std::chrono::minutes(1));
    append(1);
    EXPECT_EQ(pool.recent(c), 1);
    EXPECT_EQ(pool.sync(c, 8, 0).at("logs"), 1);
    EXPECT_TRUE(pool.snapshot().at("reference_slot").is_null());
}

TEST_F(EventSync, MissingHistoricalBlockRestartsAtUnchangedCursorButNullFinalityIsValid)
{
    append(2);
    append(1);
    const auto original = c.rpc;
    c.reference = original;
    const auto before = state();
    Provider archive;
    archive.call = [&](const std::string& method, const J& params)
    {
        EXPECT_EQ(state(), before);
        return respond(method, params);
    };
    c.rpc = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[0] == "0x1") return J(nullptr);
        return respond(method, params);
    };
    EventRpcPool pool(c, {archive}, std::chrono::minutes(1));
    const auto result = pool.sync(c, 8, 0);
    EXPECT_EQ(result.at("tip"), 2);
    EXPECT_EQ(result.at("finalized"), -1);
    EXPECT_EQ(pool.snapshot().at("primary_slot"), 2);
    EXPECT_EQ(filters.size(), 2u);
    EXPECT_EQ(records().size(), 3u);
}

TEST_F(EventSync, PrunedLogsAreRecoveredFromArchive)
{
    append(1);
    Provider archive{c.rpc, {}, {}};
    c.reference = c.rpc;
    c.rpc = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getLogs") throw Error(422, "History has been pruned", "rpc_rejected", -32000);
        return respond(method, params);
    };
    EventRpcPool pool(c, {archive}, std::chrono::minutes(1));
    EXPECT_EQ(pool.sync(c, 8, 0).at("logs"), 1);
    EXPECT_EQ(pool.snapshot().at("primary_slot"), 2);
    EXPECT_EQ(records().size(), 1u);
}

TEST_F(EventSync, PropagatingHeadAndEmptyStandbyPinRecoverOnNextPoll)
{
    append(2);
    bool propagating = true;
    c.reference = [&](const std::string& method, const J& params)
    {
        if (propagating && method == "eth_getBlockByNumber" && params[0] == "latest") return chain[0];
        return respond(method, params);
    };
    Provider spare;
    spare.call = [&](const std::string& method, const J& params)
    {
        if (method == "eth_getBlockByNumber" && params[0] == "0x1") return J(nullptr);
        return respond(method, params);
    };
    EventRpcPool pool(c, {spare}, std::chrono::seconds(30));
    const auto saved = state();
    EXPECT_THROW(pool.sync(c, 8, 0), Error);
    EXPECT_EQ(saved, state());
    EXPECT_TRUE(records().empty());
    EXPECT_EQ(pool.snapshot().at("failures"), 2);
    propagating = false;
    EXPECT_EQ(pool.sync(c, 8, 0).at("logs"), 2);
    EXPECT_EQ(pool.snapshot().at("reference_slot"), 1);
    EXPECT_EQ(records().size(), 2u);
}
} // namespace
} // namespace dcn::contracts
