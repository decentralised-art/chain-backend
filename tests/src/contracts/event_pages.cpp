#include "event_index.hpp"

#include <gtest/gtest.h>

namespace dcn::contracts
{
namespace
{
class EventPages : public ::testing::Test
{
protected:
    Context c;
    const std::string first = "0x" + std::string(40, 'a'), second = "0x" + std::string(40, 'b');
    const std::string topic = "0x" + std::string(64, 'c');

    static std::string hash(int n)
    {
        const auto digits = quantity(n).substr(2);
        return "0x" + std::string(64 - digits.size(), '0') + digits;
    }

    void SetUp() override
    {
        ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
        c.startBlock = 10;
        c.genesisHash = hash(0);
        initEventIndex(c);
    }

    void TearDown() override { ASSERT_EQ(sqlite3_close(c.db), SQLITE_OK); }

    void block(int height)
    {
        sql(c.db, "INSERT INTO event_blocks(height,hash,parent,ts) VALUES(?,?,?,?)",
            {height, hash(height), hash(height - 1), height * 12});
        sql(c.db, "UPDATE event_state SET tip=?", {height});
    }

    void emitLog(int height, int index, const std::string& emitter, bool anonymous = false)
    {
        auto topics = anonymous ? J::array() : J::array({topic});
        sql(c.db, "INSERT INTO event_logs(height,idx,tx_pos,tx_hash,address,topic0,topics,data) VALUES(?,?,?,?,?,?,?,?)",
            {height, index, index, hash(height * 100 + index), emitter, anonymous ? J(nullptr) : J(topic),
             topics.dump(), "0x1234"});
    }

    void seed()
    {
        block(10);
        emitLog(10, 0, first);
        block(11);
        block(12);
        emitLog(12, 0, first);
        emitLog(12, 1, second, true);
        sql(c.db, "UPDATE event_state SET finalized=11");
    }

    J events(const J& filters = J::object()) { return readEventIndex(c, "/events", filters); }
    J changes(const J& filters = J::object()) { return readEventIndex(c, "/event-changes", filters); }

