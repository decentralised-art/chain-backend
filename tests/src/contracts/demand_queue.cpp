#include "demand_queue.hpp"

#include "demand.hpp"
#include "demand_handoff.hpp"
#include "demand_journal.hpp"
#include "http_headers.hpp"
#include "team_ledger.hpp"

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
        if constexpr (std::filesystem::path::preferred_separator == '/')
        {
            created = std::filesystem::create_directory(home);
            ASSERT_TRUE(created);
            std::filesystem::permissions(home, std::filesystem::perms::owner_all);
        }
        else
        {
            GTEST_SKIP() << "Handoff requires POSIX file permissions";
        }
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

class DemandJournalTest : public DemandHandoffTest
{
protected:
    const std::string dbfile = (home / "jobs.sqlite").string();
    Context context;
    J payload = {
        {"chain_id", 31337}, {"height", 123}, {"idempotency_key", "A"}, {"max_rpc_calls", 2}, {"max_rpc_cu", 12}};
};

TEST_F(DemandJournalTest, RequireBoundLedgerAndCanonicalizeScopes)
{
    EXPECT_THROW(DemandJournal(dbfile, "one", 31337, "lineage", grants, true), Error);
    grants[0]["scopes"] = J::array({"read", "follow"});
    DemandEnvelope e(context, payload);
    {
        DemandJournal l(dbfile, "one", 31337, "lineage", grants);
        l.create(0, e, "r1", "same");
    }
    grants[0]["scopes"] = J::array({"follow", "read"});
    {
        DemandJournal l(dbfile, "one", 31337, "lineage", grants, true);
        EXPECT_EQ(l.replay(0, e, "r2").at("job_id"), "same");
    }
    grants[0]["scopes"] = J::array({"follow"});
    DemandJournal l(dbfile, "one", 31337, "lineage", grants, true);
    EXPECT_TRUE(l.recover(true).empty());
    EXPECT_TRUE(l.poll(0, "same").is_null());
}

TEST(DemandQueue, CancelledRunningRequestDoesNotCaptureNewSubmission)
{
    DemandQueue q;
    auto first = q.admit(0, "c", "same", true);
    q.markCancelled(0, first.job->id);
    auto second = q.admit(0, "c", "same", true);
    EXPECT_TRUE(second.launch);
    EXPECT_NE(first.job->id, second.job->id);
}

TEST_F(DemandJournalTest, LostResultKeepsKeyUntilExpiryAndThenDropsReceipts)
{
    DemandEnvelope e(context, payload);
    DemandJournal ledger(dbfile, "one", 31337, "lineage", grants);
    ledger.create(0, e, "request", "job");
    ASSERT_TRUE(ledger.start("job"));
    ledger.finish("job", "{}", nullptr);
    auto inspect = openDB(dbfile);
    sql(inspect.get(), "UPDATE jobs SET bytes=0,result=NULL");
    EXPECT_FALSE(ledger.history(0, {{"job_id", "job"}}).at("result_retained").get<bool>());
    EXPECT_EQ(ledger.replay(0, e, "replay").at("state"), "succeeded");
    sql(inspect.get(), "UPDATE jobs SET finished_at=unixepoch()-86400");
    EXPECT_TRUE(ledger.poll(0, "job").is_null());
    EXPECT_TRUE(ledger.replay(0, e, "again").is_null());
    EXPECT_EQ(row(inspect.get(), "SELECT count(*) n FROM receipts").at("n"), 0);
    ledger.create(0, e, "again", "fresh");
    EXPECT_EQ(ledger.history(0, {{"request_id", "again"}}).at("job_id"), "fresh");
}

TEST_F(DemandJournalTest, RestoreHoldDoesNotResumePendingWork)
{
    DemandEnvelope e(context, payload);
    DemandJournal ledger(dbfile, "one", 31337, "lineage", grants);
    ledger.create(0, e, "request", "job");
    EXPECT_TRUE(ledger.recover(false).empty());
    EXPECT_TRUE(ledger.recover(true).empty());
    EXPECT_EQ(ledger.replay(0, e, "repeat").at("code"), "job_interrupted");
}

