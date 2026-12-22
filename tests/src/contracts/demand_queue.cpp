#include "demand_queue.hpp"

#include "demand.hpp"
#include "demand_handoff.hpp"
#include "http_headers.hpp"

#include <array>
#include <barrier>
#include <gtest/gtest.h>
#include <thread>

namespace dcn::contracts
{
namespace
{
class DemandHandoffTest : public testing::Test
{
protected:
    const std::filesystem::path home = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                                      ("dcn-demand-" + base64url(crypto::randomBytes(18)));
    const std::filesystem::path path = home / "demand-handoff.json";
    const std::string secret = base64url(crypto::randomBytes(24));
    J grants = J::array({{{"key", secret}, {"client", "one"}, {"scopes", J::array({"follow"})}}});
    static constexpr auto ttl = std::chrono::minutes(5);
    bool created = false;

    void SetUp() override
    {
        if constexpr (std::filesystem::path::preferred_separator != '/') GTEST_SKIP();
        created = std::filesystem::create_directory(home);
        ASSERT_TRUE(created);
        std::filesystem::permissions(home, std::filesystem::perms::owner_all);
    }
    void TearDown() override
    {
        if (created) std::filesystem::remove_all(home);
    }
};

TEST_F(DemandHandoffTest, CompletedJobsKeepCredentialFailureAndOriginalExpiration)
{
    using namespace std::chrono_literals;
    DemandHandoff h(path, "example", 1, "db", grants);
    DemandQueue original, restored;
    const auto t = std::chrono::steady_clock::now();
    const auto wall = std::chrono::system_clock::now();
    auto job = original.admit(0, "one", "private-query", true).job;
    EXPECT_THROW(h.save(original), Error);
    EXPECT_FALSE(std::filesystem::exists(path));
    original.finish(job, "answer", {}, true, t);
    auto failed = original.admit(0, "one", "another-query", true).job;
    original.finish(failed, {}, std::make_exception_ptr(Error(503, "not ready", "busy")), true, t);
    auto sync = original.admit(0, "one", "sync-query", false).job;
    original.finish(sync, "sync-only", {}, true, t);
    h.save(original, t + 5s, wall + 5s);
    std::ifstream input(path);
    std::string data;
    std::getline(input, data);
    EXPECT_EQ(data.find(secret), std::string::npos);
    EXPECT_EQ(data.find("private-query"), std::string::npos);
    EXPECT_EQ(data.find("sync-only"), std::string::npos);
    h.consume(restored, t + 35s, wall + 35s);
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_EQ(restored.snapshot().at("retained"), 2);
    EXPECT_EQ(restored.snapshot().at("retained_bytes"), 6);
    EXPECT_THROW(restored.find(1, job->id), Error);
    EXPECT_EQ(restored.find(0, job->id, t + ttl - 1ms)->result.get(), "answer");
    EXPECT_THROW(static_cast<void>(restored.find(0, failed->id)->result.get()), Error);
    EXPECT_THROW(restored.find(0, sync->id), Error);
    EXPECT_THROW(restored.find(0, job->id, t + ttl), Error);
}

TEST_F(DemandHandoffTest, DifferentGenerationChangedCredentialTamperingAndStaleResultsCannotReplay)
{
    DemandHandoff h(path, "example", 1, "db", grants);
    DemandQueue original, restored;
    auto job = original.admit(0, "one", "query", true).job;
    original.finish(job, "answer");
    h.save(original);
    DemandHandoff(path, "example", 1, "other-db", grants).consume(restored);
    EXPECT_THROW(restored.find(0, job->id), Error);
    h.save(original);
    auto rotated = grants;
    rotated[0]["key"] = base64url(crypto::randomBytes(24));
    DemandHandoff(path, "example", 1, "db", rotated).consume(restored);
    EXPECT_THROW(restored.find(0, job->id), Error);
    h.save(original);
    J changed = J::parse(std::ifstream(path));
    changed["jobs"][0]["data"] = "changed";
    std::ofstream(path) << changed.dump();
    h.consume(restored);
    EXPECT_THROW(restored.find(0, job->id), Error);
    h.save(original);
    h.consume(restored, std::chrono::steady_clock::now(), std::chrono::system_clock::now() + ttl);
    EXPECT_THROW(restored.find(0, job->id), Error);
}

TEST_F(DemandHandoffTest, RefusesNonPrivateFilesAndLinks)
{
    DemandHandoff h(path, "example", 1, "db", grants);
    DemandQueue original, restored;
    original.finish(original.admit(0, "one", "query", true).job, "result");
    h.save(original);
    std::filesystem::permissions(path, std::filesystem::perms::group_read, std::filesystem::perm_options::add);
    EXPECT_THROW(h.consume(restored), std::runtime_error);
    auto target = home / "protected";
    std::filesystem::rename(path, target);
    std::filesystem::create_symlink(target, path);
    EXPECT_THROW(h.consume(restored), std::runtime_error);
    EXPECT_THROW(h.save(original), Error);
    EXPECT_EQ(restored.snapshot().at("retained"), 0);
}

TEST(DemandQueue, CanonicalizationIncludesAllResultAndRefreshOptions)
{
    Context c;
    c.chainId = 1;
    const J query = {{"chain_id", 1}, {"height", 2}, {"address", "0x" + std::string(40, 'a')}};
    auto other = query;
    other["address"] = "0x" + std::string(40, 'A');
    other["direction"] = "in";
    other["limit"] = 100;
    other["refresh"] = false;
    EXPECT_EQ(demandKey(c, query), demandKey(c, other));
    for (auto item : {J {{"height", 3}},
                      J {{"direction", "out"}},
                      J {{"method", "trace_filter"}},
                      J {{"refresh", true}},
                      J {{"limit", 20}},
                      J {{"tx_hash", "0x" + std::string(64, 'f')}}})
    {
        other = query;
        other.update(item);
        EXPECT_NE(demandKey(c, query), demandKey(c, other));
    }
    EXPECT_THROW(demandKey(c, {{"chain_id", 1}, {"height", 2}, {"limit", 501}}), Error);
}

TEST(DemandQueue, SixIdenticalRequestsLaunchOneJobAndShareItsResult)
{
    DemandQueue queue;
    std::barrier gate(6);
    std::atomic_int launched = 0;
    std::array<std::shared_ptr<DemandQueue::Job>, 6> jobs;
    std::vector<std::jthread> threads;
    for (size_t i = 0; i < jobs.size(); ++i)
        threads.emplace_back(
            [&, i]
            {
                gate.arrive_and_wait();
                auto claim = queue.admit(0, "client", "key", i == 2);
                jobs[i] = claim.job;
                if (claim.launch) ++launched;
            });
    threads.clear();
    auto job = jobs.front();
    EXPECT_EQ(launched, 1);
    EXPECT_EQ(queue.snapshot().at("coalesced"), 5);
    EXPECT_FALSE(job->ready());
    EXPECT_EQ(job->pending().at("state"), "queued");
    EXPECT_EQ(job->pending().at("retry_after_seconds"), 1);
    job->running = true;
    EXPECT_EQ(queue.find(0, job->id)->pending().at("state"), "running");
    EXPECT_EQ(queue.snapshot().at("running"), 1);
    EXPECT_THROW(queue.find(1, job->id), Error);
    queue.finish(job, "answer");
    for (const auto& subscriber : jobs)
    {
        EXPECT_EQ(subscriber, job);
        EXPECT_TRUE(subscriber->ready());
        EXPECT_EQ(subscriber->result.get(), "answer");
    }
    EXPECT_EQ(queue.find(0, job->id), job);
    EXPECT_THROW(queue.find(1, job->id), Error);
    EXPECT_TRUE(queue.admit(0, "client", "key", false).launch);
}

TEST(DemandQueue, SeparateCredentialsShareClientLimitButNeverShareAnIdentifier)
{
    DemandQueue queue;
    auto first = queue.admit(0, "client", "same", true);
    auto second = queue.admit(1, "client", "same", true);
    EXPECT_NE(first.job->id, second.job->id);
    EXPECT_TRUE(second.launch);
    for (auto i = 0; i < 6; ++i)
        queue.admit(0, "client", std::to_string(i), false);
    EXPECT_FALSE(queue.admit(1, "client", "same", false).launch);
    try
    {
        queue.admit(1, "client", "excess", true);
        FAIL() << "expected queue limit";
    }
    catch (const Error& e)
    {
        EXPECT_EQ(e.status, 429);
        EXPECT_EQ(e.code, "demand_queue_full");
    }
    for (size_t c = 2; c < 5; ++c)
        for (auto i = 0; i < 8; ++i)
            EXPECT_TRUE(queue.admit(c, std::to_string(c), std::to_string(i), false).launch);
    EXPECT_THROW(queue.admit(5, "extra", "one", false), Error);
    EXPECT_EQ(queue.snapshot().at("outstanding"), 32);
    queue.finish(first.job, {});
    EXPECT_TRUE(queue.admit(5, "extra", "one", false).launch);
    EXPECT_EQ(queue.snapshot().at("rejected"), 2);
}

TEST(DemandQueue, ErrorsReachEveryWaiterWithoutPublishingRejectedReservations)
{
    DemandQueue queue;
    for (bool accepted : {false, true})
    {
        auto admission = queue.admit(1, "account", "query", true);
        auto job = admission.job;
        ASSERT_TRUE(admission.launch);
        auto waiter = queue.admit(1, "account", "query", false).job;
        queue.finish(job, {}, std::make_exception_ptr(Error(429, "Limit", "rpc_budget_exceeded")), accepted);
        EXPECT_EQ(queue.snapshot().at("outstanding"), 0);
        EXPECT_THROW(static_cast<void>(waiter->result.get()), Error);
        if (accepted)
        {
            EXPECT_THROW(static_cast<void>(queue.find(1, job->id)->result.get()), Error);
        }
        else
        {
            EXPECT_THROW(queue.find(1, job->id), Error);
        }
    }
}

TEST(DemandQueue, EvictsByAgeCountAndBytesAndKeepsSyncResultsPrivate)
{
    using Clock = std::chrono::steady_clock;
    DemandQueue queue;
    auto job = queue.admit(0, "client", "query", false).job;
    queue.finish(job, "sync");
    EXPECT_THROW(queue.find(0, job->id), Error);
    auto now = Clock::now();
    job = queue.admit(0, "client", "query", true).job;
    queue.finish(job, "async", {}, true, now);
    EXPECT_EQ(queue.find(0, job->id, now + std::chrono::seconds(299)), job);
    EXPECT_THROW(queue.find(0, job->id, now + std::chrono::minutes(5)), Error);
    for (int i = 0; i < 129; ++i)
        queue.finish(queue.admit(0, "client", "query", true).job, "x");
    EXPECT_EQ(queue.snapshot().at("retained"), 128);
    auto large = queue.admit(0, "client", "query", true).job;
    queue.finish(large, std::string(16 * 1024 * 1024, 'x'));
    EXPECT_EQ(queue.snapshot().at("retained"), 1);
    EXPECT_EQ(queue.snapshot().at("retained_bytes"), 16 * 1024 * 1024);
}

TEST(DemandQueue, SlowAutomaticWaiterCanPublishAnExistingSynchronousJobOnlyWhilePending)
{
    using namespace std::chrono_literals;
    DemandQueue queue;
    const auto sync = queue.admit(0, "client", "slow", false);
    auto automatic = queue.admit(0, "client", "slow", false);
    ASSERT_FALSE(automatic.launch);
    ASSERT_EQ(automatic.job, sync.job);
    EXPECT_FALSE(queue.detachIfSlow(automatic.job, 19999ms));
    EXPECT_THROW(queue.find(0, sync.job->id), Error);
    EXPECT_TRUE(queue.detachIfSlow(automatic.job, 20s));
    EXPECT_EQ(queue.find(0, sync.job->id), sync.job);
    EXPECT_THROW(queue.find(1, sync.job->id), Error);
    queue.finish(sync.job, "result");
    EXPECT_EQ(sync.job->result.get(), "result");
    EXPECT_EQ(queue.find(0, automatic.job->id)->result.get(), "result");
    EXPECT_EQ(queue.snapshot().at("retained"), 1);
    EXPECT_EQ(queue.snapshot().at("retained_bytes"), 6);

    // Completion can race the timer. A discarded result must never yield a stale polling ID.
    auto done = queue.admit(0, "client", "finished", false).job;
    queue.finish(done, "done");
    EXPECT_FALSE(queue.detachIfSlow(done, 21s));
    EXPECT_THROW(queue.find(0, done->id), Error);
    EXPECT_EQ(done->result.get(), "done");
}

TEST(DemandQueue, RetryAfterHeaderRoundTrips)
{
    EXPECT_EQ(parse::parseHeaderFromString("retry-after"), http::Header::RetryAfter);
    EXPECT_EQ(std::format("{}", http::Header::RetryAfter), "Retry-After");
}
} // namespace
} // namespace dcn::contracts
