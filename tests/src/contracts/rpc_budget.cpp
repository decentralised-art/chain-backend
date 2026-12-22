#include "contracts_rpc.hpp"
#include "demand.hpp"
#include "unified.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <gtest/gtest.h>
#include <thread>

namespace dcn::contracts
{
namespace
{
class RpcBudgetTest : public ::testing::Test
{
protected:
    const std::filesystem::path dir =
        std::filesystem::canonical(std::filesystem::temp_directory_path()) /
        ("dcn-budget-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::string path = (dir / "rpc-budget.sqlite").string();
    J config = {{"daily_cu", 60},
                {"monthly_cu", 100},
                {"default_cu", 25},
                {"methods", {{"trace_block", 20}, {"trace_filter", 40}, {"eth_chainId", 0}}}};
    bool created = false;
    void SetUp() override
    {
        created = std::filesystem::create_directory(dir);
        ASSERT_TRUE(created);
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all);
    }
    void TearDown() override
    {
        if (created) std::filesystem::remove_all(dir);
    }
    template<typename Fn>
    void rejected(Fn fn)
    {
        try
        {
            fn();
            FAIL() << "Expected a local RPC budget rejection";
        }
        catch (const Error& e)
        {
            EXPECT_EQ(e.status, 429);
            EXPECT_EQ(e.code, "rpc_budget_exceeded");
            EXPECT_FALSE(e.retryProvider);
        }
    }
};

TEST_F(RpcBudgetTest, DisabledOrInvalidConfigNeverCreatesState)
{
    EXPECT_FALSE(makeRpcBudget(path, nullptr));
    EXPECT_THROW(makeRpcBudget(path, J::object()), Error);
    for (const J& bad : J::array({nullptr, 0, -1, false, 1.5, "100", 9007199254740992ULL}))
    {
        for (const auto key : {"daily_cu", "monthly_cu", "default_cu"})
        {
            auto invalid = config;
            invalid[key] = bad;
            EXPECT_THROW(makeRpcBudget(path, invalid), Error);
        }
    }
    auto invalid = config;
    invalid["limits"] = true;
    EXPECT_THROW(makeRpcBudget(path, invalid), Error);
    for (const J& bad : J::array({nullptr, J::array(), J {{"", 1}}, J {{"eth /bad", 0}}, J {{"foo", -1}}}))
    {
        invalid = config;
        invalid["methods"] = bad;
        EXPECT_THROW(makeRpcBudget(path, invalid), Error);
    }
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST_F(RpcBudgetTest, ExactDailyAllowanceAndRestart)
{
    {
        auto budget = makeRpcBudget(path, config);
        EXPECT_EQ(budget->snapshot().at("used_day_cu"), 0);
        budget->charge("trace_filter");
        budget->charge("trace_block");
        rejected([&] { budget->charge("trace_block"); });
        budget->charge("eth_chainId");
    }
    config["methods"]["trace_block"] = 1;
    auto restored = makeRpcBudget(path, config);
    rejected([&] { restored->charge("trace_block"); });
    auto snap = restored->snapshot();
    EXPECT_EQ(snap["used_day_cu"], 60);
    EXPECT_EQ(snap["used_month_cu"], 60);
    EXPECT_EQ(snap["rejected_day"], 2);
    EXPECT_EQ(snap["rejected_month"], 2);
    EXPECT_EQ(snap["methods"]["trace_block"]["calls_day"], 1);
    EXPECT_EQ(snap["methods"]["trace_block"]["used_month_cu"], 20);
    EXPECT_EQ(snap["methods"]["trace_block"]["cost_cu"], 1);
    EXPECT_EQ(snap["methods"]["eth_chainId"]["calls_month"], 1);
    EXPECT_EQ(snap["methods"]["eth_chainId"]["used_month_cu"], 0);
}

TEST_F(RpcBudgetTest, MonthlyCapSpansDatesAndExcludesPriorMonth)
{
    auto budget = makeRpcBudget(path, config);
    auto db = openDB(path);
    sql(db.get(), R"SQL(
        INSERT INTO rpc_usage(day,method,calls,cu,rejected)
        VALUES(date('now','start of month','-1 day'),'trace_block',5,100,9),
        (CASE WHEN date('now')=date('now','start of month')
              THEN date('now','+1 day') ELSE date('now','-1 day') END, 'trace_block',4,80,2)
    )SQL");
    budget->charge("trace_block");
    rejected([&] { budget->charge("trace_block"); });
    auto snap = budget->snapshot();
    EXPECT_EQ(snap["used_day_cu"], 20);
    EXPECT_EQ(snap["used_month_cu"], 100);
    EXPECT_EQ(snap["rejected_day"], 1);
    EXPECT_EQ(snap["rejected_month"], 3);
    EXPECT_EQ(snap["methods"]["trace_block"]["calls_day"], 1);
    EXPECT_EQ(snap["methods"]["trace_block"]["calls_month"], 5);
}

TEST_F(RpcBudgetTest, ConcurrentWorkersCannotOverspend)
{
    config["daily_cu"] = 251;
    config["monthly_cu"] = 500;
    config.erase("methods");
    auto a = makeRpcBudget(path, config);
    auto b = makeRpcBudget(path, config);
    std::atomic<int> accepted = 0, denied = 0, failures = 0;
    {
        std::vector<std::jthread> workers;
        for (int i = 0; i < 8; i++)
            workers.emplace_back(
                [&, account = i % 2 ? a : b]
                {
                    for (int k = 0; k < 8; k++)
                        try
                        {
                            account->charge("eth_call");
                            ++accepted;
                        }
                        catch (const Error& e)
                        {
                            if (e.status == 429 && e.code == "rpc_budget_exceeded")
                                ++denied;
                            else
                                ++failures;
                        }
                        catch (...)
                        {
                            ++failures;
                        }
                });
    }
    EXPECT_EQ(accepted.load(), 10);
    EXPECT_EQ(denied.load(), 54);
    EXPECT_EQ(failures.load(), 0);
    auto snap = b->snapshot();
    EXPECT_EQ(snap["used_day_cu"], 250);
    EXPECT_EQ(snap["methods"]["eth_call"]["cost_cu"], 25);
    EXPECT_EQ(snap["methods"]["eth_call"]["calls_day"], 10);
}

TEST_F(RpcBudgetTest, DenialDoesNotDispatchOrLeavePendingRead)
{
    auto budget = makeRpcBudget(path, config);
    budget->charge("trace_filter");
    budget->charge("trace_block");
    auto provider = makeProvider("http://127.0.0.1:1", budget);
    for (int i = 0; i < 2; ++i)
    {
        rejected([&] { (void)provider.call("trace_filter", J::array({J::object()})); });
        rejected([&] { (void)provider.call("trace_block", {"0x1"}); });
    }
    EXPECT_TRUE(provider.snapshot().empty());
    EXPECT_EQ(budget->snapshot().at("rejected_day"), 4);
}

TEST_F(RpcBudgetTest, BudgetWriteFailureStopsProvider)
{
    auto budget = makeRpcBudget(path, config);
    auto provider = makeProvider("http://127.0.0.1:1", budget);
    auto db = openDB(path);
    sql(db.get(), "DROP TABLE rpc_usage");
    EXPECT_THROW(provider.call("trace_filter", J::array({J::object()})), std::runtime_error);
    EXPECT_TRUE(provider.snapshot().empty());
}

TEST_F(RpcBudgetTest, JobSeesEveryDispatchedCallEvenAtZeroPriceAndNestedScopesRestoreTheOwner)
{
    auto meter = makeRpcBudget(path, config);
    auto prices = meter->pricing();
    EXPECT_EQ(prices.at("unit"), "configured_cu");
    EXPECT_EQ(prices.at("primary"), prices.at("reference"));
    EXPECT_EQ(prices.at("primary").at("methods"), config.at("methods"));
    EXPECT_EQ(prices.at("primary").at("default_cu"), 25);
    int calls = 0;
    int64_t spent = 0;
    {
        RpcBudget::Scope scope("client", {}, [&](const std::string&, bool control, int64_t cu)
        {
            if (calls == 2) fail(429, "Call cap", "job_budget_exceeded");
            EXPECT_EQ(control, calls == 1);
            ++calls;
            spent += cu;
        });
        meter->charge("trace_filter");
        {
            RpcBudget::Scope other("independent");
            meter->charge("eth_chainId");
        }
        meter->charge("eth_chainId", true);
        EXPECT_THROW(meter->charge("trace_block"), Error);
    }
    meter->charge("trace_block");
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(spent, 40);
    EXPECT_EQ(meter->snapshot()["used_day_cu"], 60);
    EXPECT_EQ(meter->snapshot()["methods"]["trace_block"]["calls_day"], 1);
    EXPECT_EQ(meter->snapshot()["methods"]["eth_chainId"]["calls_day"], 2);
}

TEST_F(RpcBudgetTest, JobRefusalOrStoreFailureDoesNotReachTransportOrLeavePendingRead)
{
    auto meter = makeRpcBudget(path, config);
    auto provider = makeProvider("http://127.0.0.1:1", meter);
    int attempts = 0;
    RpcBudget::Scope scope("client", {}, [&](const std::string&, bool, int64_t)
    {
        if (++attempts == 1) fail(409, "Cancelled", "job_cancelled");
        fail(503, "Job store offline", "job_store_unavailable");
    });
    for (const auto* expected : {"job_cancelled", "job_store_unavailable"})
    {
        try
        {
            provider.call("trace_block", {"0x1"});
            FAIL() << "A rejected job must not be sent";
        }
        catch (const Error& e)
        {
            EXPECT_EQ(e.code, expected);
        }
    }
    EXPECT_EQ(attempts, 2);
    EXPECT_TRUE(provider.snapshot().empty());
    EXPECT_EQ(meter->snapshot()["used_day_cu"], 0);
}

TEST_F(RpcBudgetTest, FailedAttemptStillCountsAndRetryCannotExceedJobCapWithParallelRpcEnabled)
{
    auto storage = openDB((dir / "index.sqlite").string());
    Context c;
    c.db = storage.get();
    c.parallelRpc = true;
    c.chainId = 1;
    initDemand(c);
    auto meter = makeRpcBudget(path, {{"daily_cu", 100}, {"monthly_cu", 100}, {"default_cu", 2}});
    int paid = 0, sent = 0, controls = 0, traces = 0;
    auto dispatch = [&](bool reference, const std::string& method) -> J
    {
        meter->charge(method, reference);
        ++sent;
        if (method == "eth_chainId") return "0x1";
        if (method == "eth_getBlockByNumber")
            return {{"number", "0x1"}, {"hash", "0x" + std::string(64, '1')}, {"transactions", J::array()}};
        EXPECT_EQ(method, "trace_block");
        ++traces;
        fail(504, "Timed out", "rpc_timeout");
    };
    c.rpc = [&](const std::string& m, const J&) { return dispatch(false, m); };
    c.reference = [&](const std::string& m, const J&) { return dispatch(true, m); };
    RpcBudget::Scope scope("client", {}, [&](const std::string&, bool control, int64_t cu)
    {
        if (paid == 7) fail(429, "Call cap", "job_budget_exceeded");
        EXPECT_EQ(cu, 2);
        ++paid;
        if (control) ++controls;
    });
    try
    {
        demandIndex(c, "POST", {{"chain_id", 1}, {"height", 1}}, 10);
        FAIL() << "Retry exceeded the request cap";
    }
    catch (const Error& e)
    {
        EXPECT_EQ(e.code, "job_budget_exceeded");
    }
    EXPECT_EQ(paid, 7);
    EXPECT_EQ(sent, paid);
    EXPECT_EQ(controls, 3);
    EXPECT_EQ(traces, 1);
    EXPECT_EQ(meter->snapshot()["used_day_cu"], 14);
    EXPECT_EQ(demandStats(c).at("scopes"), 0);
}

TEST_F(RpcBudgetTest, CoalescedWaitersCanCancelOrRecheckTheirOwnPolicyBeforeDispatch)
{
    using namespace std::chrono_literals;
    auto meter = makeRpcBudget(path, config);
    auto provider = makeProvider("http://127.0.0.1:1", meter);
    const auto request = [&]() -> std::string
    {
        try { provider.call("trace_block", {"0x2"}); }
        catch (const Error& error) { return error.code; }
        return "unexpected_success";
    };
    std::promise<void> blocked, release;
    auto ready = blocked.get_future();
    auto resume = release.get_future();
    auto first = std::async(std::launch::async, [&]
    {
        RpcBudget::Scope scope("first", {}, [&](const std::string&, bool, int64_t)
        {
            blocked.set_value();
            if (resume.wait_for(10s) != std::future_status::ready) fail(500, "Timeout");
            fail(409, "Cancelled", "job_cancelled");
        });
        return request();
    });
    ASSERT_EQ(ready.wait_for(5s), std::future_status::ready);
    auto second = std::async(std::launch::async, [&]
    {
        RpcBudget::Scope scope("second", {}, [](const std::string&, bool, int64_t)
        { fail(429, "No allowance", "job_budget_exceeded"); });
        return request();
    });
    int waits = 0;
    {
        RpcBudget::Scope scope("third", {}, {}, [&]
        { if (++waits > 1) fail(409, "Stop waiting", "job_cancelled"); });
        EXPECT_EQ(request(), "job_cancelled");
        EXPECT_GT(waits, 1);
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (provider.snapshot()["trace_block"]["coalesced"] != 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(10ms);
    release.set_value();
    EXPECT_EQ(first.get(), "job_cancelled");
    EXPECT_EQ(second.get(), "job_budget_exceeded");
    EXPECT_EQ(provider.snapshot()["trace_block"]["coalesced"], 2);
    EXPECT_EQ(provider.snapshot()["trace_block"]["calls"], 0);
    EXPECT_EQ(meter->snapshot()["used_day_cu"], 0);
}

class RpcAccountsTest : public RpcBudgetTest
{
protected:
    const std::string ledger = (dir / "pool.sqlite").string();
    J policy = {{"path", ledger},
                {"primary", "VC"},
                {"reference", "CN"},
                {"initialize", true},
                {"providers",
                 {{"VC",
                   {{"daily_cu", 80},
                    {"monthly_cu", 160},
                    {"client_daily_cu", 60},
                    {"client_monthly_cu", 120},
                    {"reserve_cu", 40},
                    {"default_cu", 20},
                    {"methods", {{"trace_block", 40}}}}},
                  {"CN",
                   {{"daily_cu", 10},
                    {"monthly_cu", 20},
                    {"client_daily_cu", 8},
                    {"client_monthly_cu", 16},
                    {"reserve_cu", 2},
                    {"default_cu", 1}}}}}};

    std::shared_ptr<RpcBudget> open(const std::string& project = "a")
    {
        return makeRpcBudget(path, nullptr, policy, project);
    }
};
TEST_F(RpcAccountsTest, ProjectAndCredentialCapsUseSharedLedgerEvenWhenRolesSwap)
{
    auto a = open("alpha");
    std::swap(policy["primary"], policy["reference"]);
    auto b = open("beta");
    {
        RpcBudget::Scope scope("client");
        a->charge("trace_block");
        auto any = a->snapshot();
        EXPECT_EQ(any["providers"]["VC"]["alerts"].size(), 1);
        EXPECT_EQ(any["providers"]["VC"]["alerts"][0]["percent"], 50);
        a->charge("other");
        rejected([&] { a->charge("other"); });
        auto snap = a->snapshot();
        EXPECT_EQ(snap["providers"]["VC"]["alerts"][1]["percent"], 75);
        EXPECT_EQ(snap["providers"]["VC"]["clients"][0]["client"], "alpha:client");
        b->charge("other", true);
        b->charge("eth_chainId");
        rejected([&] { b->charge("other", true); });
        auto result = b->snapshot();
        EXPECT_EQ(result["providers"]["VC"]["used_day_cu"], 80);
        EXPECT_EQ(result["providers"]["VC"]["clients"].size(), 1);
        EXPECT_EQ(result["providers"]["VC"]["clients"][0]["client"], "beta:client");
        EXPECT_EQ(result["providers"]["VC"]["clients"][0]["used_day_cu"], 20);
        EXPECT_EQ(result["providers"]["CN"]["used_month_cu"], 1);
    }
    EXPECT_FALSE(std::filesystem::exists(path));
    policy["initialize"] = false;
    auto restored = open("restored");
    rejected([&] { restored->charge("eth_chainId", true); });
    restored->charge("eth_chainId");
    EXPECT_EQ(restored->snapshot()["providers"]["CN"]["used_day_cu"], 2);
}

TEST_F(RpcAccountsTest, ReserveBothPoolsSpendOnlyUsedPartAndReleaseRemainder)
{
    auto a = open("alpha");
    auto b = open("beta");
    {
        auto ticket = a->reserve("A");
        auto ticket2 = b->reserve("B");
        EXPECT_EQ(a->snapshot()["providers"]["VC"]["reserved_cu"], 80);
        rejected([&] { b->reserve("C"); });
        rejected([&] { a->charge("other"); });
        {
            RpcBudget::Scope scope("A", ticket);
            a->charge("other");
            a->charge("eth_chainId", true);
            EXPECT_EQ(b->snapshot()["providers"]["VC"]["reserved_cu"], 60);
            EXPECT_EQ(b->snapshot()["providers"]["CN"]["reserved_cu"], 3);
            // A second identity cannot spend the caller's reservation.
            {
                RpcBudget::Scope different("D", ticket);
                rejected([&] { a->charge("other"); });
            }
            a->charge("other");
            rejected([&] { a->charge("other"); });
        }
    }
    auto now = a->snapshot();
    EXPECT_EQ(now["providers"]["VC"]["reserved_cu"], 0);
    EXPECT_EQ(now["providers"]["VC"]["used_day_cu"], 40);
    EXPECT_EQ(now["providers"]["CN"]["reserved_cu"], 0);
    EXPECT_EQ(now["providers"]["CN"]["used_day_cu"], 1);
    b->charge("trace_block");
}

TEST_F(RpcAccountsTest, FailedAdmissionLeavesOtherPoolUnchangedAndStrandedHoldsExpire)
{
    policy["providers"]["CN"]["daily_cu"] = 2;
    auto a = open();
    auto old = a->reserve("A");
    rejected([&] { a->reserve("B"); });
    EXPECT_EQ(a->snapshot()["providers"]["VC"]["reserved_cu"], 40);
    auto db = openDB(ledger);
    sql(db.get(), "UPDATE rpc_account_holds SET expires=0");
    auto live = a->reserve("B");
    RpcBudget::Scope scope("A", old);
    rejected([&] { a->charge("eth_chainId", true); });
    EXPECT_EQ(a->snapshot()["providers"]["CN"]["reserved_cu"], 2);
}

TEST_F(RpcAccountsTest, RestartReclaimsOnlyUnspentUnitsBeforeReadmittingQueuedJobs)
{
    policy["providers"]["VC"]["daily_cu"] = 60;
    auto active = open();
    active->reclaimJobs("lineage");
    auto stranded = active->reserve("A");
    {
        RpcBudget::Scope scope("A", stranded);
        active->charge("other");
        active->charge("eth_chainId", true);
    }
    // Keep the hold in storage as a SIGKILL would. Before reclaim, even
    // this same client's well-budgeted queued job cannot be admitted.
    active.reset();
    auto restored = open();
    rejected([&] { open()->reserve("A"); });
    const auto before = restored->snapshot();
    EXPECT_EQ(before["providers"]["VC"]["reserved_cu"], 20);
    EXPECT_EQ(before["providers"]["CN"]["reserved_cu"], 1);
    restored->reclaimJobs("lineage");
    const auto after = restored->snapshot();
    EXPECT_EQ(after["providers"]["VC"]["used_day_cu"], 20);
    EXPECT_EQ(after["providers"]["CN"]["used_day_cu"], 1);
    EXPECT_EQ(after["providers"]["VC"]["reserved_cu"], 0);
    EXPECT_EQ(after["providers"]["CN"]["reserved_cu"], 0);
    auto replacement = restored->reserve("A");
    EXPECT_THROW(restored->reclaimJobs("lineage"), Error);
    stranded.reset();
    EXPECT_EQ(restored->snapshot()["providers"]["VC"]["reserved_cu"], 40);
    RpcBudget::Scope scope("A", replacement);
    restored->charge("trace_block");
    EXPECT_EQ(restored->snapshot()["providers"]["VC"]["used_day_cu"], 60);
    rejected([&] { restored->charge("other"); });
}

TEST_F(RpcAccountsTest, ReclaimIgnoresOtherWriterProjectLineageAndLegacyHoldsSharingOneAccount)
{
    for (auto& provider : policy["providers"])
        for (auto cap : {"daily_cu", "monthly_cu", "client_daily_cu", "client_monthly_cu"})
            provider[cap] = 1000;
    const auto remote = dir / "separate-host";
    ASSERT_TRUE(std::filesystem::create_directory(remote));
    std::filesystem::permissions(remote, std::filesystem::perms::owner_all);
    auto otherWriter = makeRpcBudget((remote / "rpc-budget.sqlite").string(), nullptr, policy, "a");
    otherWriter->reclaimJobs("lineage");
    auto otherProject = open("ab");
    otherProject->reclaimJobs("lineage");
    auto otherLineage = open();
    otherLineage->reclaimJobs("different");
    auto legacy = open();
    auto local = open();
    local->reclaimJobs("lineage");
    auto a = otherWriter->reserve("A");
    auto b = otherProject->reserve("A");
    auto c = otherLineage->reserve("A");
    auto d = legacy->reserve("A");
    auto e = local->reserve("A");
    auto f = local->reserve("B");
    EXPECT_THROW(legacy->reclaimJobs("lineage"), Error);
    auto restored = open();
    EXPECT_EQ(restored->snapshot()["providers"]["VC"]["reserved_cu"], 240);
    restored->reclaimJobs("lineage");
    EXPECT_EQ(restored->snapshot()["providers"]["VC"]["reserved_cu"], 160);
    EXPECT_EQ(restored->snapshot()["providers"]["CN"]["reserved_cu"], 8);
    for (auto* hold : {&a, &b, &c, &d}) hold->reset();
    EXPECT_EQ(restored->snapshot()["providers"]["VC"]["reserved_cu"], 0);
    EXPECT_EQ(restored->snapshot()["providers"]["CN"]["reserved_cu"], 0);
}

TEST_F(RpcAccountsTest, ReclaimChecksLedgerGuardAndDoesNotRequireProviderAccounts)
{
    auto standalone = makeRpcBudget(path, config);
    EXPECT_NO_THROW(standalone->reclaimJobs("lineage"));
    EXPECT_FALSE(std::filesystem::exists(path + ".writer.sqlite"));
    auto a = open();
    EXPECT_THROW(a->reclaimJobs(""), Error);
    a->reclaimJobs("lineage");
    auto old = a->reserve("A");
    auto b = open();
    {
        auto pin = openDB(ledger + ".pin");
        sql(pin.get(), "UPDATE rpc_guard SET sequence=sequence+1");
    }
    EXPECT_THROW(b->reclaimJobs("lineage"), Error);
    auto storage = openDB(ledger);
    EXPECT_EQ(row(storage.get(), "SELECT count(*) n FROM rpc_account_holds").at("n"), 2);
}

TEST_F(RpcAccountsTest, ReconciliationCannotRefundCallsOrResetTheMonth)
{
    policy["floors"] = {{"VC", {{"day_cu", 20}, {"month_cu", 140}}}};
    open()->charge("other");
    policy["floors"] = {{"VC", {{"day_cu", 1}, {"month_cu", 1}}}};
    auto a = open();
    rejected([&] { a->charge("other"); });
    auto p = a->snapshot()["providers"]["VC"];
    EXPECT_EQ(p["used_day_cu"], 40);
    EXPECT_EQ(p["used_month_cu"], 160);
    EXPECT_EQ(p["calls_day"], 1);
    EXPECT_EQ(p["rejected_month"], 1);
    EXPECT_EQ(p["alerts"].size(), 4);
}

TEST_F(RpcAccountsTest, AccountAndProjectLimitsBothApply)
{
    config["daily_cu"] = 20;
    auto a = makeRpcBudget(path, config, policy, "alpha");
    a->charge("trace_block");
    rejected([&] { a->charge("trace_block"); });
    auto p = a->snapshot();
    EXPECT_EQ(p["used_day_cu"], 20);
    EXPECT_EQ(p["providers"]["VC"]["used_day_cu"], 40);
}

TEST_F(RpcAccountsTest, JobDebitUsesProviderSpecificPricesAndRefusalPreservesBothLedgersAndHolds)
{
    auto meter = makeRpcBudget(path, config, policy, "alpha");
    auto prices = meter->pricing();
    EXPECT_EQ(prices["primary"]["default_cu"], 20);
    EXPECT_EQ(prices["primary"]["methods"]["trace_block"], 40);
    EXPECT_EQ(prices["reference"]["default_cu"], 1);
    EXPECT_TRUE(prices["reference"]["methods"].is_object());
    EXPECT_FALSE(prices.contains("providers"));
    std::vector<int64_t> paid;
    {
        RpcBudget::Scope scope("client", meter->reserve("client"), [&](const std::string& method, bool control, int64_t cu)
        {
            if (method == "other") fail(429, "Stop", "job_budget_exceeded");
            EXPECT_EQ(control, method == "eth_chainId");
            paid.push_back(cu);
        });
        meter->charge("trace_block");
        meter->charge("eth_chainId", true);
        const auto before = meter->snapshot();
        EXPECT_THROW(meter->charge("other", true), Error);
        EXPECT_THROW(meter->charge("other"), Error);
        EXPECT_EQ(meter->snapshot(), before);
        EXPECT_EQ(before.at("providers").at("CN").at("reserved_cu"), 1);
        EXPECT_EQ(before.at("used_day_cu"), 20);
    }
    EXPECT_EQ(paid, (std::vector<int64_t>{40, 1}));
    EXPECT_EQ(meter->snapshot()["providers"]["CN"]["reserved_cu"], 0);
}

TEST_F(RpcAccountsTest, JobCounterOnlyRunsForApprovedCharges)
{
    int calls = 0;
    RpcBudget::Scope scope("client", {}, [&](const std::string&, bool, int64_t) { ++calls; });
    auto first = open();
    first->charge("trace_block");
    rejected([&] { first->charge("trace_block"); });
    EXPECT_EQ(calls, 1);
    config["daily_cu"] = 1;
    auto next = makeRpcBudget(path, config, policy, "b");
    rejected([&] { next->charge("trace_block"); });
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(next->snapshot()["providers"]["VC"]["used_day_cu"], 40);
}

TEST_F(RpcAccountsTest, ProviderRefusalDoesNotConsumeProjectAllowance)
{
    policy["providers"]["VC"]["daily_cu"] = 40;
    auto a = makeRpcBudget(path, config, policy, "alpha");
    a->charge("trace_block");
    rejected([&] { a->charge("trace_block"); });
    const auto p = a->snapshot();
    EXPECT_EQ(p["used_day_cu"], 20);
    EXPECT_EQ(p["methods"]["trace_block"]["calls_day"], 1);
    EXPECT_EQ(p["providers"]["VC"]["used_day_cu"], 40);
    EXPECT_EQ(p["providers"]["VC"]["rejected_day"], 1);
}

TEST_F(RpcAccountsTest, IncompleteOrRestoredStateAndPolicyChangesFailClosed)
{
    namespace fs = std::filesystem;
    policy["initialize"] = false;
    EXPECT_THROW(open(), Error);
    EXPECT_FALSE(fs::exists(ledger));
    policy["initialize"] = true;
    open()->charge("other");
    fs::copy_file(ledger, dir / "snapshot");
    open()->charge("other");
    auto saved = policy;
    policy["providers"]["CN"]["daily_cu"] = 99;
    EXPECT_THROW(open(), Error);
    policy = saved;
    fs::copy_file(dir / "snapshot", ledger, fs::copy_options::overwrite_existing);
    EXPECT_THROW(open(), Error);
    fs::rename(ledger, dir / "stale");
    EXPECT_THROW(open(), Error);
    EXPECT_FALSE(fs::exists(ledger));
}

TEST_F(RpcAccountsTest, ExternalGuardRejectsRestoreOfTheWholeAccountDirectory)
{
    namespace fs = std::filesystem;
    const auto accounts = dir / "accounts";
    const auto project = dir / "project";
    const auto guard = dir / "independent" / "accounts.pin";
    ASSERT_TRUE(fs::create_directory(accounts));
    ASSERT_TRUE(fs::create_directory(project));
    ASSERT_TRUE(fs::create_directory(guard.parent_path()));
    policy["path"] = (accounts / "usage.sqlite").string();
    policy["guard_path"] = guard.string();
    const auto start = [&] { return makeRpcBudget((project / "rpc-budget.sqlite").string(), nullptr, policy); };
    start()->charge("other");
    EXPECT_TRUE(fs::exists(guard));
    EXPECT_FALSE(fs::exists(accounts / "usage.sqlite.pin"));
    fs::copy(accounts, dir / "backup", fs::copy_options::recursive);
    policy["initialize"] = false;
    start()->charge("other");
    EXPECT_EQ(start()->snapshot()["providers"]["VC"]["used_day_cu"], 40);
    fs::rename(accounts, dir / "current");
    fs::rename(dir / "backup", accounts);
    EXPECT_THROW(start(), Error);
    policy["initialize"] = true;
    EXPECT_THROW(start(), Error);
    fs::rename(accounts, dir / "old");
    fs::rename(dir / "current", accounts);
    EXPECT_EQ(start()->snapshot()["providers"]["VC"]["used_day_cu"], 40);
}

TEST_F(RpcAccountsTest, ExplicitGuardMustBeOutsideTheAccountAndProjectDirectories)
{
    namespace fs = std::filesystem;
    const auto accounts = dir / "accounts";
    const auto project = dir / "project";
    ASSERT_TRUE(fs::create_directory(accounts));
    ASSERT_TRUE(fs::create_directory(project));
    fs::create_directory_symlink(accounts, dir / "alias");
    policy["path"] = (accounts / "usage.sqlite").string();
    for (const auto& guard : {fs::path("relative.pin"), accounts / "same.pin", project / "snapshot.pin",
                              dir / "alias" / "inside.pin", dir / "unused" / ".." / "accounts" / "inside.pin"})
    {
        policy["guard_path"] = guard.string();
        EXPECT_THROW(makeRpcBudget((project / "rpc-budget.sqlite").string(), nullptr, policy), Error);
    }
    EXPECT_FALSE(fs::exists(accounts / "usage.sqlite"));
}

TEST_F(RpcAccountsTest, ConcurrentProcessesSharingStorageCannotOverspend)
{
    auto first = open("one");
    auto second = open("two");
    std::atomic<int> accepted = 0, denied = 0, unexpected = 0;
    {
        std::vector<std::jthread> workers;
        for (int i = 0; i < 8; i++)
            workers.emplace_back(
                [&, i]
                {
                    RpcBudget::Scope scope("client-" + std::to_string(i));
                    auto& b = i % 2 ? first : second;
                    for (int n = 0; n < 4; n++)
                        try
                        {
                            b->charge("other");
                            ++accepted;
                        }
                        catch (const Error& e)
                        {
                            if (e.code == "rpc_budget_exceeded")
                                ++denied;
                            else
                                ++unexpected;
                        }
                        catch (...)
                        {
                            ++unexpected;
                        }
                });
    }
    EXPECT_EQ(accepted.load(), 4);
    EXPECT_EQ(denied.load(), 28);
    EXPECT_EQ(unexpected.load(), 0);
    EXPECT_EQ(second->snapshot()["providers"]["VC"]["used_day_cu"], 80);
}

TEST_F(RpcAccountsTest, InvalidAccountDefinitionsDoNotOpenStorage)
{
    auto initial = policy;
    for (const auto* key :
         {"daily_cu", "monthly_cu", "client_daily_cu", "client_monthly_cu", "reserve_cu", "default_cu"})
    {
        policy = initial;
        policy["providers"]["VC"][key] = 0;
        EXPECT_THROW(open(), Error);
    }
    policy = initial;
    policy["providers"]["VC"]["methods"]["trace_block"] = 0;
    EXPECT_THROW(open(), Error);
    policy = initial;
    policy["reference"] = "VC";
    EXPECT_THROW(open(), Error);
    EXPECT_FALSE(std::filesystem::exists(ledger));
}
} // namespace
} // namespace dcn::contracts