TEST_F(DemandJournalTest, RequestIdentityAndBudgetAreBoundToKey)
{
    DemandJournal ledger(dbfile, "one", 31337, "lineage", grants);
    DemandEnvelope e(context, payload);
    EXPECT_FALSE(e.query.contains("idempotency_key"));
    EXPECT_TRUE(ledger.replay(0, e, "new").is_null());
    ledger.create(0, e, "r0", "job1");
    EXPECT_EQ(ledger.replay(0, e, "r1").at("job_id"), "job1");
    auto changed = payload;
    changed["max_rpc_cu"] = 13;
    EXPECT_THROW(ledger.replay(0, DemandEnvelope(context, changed), "r2"), Error);
    changed = payload;
    changed["height"] = 124;
    EXPECT_THROW(ledger.replay(0, DemandEnvelope(context, changed), "r3"), Error);
    EXPECT_TRUE(ledger.start("job1"));
    ledger.debit("job1", false, 10);
    EXPECT_THROW(ledger.debit("job1", false, 3), Error);
    ledger.debit("job1", true, 2);
    EXPECT_THROW(ledger.debit("job1", true, 0), Error);
    ledger.finish("job1", "{}", nullptr);
    auto info = ledger.history(0, {{"request_id", "r1"}});
    EXPECT_EQ(info.at("requests").size(), 2);
    EXPECT_EQ(info.at("rpc_cu"), 12);
    EXPECT_EQ(info.at("rpc_calls"), 2);
    EXPECT_EQ(info.at("reference_calls"), 1);
    EXPECT_EQ(ledger.cancel(0, "job1", "r4").at("state"), "succeeded");
    EXPECT_EQ(ledger.replay(0, e, "r5").at("result"), "{}");
}
TEST_F(DemandJournalTest, ResumeOnlyUndispatchedAndNeverRerunUncertainAttempts)
{
    DemandEnvelope e(context, payload);
    {
        DemandJournal l(dbfile, "one", 31337, "lineage", grants);
        l.create(0, e, "r1", "attempted");
        ASSERT_TRUE(l.start("attempted"));
        l.debit("attempted", false, 1);
        e.key = "B";
        l.create(0, e, "r2", "pending");
        e.key = "C";
        l.create(0, e, "r3", "running");
        l.start("running");
        e.key = "D";
        l.create(0, e, "r4", "cancel");
        EXPECT_EQ(l.cancel(0, "cancel", "r5").at("state"), "cancelled");
        EXPECT_FALSE(l.start("cancel"));
    }
    EXPECT_THROW(DemandJournal(dbfile, "one", 31337, "other", grants), Error);
    DemandJournal l(dbfile, "one", 31337, "lineage", grants);
    const auto pending = l.recover(true);
    ASSERT_EQ(pending.size(), 2);
    EXPECT_EQ(pending.at(0).at("job_id"), "pending");
    EXPECT_EQ(pending.at(1).at("job_id"), "running");
    EXPECT_EQ(l.poll(0, "attempted").at("state"), "interrupted");
    EXPECT_EQ(l.replay(0, e, "r6").at("state"), "cancelled");
    EXPECT_EQ(l.history(0, {{"limit", "2"}}).at("next_before"), 3);
    EXPECT_EQ(l.history(0, {{"before", "3"}}).at("items").size(), 2);
    EXPECT_THROW(l.history(0, {{"limit", "0"}}), Error);
}
TEST_F(DemandJournalTest, CancelledAttemptCannotCommitOrSpendMore)
{
    DemandJournal l(dbfile, "one", 31337, "lineage", grants);
    DemandEnvelope e(context, payload);
    l.create(0, e, "r1", "job");
    l.start("job");
    l.debit("job", false, 5);
    EXPECT_EQ(l.cancel(0, "job", "r2").at("rpc_calls"), 1);
    EXPECT_THROW(l.debit("job", false, 1), Error);
    EXPECT_THROW(l.checkpoint("job"), Error);
    EXPECT_THROW(l.finish("job", "{}", nullptr), Error);
    EXPECT_EQ(l.poll(0, "job").at("state"), "cancelled");
    EXPECT_EQ(l.poll(0, "job").at("rpc_cu"), 5);
}
TEST_F(DemandJournalTest, RotatedCredentialCannotReadOrResume)
{
    DemandEnvelope e(context, payload);
    {
        DemandJournal l(dbfile, "one", 31337, "lineage", grants);
        l.create(0, e, "r1", "job");
    }
    grants[0]["key"] = base64url(crypto::randomBytes(24));
    DemandJournal l(dbfile, "one", 31337, "lineage", grants);
    EXPECT_TRUE(l.recover(true).empty());
    EXPECT_TRUE(l.poll(0, "job").is_null());
    EXPECT_THROW(l.history(0, {{"request_id", "r1"}}), Error);
    EXPECT_THROW(l.cancel(0, "job", "r2"), Error);
}
TEST_F(DemandJournalTest, RejectMalformedLimitsAndKey)
{
    for (const J& value : J::array({-1, 1.5, "0", nullptr, true, UINT64_MAX}))
    {
        payload["max_rpc_cu"] = value;
        EXPECT_THROW((void)DemandEnvelope(context, payload), Error);
    }
    payload["max_rpc_cu"] = 0;
    for (const J& key : J::array({"", std::string(129, 'x'), "white space", 123}))
    {
        payload["idempotency_key"] = key;
        EXPECT_THROW((void)DemandEnvelope(context, payload), Error);
    }
}

