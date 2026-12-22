#include "event_admission.hpp"

#include <gtest/gtest.h>
#include <array>
#include <stdexcept>
#include <thread>
#include <vector>

namespace dcn::contracts
{
namespace
{
TEST(CachedReadAdmission, CacheSaturationKeepsOrdinaryAndMonitorTicketsIndependent)
{
    CachedReadAdmission cache(128, 2000);
    EventAdmission general;
    std::vector<EventAdmission::Ticket> pending;
    for (int i = 0; i < 128; ++i)
        ASSERT_TRUE(pending.emplace_back(cache.acquire()));
    try
    {
        auto slot = cache.acquire();
        FAIL() << "Read admitted beyond capacity";
    }
    catch (const Error& e)
    {
        EXPECT_EQ(e.status, 429);
        EXPECT_EQ(e.code, "cache_queue_full");
        EXPECT_EQ(e.retryAfterSeconds, 1);
    }
    ASSERT_TRUE(general.tryAcquire(false));
    ASSERT_TRUE(general.tryAcquire(false, true));
    ASSERT_TRUE(general.tryAcquire(true));
    pending.pop_back();
    ASSERT_TRUE(cache.acquire());
    pending.clear();
    auto stats = cache.snapshot();
    EXPECT_EQ(stats.at("limit"), 128);
    EXPECT_EQ(stats.at("peak"), 128);
    EXPECT_EQ(stats.at("rejected"), 1);
    EXPECT_EQ(stats.at("expired"), 0);
    EXPECT_EQ(stats.at("outstanding"), 0);
}

TEST(CachedReadAdmission, DeadlineReleasesCapacityWithoutRunningWork)
{
    using namespace std::chrono_literals;
    CachedReadAdmission cache(1, 120);
    bool ran = false;
    try
    {
        auto ticket = cache.acquire();
        cache.checkWait(120ms);
        ran = true;
    }
    catch (const Error& e)
    {
        EXPECT_EQ(e.status, 429);
        EXPECT_EQ(e.code, "cache_queue_expired");
        EXPECT_EQ(e.retryAfterSeconds, 1);
    }
    ASSERT_FALSE(ran);
    auto next = cache.acquire();
    EXPECT_NO_THROW(cache.checkWait(119ms));
    auto stats = cache.snapshot();
    EXPECT_EQ(stats.at("limit"), 1);
    EXPECT_EQ(stats.at("max_wait_ms"), 120);
    EXPECT_EQ(stats.at("outstanding"), 1);
    EXPECT_EQ(stats.at("expired"), 1);
    EXPECT_EQ(stats.at("rejected"), 0);
}

TEST(CachedReadAdmission, ConcurrentBurstRespectsConfiguredLimitUntilIoReleasesTickets)
{
    std::array<std::array<EventAdmission::Ticket, 32>, 8> groups;
    {
        CachedReadAdmission cache(100, 500);
        std::atomic_int wrongError {0};
        std::vector<std::jthread> submitters;
        for (auto& group : groups)
            submitters.emplace_back([&cache, &group, &wrongError]
            {
                for (auto& ticket : group)
                {
                    try
                    {
                        ticket = cache.acquire();
                    }
                    catch (const Error& e)
                    {
                        if (e.code != "cache_queue_full") ++wrongError;
                    }
                }
            });
        submitters.clear();
        EXPECT_EQ(wrongError.load(), 0);
        EXPECT_EQ(cache.outstanding(), 100);
        EXPECT_EQ(cache.snapshot().at("peak"), 100);
        EXPECT_EQ(cache.snapshot().at("rejected"), 156);
    }
    int tickets = 0;
    for (auto& group : groups)
        for (auto& ticket : group)
            if (ticket) ++tickets;
    EXPECT_EQ(tickets, 100);
}

TEST(EventAdmission, OnlyFeedGetRoutesUseTheBacklog)
{
    EXPECT_TRUE(EventAdmission::isFeed(false, "/events"));
    EXPECT_TRUE(EventAdmission::isFeed(false, "/event-changes"));
    EXPECT_FALSE(EventAdmission::isFeed(true, "/events"));
    EXPECT_FALSE(EventAdmission::isFeed(true, "/event-changes"));
    EXPECT_FALSE(EventAdmission::isFeed(false, "/event-index"));
    EXPECT_FALSE(EventAdmission::isFeed(true, "/event-index"));
    EXPECT_FALSE(EventAdmission::isFeed(false, "/events/extra"));
    EXPECT_FALSE(EventAdmission::isFeed(false, "/metrics"));
}

TEST(EventAdmission, FeedBurstCannotExhaustOtherRoutesOrMonitoring)
{
    EventAdmission admission;
    std::vector<EventAdmission::Ticket> feeds, regular, admin;
    for (int i = 0; i < 128; ++i)
        ASSERT_TRUE(feeds.emplace_back(admission.tryAcquire(true)));
    EXPECT_FALSE(admission.tryAcquire(true));
    auto load = admission.snapshot();
    EXPECT_EQ(load.active, 16);
    EXPECT_EQ(load.eventBacklog, 112);
    EXPECT_EQ(load.eventOutstanding, 128);
    EXPECT_EQ(load.outstanding, 128);

    for (int i = 0; i < 16; ++i)
        ASSERT_TRUE(regular.emplace_back(admission.tryAcquire(false)));
    EXPECT_FALSE(admission.tryAcquire(false));
    for (int i = 0; i < 4; ++i)
        ASSERT_TRUE(admin.emplace_back(admission.tryAcquire(false, true)));
    EXPECT_FALSE(admission.tryAcquire(false, true));
    load = admission.snapshot();
    EXPECT_EQ(load.active, 20);
    EXPECT_EQ(load.eventBacklog, 128);
    EXPECT_EQ(load.outstanding, 148);

    feeds.pop_back();
    ASSERT_TRUE(admission.tryAcquire(true));
    EXPECT_FALSE(admission.tryAcquire(false));
    admin.clear();
    EXPECT_FALSE(admission.tryAcquire(false));
    regular.pop_back();
    ASSERT_TRUE(admission.tryAcquire(false));
    feeds.clear();
    regular.clear();
    EXPECT_EQ(admission.snapshot().outstanding, 0);
}

TEST(EventAdmission, TicketsSurviveServiceShutdownAndReturnOneSlotOnMoveOrUnwind)
{
    EventAdmission::Ticket pending;
    {
        EventAdmission admission;
        auto first = admission.tryAcquire(true);
        pending = std::move(first);
        EXPECT_FALSE(first);
        EXPECT_EQ(admission.snapshot().outstanding, 1);
        pending = admission.tryAcquire(false);
        EXPECT_EQ(admission.snapshot().eventOutstanding, 0);
        EXPECT_EQ(admission.snapshot().outstanding, 1);
        EXPECT_THROW(
            {
                auto temporary = admission.tryAcquire(true);
                EXPECT_TRUE(temporary);
                throw std::runtime_error("cancelled");
            },
            std::runtime_error);
        EXPECT_EQ(admission.snapshot().outstanding, 1);
    }
    EXPECT_TRUE(pending);
    pending = {};
    EXPECT_FALSE(pending);
}

TEST(EventAdmission, ConcurrentSubmissionsShareOneBound)
{
    EventAdmission admission;
    {
        std::array<std::array<EventAdmission::Ticket, 32>, 8> groups;
        std::vector<std::jthread> submitters;
        for (auto& group : groups)
            submitters.emplace_back([&admission, &group]
            {
                for (auto& ticket : group)
                    ticket = admission.tryAcquire(true);
            });
        submitters.clear();
        int accepted = 0;
        for (auto& group : groups)
            for (auto& ticket : group)
                if (ticket) ++accepted;
        EXPECT_EQ(accepted, 128);
        EXPECT_EQ(admission.snapshot().eventOutstanding, accepted);
    }
    EXPECT_EQ(admission.snapshot().outstanding, 0);
}
} // namespace
} // namespace dcn::contracts
