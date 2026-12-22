#include "live_calls.hpp"

#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace dcn::contracts
{
namespace
{
class LiveCalls : public ::testing::Test
{
protected:
    Context c;
    const std::string a = "0x" + std::string(40, 'a'), b = "0x" + std::string(40, 'b'), d = "0x" + std::string(40, 'd');
    const std::string hash = "0x" + std::string(64, 'a'), parent = "0x" + std::string(64, 'b'),
                      t0 = "0x" + std::string(64, 'c'), t1 = "0x" + std::string(64, 'd');
    J post;
    void SetUp() override
    {
        ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
        c.chainId = 1;
        c.startBlock = 10;
        initHistory(c);
        initLiveCalls(c);
        sql(c.db, "INSERT INTO evm_history_blocks VALUES(1,10,?,?,2,100)", {hash, parent});
        sql(c.db, "INSERT INTO evm_executions VALUES(1,10,0,?,1,'0x11223344abcd','0','0x','41309')", {t0});
        sql(c.db, "INSERT INTO evm_executions VALUES(1,10,1,?,0,'0x','0','0x','29999')", {t1});

        J root = {{"depth", 0},
                  {"op", "CALL"},
                  {"from", a},
                  {"to", b},
                  {"selector", "0x11223344"},
                  {"success", true},
                  {"reverted", false}};
        J inner = {{"depth", 1},
                   {"op", "DELEGATECALL"},
                   {"from", b},
                   {"to", d},
                   {"selector", nullptr},
                   {"success", false},
                   {"reverted", true}};
        J tx = {{"tx_index", 0},
                {"tx_hash", t0},
                {"gas_used", 41309},
                {"success", true},
                {"calls", J::array({root, inner})}};
        post = {{"version", 1},
                {"chain_id", 1},
                {"height", 10},
                {"hash", hash},
                {"parent", parent},
                {"source", "geth_replay"},
                {"transactions", J::array({tx})}};
    }
    void TearDown() override { EXPECT_EQ(sqlite3_close(c.db), SQLITE_OK); }

    J full() const
    {
        auto block = post;
        J tx = block.at("transactions").at(0);
        tx["tx_index"] = 1;
        tx["tx_hash"] = t1;
        tx["success"] = false;
        tx["gas_used"] = 29999;
        tx["calls"][0]["success"] = false;
        tx["calls"][0]["reverted"] = true;
        tx["calls"][0]["selector"] = nullptr;
        tx["calls"][1]["success"] = true;
        block["transactions"].push_back(tx);
        return block;
    }
    J write(const J& block) { return liveCalls(c, "POST", block); }
    J read(J query)
    {
        query["chain_id"] = "1";
        return liveCalls(c, "GET", query);
    }
    template<typename Fn>
    void rejected(const std::string& code, Fn fn)
    {
        try
        {
            fn();
            FAIL() << "Expected " << code;
        }
        catch (const Error& e)
        {
            EXPECT_EQ(e.code, code) << e.what();
        }
    }
};

TEST_F(LiveCalls, AnchorsAndExpandsAReplayedPrefixWithoutClaimingVerifiedCoverage)
{
    auto r = write(post);
    EXPECT_EQ(r.at("inserted_calls"), 2);
    EXPECT_EQ(r.at("covered_transactions"), 1);
    EXPECT_EQ(r.at("block_complete"), false);
    EXPECT_EQ(r.at("complete"), false);
    EXPECT_EQ(r.at("evidence"), "operator_reported");
    EXPECT_EQ(write(post).at("inserted_transactions"), 0);

    auto incomplete = read({{"tx_hash", t1}});
    EXPECT_TRUE(incomplete.at("items").empty());
    ASSERT_EQ(incomplete.at("blocks").size(), 1u);
    EXPECT_EQ(incomplete.at("blocks")[0].at("block_complete"), false);

    initLiveCalls(c);
    r = write(full());
    EXPECT_EQ(r.at("inserted_transactions"), 1);
    EXPECT_EQ(r.at("inserted_calls"), 2);
    EXPECT_EQ(r.at("calls"), 4);
    EXPECT_EQ(r.at("block_complete"), true);
    EXPECT_EQ(r.at("complete"), false);
    EXPECT_EQ(write(post).at("calls"), 4);
    auto live = full();
    live["source"] = "geth_live";
    EXPECT_EQ(write(live).at("inserted_transactions"), 2);

    const auto both = read({{"height", "10"}});
    EXPECT_EQ(both.at("blocks").size(), 2u);
    ASSERT_EQ(both.at("items").size(), 8u);
    EXPECT_EQ(both.at("items")[0]["source"], "geth_live");
    EXPECT_EQ(both.at("items")[2]["source"], "geth_replay");
    const auto incoming = read({{"address", d}, {"source", "geth_replay"}});
    ASSERT_EQ(incoming.at("items").size(), 2u);
    EXPECT_EQ(incoming.at("items")[0]["ordinal"], 1);
    EXPECT_EQ(incoming.at("items")[0]["parent_ordinal"], 0);
    EXPECT_EQ(incoming.at("items")[0]["success"], false);
    EXPECT_EQ(incoming.at("items")[1]["success"], true);
    EXPECT_EQ(incoming.at("items")[1]["reverted"], true);
    EXPECT_EQ(incoming.at("items"),
              read({{"address", b}, {"direction", "out"}, {"source", "geth_replay"}}).at("items"));
    const auto byHash = read({{"tx_hash", t0}, {"source", "geth_live"}});
    ASSERT_EQ(byHash.at("items").size(), 2u);
    EXPECT_TRUE(byHash.at("items")[0]["parent_ordinal"].is_null());
    EXPECT_EQ(byHash.at("items")[0]["selector"], "0x11223344");
    EXPECT_EQ(byHash.at("items")[0]["block_complete"], true);
    EXPECT_EQ(byHash.at("items")[0]["hash"], hash);
    EXPECT_TRUE(read({{"tx_hash", t0}, {"from_block", "11"}}).at("items").empty());
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_observations").at("n"), 0);
    EXPECT_EQ(row(c.db, "SELECT transactions FROM evm_history_progress").at("transactions"), 0);
}

TEST_F(LiveCalls, RejectsUnanchoredOrConflictingEvidenceAndNeverPublishesPartialWrites)
{
    auto report = post;
    report["height"] = 11;
    rejected("live_block_pending", [&] { write(report); });
    report = post;
    report["parent"] = hash;
    rejected("live_block_mismatch", [&] { write(report); });
    sql(c.db, "INSERT INTO evm_history_gaps VALUES(1,10,'missing',0,'receipt',0,0,0)");
    rejected("live_block_pending", [&] { write(post); });
    sql(c.db, "DELETE FROM evm_history_gaps");
    report = full();
    report["transactions"][1]["gas_used"] = 1;
    rejected("live_receipt_mismatch", [&] { write(report); });
    report = full();
    report["transactions"][1]["tx_hash"] = t0;
    rejected("live_receipt_mismatch", [&] { write(report); });
    report = post;
    report["transactions"][0]["calls"][0]["selector"] = "0x00000000";
    rejected("live_receipt_mismatch", [&] { write(report); });
    sql(c.db, "INSERT INTO evm_trace_selection VALUES(1,10,0,?,?,NULL,'pending',0,NULL,0)", {d, b});
    rejected("live_receipt_mismatch", [&] { write(post); });
    EXPECT_TRUE(read({{"height", "10"}}).at("items").empty());
    sql(c.db, "UPDATE evm_trace_selection SET sender=?", {a});
    EXPECT_EQ(write(post).at("calls"), 2);
    report = full();
    report["transactions"][0]["calls"][1]["to"] = a;
    rejected("live_conflict", [&] { write(report); });
    EXPECT_EQ(read({{"height", "10"}}).at("items").size(), 2u);
    EXPECT_EQ(row(c.db, "SELECT state FROM evm_trace_selection").at("state"), "pending");
    sql(c.db,
        "CREATE TRIGGER reject_test BEFORE INSERT ON evm_geth_calls WHEN NEW.tx_index=1 BEGIN SELECT "
        "RAISE(ABORT,'stop'); END;");
    rejected("conflict", [&] { write(full()); });
    EXPECT_EQ(read({{"height", "10"}}).at("blocks")[0]["calls"], 2);
    sql(c.db, "DROP TRIGGER reject_test");
    EXPECT_EQ(write(full()).at("inserted_calls"), 2);
}

TEST_F(LiveCalls, ValidatesTreeShapeRollbackStatusAndRequestBounds)
{
    for (const auto& change : std::vector<std::pair<std::string, J>> {{"depth", 2},
                                                                      {"op", "PUSH0"},
                                                                      {"selector", "0xaa"},
                                                                      {"from", t0},
                                                                      {"to", nullptr},
                                                                      {"success", 0},
                                                                      {"reverted", false},
                                                                      {"unknown", true}})
    {
        auto report = post;
        report["transactions"][0]["calls"][1][change.first] = change.second;
        rejected("invalid_request", [&] { write(report); });
    }
    auto report = full();
    report["transactions"][1]["calls"][1]["reverted"] = false;
    rejected("invalid_request", [&] { write(report); });
    report = post;
    report["transactions"][0]["tx_index"] = 1;
    rejected("invalid_request", [&] { write(report); });
    report = post;
    report["transactions"] = J::array();
    rejected("invalid_request", [&] { write(report); });
    report = post;
    report["transactions"][0]["gas_used"] = UINT64_MAX;
    rejected("invalid_request", [&] { write(report); });
    for (const auto& change : std::vector<std::pair<std::string, J>> {{"chain_id", 2},
                                                                      {"version", 2},
                                                                      {"source", "custom"},
                                                                      {"height", 1.25},
                                                                      {"parent", nullptr},
                                                                      {"hash", "0x1"}})
    {
        auto block = post;
        block[change.first] = change.second;
        rejected("invalid_request", [&] { write(block); });
    }
    rejected("invalid_request", [&] { read(J::object()); });
    rejected("invalid_request", [&] { read({{"height", "10"}, {"from_block", "10"}}); });
    rejected("invalid_request", [&] { read({{"direction", "out"}, {"height", "10"}}); });
    rejected("invalid_request", [&] { read({{"address", b}, {"limit", "1001"}}); });
    rejected("invalid_request", [&] { read({{"address", b}, {"cursor", "AA"}}); });
    rejected("bad_method", [&] { liveCalls(c, "PUT", post); });
    EXPECT_TRUE(read({{"height", "10"}}).at("items").empty());
}

TEST_F(LiveCalls, CursorBindsFiltersAndSnapshotAndReorgDeletesAllSources)
{
    write(post);
    J q = {{"height", "10"}, {"limit", "1"}};
    auto initial = read(q);
    q["cursor"] = initial.at("next_cursor");
    auto next = read(q);
    ASSERT_EQ(next.at("items").size(), 1u);
    EXPECT_EQ(next.at("items")[0].at("ordinal"), 1);
    EXPECT_TRUE(next.at("next_cursor").is_null());
    auto wrong = q;
    wrong["source"] = "geth_live";
    rejected("invalid_request", [&] { read(wrong); });
    write(full());
    rejected("stale_cursor", [&] { read(q); });

    auto live = full();
    live["source"] = "geth_live";
    write(live);
    q.erase("cursor");
    J got = J::array();
    for (int i = 0; i < 10; ++i)
    {
        const auto page = read(q);
        ASSERT_EQ(page.at("items").size(), 1u);
        got.push_back(page.at("items")[0]);
        if (page.at("next_cursor").is_null()) break;
        q["cursor"] = page.at("next_cursor");
    }
    EXPECT_EQ(got, read({{"height", "10"}}).at("items"));
    sql(c.db, "DELETE FROM evm_history_blocks WHERE chain_id=1 AND height=10");
    rejected("stale_cursor", [&] { read(q); });
    auto empty = read({{"height", "10"}});
    EXPECT_TRUE(empty.at("blocks").empty());
    EXPECT_TRUE(empty.at("items").empty());
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_geth_calls").at("n"), 0);
    EXPECT_TRUE(row(c.db, "PRAGMA foreign_key_check").is_null());
}


TEST_F(LiveCalls, NewerReportsPreserveAddressCursorAndCreationUsesNoSelector)
{
    write(full());
    J q = {{"address", b}, {"limit", "1"}};
    const auto first = read(q);
    ASSERT_EQ(first.at("items").size(), 1u);
    EXPECT_EQ(first.at("items").at(0).at("tx_hash"), t0);
    q["cursor"] = first.at("next_cursor");

    const auto t2 = "0x" + std::string(64, 'e');
    sql(c.db, "INSERT INTO evm_history_blocks VALUES(1,11,?,?,1,101)", {t1, hash});
    sql(c.db, "INSERT INTO evm_executions VALUES(1,11,0,?,1,'0x60006000','0','0x','41309')", {t2});
    sql(c.db, "INSERT INTO evm_trace_selection VALUES(1,11,0,?,NULL,?,'pending',0,NULL,0)", {a, b});
    auto report = post;
    report["height"] = 11;
    report["hash"] = t1;
    report["parent"] = hash;
    auto& tx = report["transactions"][0];
    tx["tx_hash"] = t2;
    tx["calls"][0]["op"] = "CREATE";
    rejected("invalid_request", [&] { write(report); });
    tx["calls"][0]["selector"] = nullptr;
    tx["calls"][1]["op"] = "SELFDESTRUCT";
    tx["calls"][1]["success"] = true;
    tx["calls"][1]["reverted"] = false;
    EXPECT_EQ(write(report).at("block_complete"), true);
    const auto second = read(q);
    ASSERT_EQ(second.at("items").size(), 1u);
    EXPECT_EQ(second.at("items").at(0).at("tx_hash"), t1);
    EXPECT_TRUE(second.at("next_cursor").is_null());
    const auto fresh = read({{"address", b}, {"from_block", "10"}, {"to_block", "11"}});
    ASSERT_EQ(fresh.at("items").size(), 3u);
    EXPECT_EQ(fresh.at("items").at(0).at("tx_hash"), t2);
    EXPECT_EQ(fresh.at("items").at(0).at("op"), "CREATE");
    EXPECT_EQ(read({{"tx_hash", t2}}).at("items").at(1).at("op"), "SELFDESTRUCT");
}
TEST_F(LiveCalls, EmptyBlockCountsOnlyAsThatBlocksCoverage)
{
    sql(c.db, "INSERT INTO evm_history_blocks VALUES(1,11,?,?,0,101)", {t1, hash});
    auto empty = post;
    empty["height"] = 11;
    empty["hash"] = t1;
    empty["parent"] = hash;
    empty["transactions"] = J::array();
    EXPECT_EQ(write(empty).at("block_complete"), true);
    EXPECT_EQ(write(empty).at("calls"), 0);
    auto r = read({{"height", "11"}});
    EXPECT_TRUE(r.at("items").empty());
    EXPECT_EQ(r.at("blocks")[0].at("covered_transactions"), 0);
    EXPECT_EQ(r.at("complete"), false);
}
} // namespace
} // namespace dcn::contracts