    void reject(const std::string& path, const J& params, int status)
    {
        try
        {
            readEventIndex(c, path, params);
            FAIL() << "Unexpected success for " << params;
        }
        catch (const Error& e)
        {
            EXPECT_EQ(e.status, status) << e.what();
            if (status == 409)
            {
                EXPECT_EQ(e.code, "stale_cursor");
            }
        }
        EXPECT_TRUE(sqlite3_get_autocommit(c.db));
    }
};

TEST_F(EventPages, EmptyWindowResumesFromFirstBlock)
{
    auto start = events();
    EXPECT_TRUE(start.at("items").empty());
    EXPECT_TRUE(start.at("next_cursor").is_null());
    auto status = readEventIndex(c, "/event-index", J::object());
    EXPECT_EQ(status.at("tip"), 9);
    EXPECT_EQ(status.at("start"), 10);
    EXPECT_EQ(status.at("earliest"), 10);
    EXPECT_TRUE(status.at("tip_hash").is_null());
    auto pending = changes({{"finalized", "true"}, {"from_block", "0"}});
    auto resumed = changes({{"finalized", "true"}, {"from_block", "0"}, {"cursor", pending.at("next_cursor")}});
    EXPECT_TRUE(resumed.at("items").empty());
    block(10);
    emitLog(10, 0, first);
    auto delta = changes({{"cursor", start.at("changes_cursor")}});
    ASSERT_EQ(delta.at("items").size(), 1U);
    EXPECT_EQ(delta.at("items")[0].at("block_number"), 10);
    EXPECT_FALSE(delta.at("has_more").get<bool>());
    EXPECT_TRUE(changes({{"cursor", delta.at("next_cursor")}}).at("items").empty());
}

TEST_F(EventPages, DescendingPagesStayPinnedWhileHeadAdvances)
{
    seed();
    auto page1 = events({{"limit", "1"}});
    ASSERT_EQ(page1.at("items").size(), 1U);
    const auto& item = page1.at("items").front();
    EXPECT_EQ(item.at("block_hash"), hash(12));
    EXPECT_EQ(item.at("address"), second);
    EXPECT_EQ(item.at("transaction_hash"), hash(1201));
    EXPECT_EQ(item.at("transaction_index"), 1);
    EXPECT_EQ(item.at("log_index"), 1);
    EXPECT_EQ(item.at("timestamp"), 144);
    EXPECT_EQ(item.at("topics"), J::array());
    EXPECT_FALSE(item.contains("data"));
    EXPECT_FALSE(item.at("finalized").get<bool>());
    block(13);
    emitLog(13, 0, second);
    auto page2 = events({{"cursor", page1.at("next_cursor")}});
    ASSERT_EQ(page2.at("items").size(), 2U);
    EXPECT_EQ(page2.at("items")[0].at("transaction_hash"), hash(1200));
    EXPECT_EQ(page2.at("items")[1].at("transaction_hash"), hash(1000));
    EXPECT_TRUE(page2.at("items")[1].at("finalized").get<bool>());
    EXPECT_TRUE(page2.at("next_cursor").is_null());
    EXPECT_EQ(page2.at("through"), 12);
    auto newItems = changes({{"cursor", page2.at("changes_cursor")}});
    ASSERT_EQ(newItems.at("items").size(), 1U);
    EXPECT_EQ(newItems.at("items")[0].at("block_number"), 13);
}

TEST_F(EventPages, CombinesFiltersWithOneHundredAddresses)
{
    seed();
    auto list = second + "," + first;
    for (int i = 0; i < 98; ++i) list += ",0x" + hash(i).substr(26);
    auto page = events({{"address", list}, {"topic0", topic}, {"from_block", "11"}, {"to_block", "12"},
                        {"include_data", "true"}});
    ASSERT_EQ(page.at("items").size(), 1U);
    EXPECT_EQ(page.at("items")[0].at("transaction_hash"), hash(1200));
    EXPECT_EQ(page.at("items")[0].at("data"), "0x1234");
    EXPECT_EQ(page.at("items")[0].at("topics"), J::array({topic}));
    auto one = events({{"tx_hash", hash(1201)}, {"address", second}});
    ASSERT_EQ(one.at("items").size(), 1U);
    EXPECT_EQ(one.at("items")[0].at("log_index"), 1);
    auto upper = events({{"to_block", "11"}, {"address", first + "," + first}});
    EXPECT_EQ(upper.at("items").size(), 1U);
    reject("/events", {{"address", list + "," + first}}, 400);
}

TEST_F(EventPages, AscendingCursorCoversEmptyAndPartiallyReadBlocks)
{
    seed();
    auto initial = changes({{"limit", "2"}});
    ASSERT_EQ(initial.at("items").size(), 2U);
    EXPECT_EQ(initial.at("items")[0].at("block_number"), 10);
    EXPECT_EQ(initial.at("items")[1].at("log_index"), 0);
    EXPECT_TRUE(initial.at("has_more").get<bool>());
    block(13);
    auto tail = changes({{"cursor", initial.at("next_cursor")}});
    ASSERT_EQ(tail.at("items").size(), 1U);
    EXPECT_EQ(tail.at("items")[0].at("log_index"), 1);
    EXPECT_FALSE(tail.at("has_more").get<bool>());
    block(14);
    emitLog(14, 0, second);
    auto appended = changes({{"cursor", tail.at("next_cursor")}});
    ASSERT_EQ(appended.at("items").size(), 1U);
    EXPECT_EQ(appended.at("items")[0].at("block_number"), 14);
}

TEST_F(EventPages, FinalizedFeedAdvancesEvenWhenTipIsUnchanged)
{
    seed();
    auto page = events({{"finalized", "true"}});
    ASSERT_EQ(page.at("items").size(), 1U);
    auto cursor = page.at("changes_cursor");
    EXPECT_TRUE(changes({{"finalized", "true"}, {"cursor", cursor}}).at("items").empty());
    sql(c.db, "UPDATE event_state SET finalized=12");
    auto promoted = changes({{"finalized", "true"}, {"cursor", cursor}});
    ASSERT_EQ(promoted.at("items").size(), 2U);
    EXPECT_TRUE(promoted.at("items")[0].at("finalized").get<bool>());
    EXPECT_TRUE(promoted.at("items")[1].at("finalized").get<bool>());
}

TEST_F(EventPages, RejectsMalformedQueriesAndMismatchedCursors)
{
    seed();
    reject("/event-index", {{"limit", "1"}}, 400);
    reject("/events", {{"limit", "0"}}, 400);
    reject("/events", {{"limit", "101"}}, 400);
    reject("/events", {{"limit", 1}}, 400);
    reject("/events", {{"from_block", "20"}, {"to_block", "19"}}, 400);
    reject("/events", {{"address", first + ","}}, 400);
    reject("/events", {{"topic0", first}}, 400);
    reject("/events", {{"tx_hash", "invalid"}}, 400);
    reject("/events", {{"finalized", "yes"}}, 400);
    reject("/events", {{"other", ""}}, 400);
    reject("/events", {{"cursor", "!"}}, 400);
    auto cursor = events({{"limit", "1"}}).at("next_cursor");
    reject("/event-changes", {{"cursor", cursor}}, 400);
    reject("/events", {{"cursor", cursor}, {"address", second}}, 400);
    reject("/events", {{"cursor", cursor}, {"include_data", "true"}}, 400);
}

TEST_F(EventPages, ReorgOrMissingAnchorInvalidatesCursors)
{
    seed();
    auto page = events({{"limit", "1"}});
    sql(c.db, "UPDATE event_blocks SET hash=? WHERE height=12", {hash(99)});
    reject("/events", {{"cursor", page.at("next_cursor")}}, 409);
    reject("/event-changes", {{"cursor", page.at("changes_cursor")}}, 409);
    sql(c.db, "UPDATE event_blocks SET hash=? WHERE height=12", {hash(12)});
    sql(c.db, "UPDATE event_state SET revision=revision+1");
    reject("/events", {{"cursor", page.at("next_cursor")}}, 409);
    reject("/event-changes", {{"cursor", page.at("changes_cursor")}}, 409);
}

TEST_F(EventPages, PruningInvalidatesUnreadRangesOnly)
{
    seed();
    auto page = events({{"limit", "1"}});
    auto delta = changes({{"limit", "1"}});
    sql(c.db, "DELETE FROM event_logs WHERE height=10; DELETE FROM event_blocks WHERE height=10");
    const auto continued = events({{"cursor", page.at("next_cursor")}});
    ASSERT_EQ(continued.at("items").size(), 1U);
    EXPECT_EQ(continued.at("items")[0].at("log_index"), 0);
    EXPECT_TRUE(continued.at("range_truncated").get<bool>());
    reject("/event-changes", {{"cursor", delta.at("next_cursor")}}, 409);
    auto tail = changes({{"cursor", page.at("changes_cursor")}});
    EXPECT_TRUE(tail.at("items").empty());
    EXPECT_TRUE(tail.at("range_truncated").get<bool>());
    EXPECT_EQ(tail.at("earliest"), 11);
}

TEST_F(EventPages, PrunedPositionAndForeignIndexAreRejected)
{
    seed();
    auto page = events({{"limit", "1"}});
    block(13);
    sql(c.db, "DELETE FROM event_logs WHERE height<13; DELETE FROM event_blocks WHERE height<13");
    reject("/events", {{"cursor", page.at("next_cursor")}}, 409);
    c.chainId++;
    try
    {
        events();
        FAIL() << "Expected index identity check";
    }
    catch (const Error& e)
    {
        EXPECT_EQ(e.code, "index_identity");
    }
}

TEST_F(EventPages, ResponseBudgetDoesNotSkipLargeEvents)
{
    seed();
    const auto data = "0x" + std::string(1024 * 1024, 'f');
    sql(c.db, "UPDATE event_logs SET data=? WHERE height=12", {data});
    auto head = events({{"include_data", "true"}});
    ASSERT_EQ(head.at("items").size(), 1U);
    EXPECT_EQ(head.at("items")[0].at("log_index"), 1);
    auto next = events({{"include_data", "true"}, {"cursor", head.at("next_cursor")}});
    ASSERT_EQ(next.at("items").size(), 2U);
    EXPECT_EQ(next.at("items")[0].at("log_index"), 0);
}
} // namespace
} // namespace dcn::contracts