class TeamLedgerTest : public DemandJournalTest
{
protected:
    const std::string file = (home / "team.sqlite").string();
    const std::string project = std::string(32, 'a'), key = std::string(32, 'b');
    const std::string token = "dcn2_" + std::string(64, 'c');
    Database db {nullptr, sqlite3_close_v2};
    J scopes;

    void SetUp() override
    {
        DemandJournalTest::SetUp();
        if (!created) return;
        db = openDB(file);
        sql(db.get(), R"SQL(
            PRAGMA journal_mode=WAL;
            PRAGMA application_id=1145261618;
            PRAGMA user_version=1;
            CREATE TABLE plans(id,price_micro_usd,daily_cu,monthly_cu);
            INSERT INTO plans VALUES('team',2,100,200);
            CREATE TABLE accounts(user_id,active,daily_cu,monthly_cu);
            INSERT INTO accounts VALUES('owner',1,100,200),('issuer',1,100,200);
            CREATE TABLE projects(id,owner_id,plan_id,daily_cu,monthly_cu);
            CREATE TABLE members(project_id,user_id,role);
            CREATE TABLE api_keys(id,project_id,created_by,secret_hash,can_follow,version,daily_cu,monthly_cu,revoked_at);
            CREATE TABLE usage_events(event_id TEXT PRIMARY KEY,owner_id,project_id,key_id,key_version,plan_id,
                                      job_id,method,day,cu,micro_usd,created_at,is_reference);
            CREATE TABLE usage_daily(owner_id,project_id,key_id,day,cu);
            CREATE TRIGGER add_daily AFTER INSERT ON usage_events BEGIN
              INSERT INTO usage_daily VALUES(NEW.owner_id,NEW.project_id,NEW.key_id,NEW.day,NEW.cu);
            END;
            CREATE TRIGGER validate_event BEFORE INSERT ON usage_events BEGIN SELECT 1; END;
            CREATE TRIGGER no_reprice BEFORE UPDATE ON usage_events BEGIN SELECT RAISE(ABORT,'immutable'); END;
            CREATE TRIGGER no_erase BEFORE DELETE ON usage_events BEGIN SELECT RAISE(ABORT,'immutable'); END;
        )SQL");
        sql(db.get(), "INSERT INTO projects VALUES(?,'owner','team',50,100)", {project});
        sql(db.get(), "INSERT INTO members VALUES(?,'issuer','editor')", {project});
        sql(db.get(), "INSERT INTO api_keys VALUES(?,?,'issuer',?,1,1,10,20,NULL)",
            {key, project, TeamLedger::digest(token)});
    }
    void TearDown() override
    {
        db.reset();
        DemandJournalTest::TearDown();
    }
};

