#include "contracts_rpc.hpp"
#include "unified.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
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
} // namespace
} // namespace dcn::contracts