TEST_F(TeamLedgerTest, RequireActiveMemberAndMatchingProject)
{
    TeamLedger teams(file);
    EXPECT_EQ(TeamLedger::digest("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    auto owner = teams.authorize(token, project, scopes);
    EXPECT_EQ(scopes, J::array({"read", "follow"}));
    EXPECT_EQ(owner.key, key);
    EXPECT_THROW(teams.authorize(token + "0", project, scopes), Error);
    EXPECT_THROW(teams.authorize("dcn2_" + std::string(64, 'd'), project, scopes), Error);
    EXPECT_THROW(teams.authorize(token, "", scopes), Error);
    EXPECT_THROW(teams.authorize(token, std::string(32, 'd'), scopes), Error);
    sql(db.get(), "UPDATE api_keys SET can_follow=0");
    teams.authorize(token, project, scopes);
    EXPECT_EQ(scopes, J::array({"read"}));
    EXPECT_THROW(teams.checkpoint(owner), Error);
    sql(db.get(), "UPDATE members SET role='viewer'");
    EXPECT_THROW(teams.authorize(token, project, scopes), Error);
    sql(db.get(), "UPDATE members SET role='editor'; UPDATE accounts SET active=0 WHERE user_id='owner'");
    EXPECT_THROW(teams.authorize(token, project, scopes), Error);
    sql(db.get(), "UPDATE accounts SET active=(user_id='owner')");
    EXPECT_THROW(teams.authorize(token, project, scopes), Error);
    sql(db.get(), "UPDATE accounts SET active=1; UPDATE api_keys SET revoked_at=unixepoch()");
    EXPECT_THROW(teams.authorize(token, project, scopes), Error);
}

TEST_F(TeamLedgerTest, GuardAttemptsAgainstDuplicateEventsAndStaleVersions)
{
    TeamLedger teams(file);
    const auto owner = teams.authorize(token, project, scopes);
    DemandJournal ledger(dbfile, "one", 31337, "lineage", grants, false, &teams);
    ledger.create(owner, DemandEnvelope(context, payload), "request", "job");
    ASSERT_TRUE(ledger.start("job"));
    auto spend = [&](int64_t cu)
    {
        ledger.debit("job", false, cu, [&](int64_t number) { teams.charge(owner, "job", number, "trace_block", cu); });
    };
    spend(6);
    EXPECT_THROW(teams.charge(owner, "job", 1, "trace_block", 1), Error);
    EXPECT_THROW(spend(7), Error);
    EXPECT_THROW(spend(5), Error);
    EXPECT_EQ(ledger.poll(owner, "job").at("rpc_calls"), 1);
    EXPECT_EQ(row(db.get(), "SELECT sum(micro_usd) cost FROM usage_events").at("cost"), 12);
    sql(db.get(), "UPDATE api_keys SET version=2");
    EXPECT_THROW(teams.checkpoint(owner), Error);
    EXPECT_THROW(spend(4), Error);
    const auto fresh = teams.authorize(token, project, scopes);
    EXPECT_EQ(ledger.poll(fresh, "job").at("rpc_cu"), 6);
    EXPECT_THROW(teams.charge(fresh, "another", 1, "trace_block", 5), Error);
    teams.charge(fresh, "another", 1, "trace_block", 4);
    EXPECT_EQ(row(db.get(), "SELECT sum(cu) used FROM usage_daily").at("used"), 10);
}

TEST_F(TeamLedgerTest, AggregateDailyAndMonthlyLimitsUnderSimultaneousWriters)
{
    TeamLedger first(file), second(file);
    const auto owner = first.authorize(token, project, scopes);
    std::barrier gate(2);
    std::atomic_int accepted = 0;
    auto run = [&](TeamLedger& teams, const std::string& id)
    {
        gate.arrive_and_wait();
        try
        {
            teams.charge(owner, id, 1, "trace_block", 7);
            ++accepted;
        }
        catch (const Error& e)
        {
            EXPECT_EQ(e.code, "team_budget_exceeded");
        }
    };
    std::jthread a([&] { run(first, "one"); });
    std::jthread b([&] { run(second, "two"); });
    a.join();
    b.join();
    ASSERT_EQ(accepted, 1);
    sql(db.get(), "UPDATE api_keys SET daily_cu=50,monthly_cu=100; UPDATE projects SET daily_cu=8");
    EXPECT_THROW(first.charge(owner, "project", 1, "trace_block", 2), Error);
    sql(db.get(), "UPDATE projects SET daily_cu=50; UPDATE plans SET daily_cu=8");
    EXPECT_THROW(first.charge(owner, "plan", 1, "trace_block", 2), Error);
    sql(db.get(), "UPDATE plans SET daily_cu=100; UPDATE accounts SET monthly_cu=100;"
                  "INSERT INTO usage_daily VALUES('owner','other','other',date('now','start of month'),93)");
    EXPECT_THROW(first.charge(owner, "account", 1, "trace_block", 1), Error);
    sql(db.get(), "UPDATE accounts SET monthly_cu=200; UPDATE usage_daily SET day=date('now','start of month','-1 day') "
                  "WHERE key_id='other'");
    first.charge(owner, "account", 1, "trace_block", 1);
}

TEST_F(TeamLedgerTest, RecoveryKeepsVersionAndLogicalOwnerWithoutHandoff)
{
    TeamLedger teams(file);
    const auto owner = teams.authorize(token, project, scopes);
    DemandEnvelope e(context, payload);
    {
        DemandJournal ledger(dbfile, "one", 31337, "lineage", grants, false, &teams);
        ledger.create(owner, e, "request", "job");
    }
    DemandJournal ledger(dbfile, "one", 31337, "lineage", grants, true, &teams);
    sql(db.get(), "UPDATE api_keys SET version=2");
    const auto fresh = teams.authorize(token, project, scopes);
    const auto restored = ledger.recover(true);
    ASSERT_EQ(restored.size(), 1);
    EXPECT_EQ(restored.at(0).at("team").at("version"), 1);
    EXPECT_THROW(teams.checkpoint(owner), Error);
    EXPECT_EQ(ledger.replay(fresh, e, "next").at("job_id"), "job");
    EXPECT_EQ(ledger.history(fresh, {{"request_id", "request"}}).at("job_id"), "job");
    EXPECT_EQ(ledger.history(fresh, {{"request_id", "next"}}).at("requests").size(), 2);
    EXPECT_TRUE(ledger.poll(0, "job").is_null());
    EXPECT_TRUE(ledger.poll(DemandOwner(project, std::string(32, 'f'), 1), "job").is_null());
    EXPECT_TRUE(ledger.poll(DemandOwner(std::string(32, 'f'), key, 1), "job").is_null());
    DemandHandoff handoff(path, "example", 1, "db", grants);
    DemandQueue queue;
    queue.finish(queue.admit(owner, owner.client(), "query", true).job, "result");
    handoff.save(queue);
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST_F(TeamLedgerTest, RecoverCommittedTeamDebitWithoutDispatchingOrBillingTwice)
{
    TeamLedger teams(file);
    const auto owner = teams.authorize(token, project, scopes);
    DemandEnvelope e(context, payload);
    {
        DemandJournal ledger(dbfile, "one", 31337, "lineage", grants, false, &teams);
        ledger.create(owner, e, "request", "job");
        ASSERT_TRUE(ledger.start("job"));
        // Simulate process loss after the metering transaction but before the journal commit.
        EXPECT_THROW(ledger.debit("job", true, 6, [&](int64_t n)
        {
            teams.charge(owner, "job", n, "eth_getBlockByNumber", 6, true);
            throw std::runtime_error("fault");
        }), Error);
        EXPECT_EQ(ledger.poll(owner, "job").at("rpc_calls"), 0);
    }
    for (int i = 0; i < 2; ++i)
    {
        DemandJournal ledger(dbfile, "one", 31337, "lineage", grants, true, &teams);
        EXPECT_TRUE(ledger.recover(true).empty());
        auto r = ledger.replay(owner, e, "replay" + std::to_string(i));
        EXPECT_EQ(r.at("state"), "interrupted");
        EXPECT_EQ(r.at("rpc_calls"), 1);
        EXPECT_EQ(r.at("reference_calls"), 1);
        EXPECT_EQ(r.at("rpc_cu"), 6);
        EXPECT_EQ(row(db.get(), "SELECT sum(cu) used FROM usage_daily").at("used"), 6);
    }
}

TEST_F(TeamLedgerTest, FailedJournalCommitSettlesBeforeFailureOrCancellation)
{
    TeamLedger teams(file);
    const auto owner = teams.authorize(token, project, scopes);
    DemandEnvelope e(context, payload);
    {
        DemandJournal ledger(dbfile, "one", 31337, "lineage", grants, false, &teams);
        for (const std::string id : {"failed", "cancelled"})
        {
            e.key = id;
            ledger.create(owner, e, "request-" + id, id);
            ASSERT_TRUE(ledger.start(id));
            EXPECT_THROW(ledger.debit(id, true, 4, [&](int64_t n)
            {
                teams.charge(owner, id, n, "eth_getBlockByNumber", 4, true);
                throw std::runtime_error("fault");
            }), Error);
            EXPECT_EQ(ledger.poll(owner, id).at("rpc_calls"), 0);
            if (id == "cancelled")
            {
                EXPECT_EQ(ledger.cancel(owner, id, "cancel").at("rpc_calls"), 1);
            }
            else
            {
                const Error failure(503, "failed", "job_store_unavailable");
                ledger.finish(id, {}, &failure);
            }
            const auto detail = ledger.history(owner, {{"request_id", "request-" + id}});
            EXPECT_EQ(detail.at("state"), id);
            EXPECT_EQ(detail.at("rpc_calls"), 1);
            EXPECT_EQ(detail.at("reference_calls"), 1);
            EXPECT_EQ(detail.at("rpc_cu"), 4);
        }
    }
    DemandJournal ledger(dbfile, "one", 31337, "lineage", grants, true, &teams);
    EXPECT_TRUE(ledger.recover(true).empty());
    EXPECT_EQ(ledger.poll(owner, "failed").at("rpc_cu"), 4);
    EXPECT_EQ(ledger.poll(owner, "cancelled").at("rpc_cu"), 4);
    EXPECT_EQ(row(db.get(), "SELECT sum(cu) used FROM usage_daily").at("used"), 8);
}

TEST_F(TeamLedgerTest, ReaderCannotWriteAndDamagedSchemaRefusesSpending)
{
    TeamLedger teams(file), reader(file, true);
    const auto owner = reader.authorize(token, project, scopes);
    EXPECT_THROW(reader.charge(owner, "reader", 1, "trace_block", 1), Error);
    sql(db.get(), "DROP TRIGGER add_daily");
    EXPECT_THROW(teams.charge(owner, "broken", 1, "trace_block", 1), Error);
    EXPECT_THROW((void)TeamLedger(file), Error);
    EXPECT_EQ(row(db.get(), "SELECT count(*) n FROM usage_events").at("n"), 0);
}

TEST(DemandQueue, RetryAfterHeaderRoundTrips)
{
    EXPECT_EQ(parse::parseHeaderFromString("retry-after"), http::Header::RetryAfter);
    EXPECT_EQ(std::format("{}", http::Header::RetryAfter), "Retry-After");
}
} // namespace
} // namespace dcn::contracts
