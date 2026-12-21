#include "rpc_budget.hpp"

#include "unified.hpp"

#include <algorithm>

namespace dcn::contracts
{
namespace
{
// Keep the cost history separate from graph and history transactions. A rollback
// of an index update cannot refund an RPC that has already reached its provider.
constexpr auto schema = R"SQL(
CREATE TABLE IF NOT EXISTS rpc_usage (
  day TEXT NOT NULL, method TEXT NOT NULL,
  calls INTEGER NOT NULL CHECK(calls >= 0),
  cu INTEGER NOT NULL CHECK(cu >= 0),
  rejected INTEGER NOT NULL CHECK(rejected >= 0),
  PRIMARY KEY(day,method)
) WITHOUT ROWID;
)SQL";

int64_t units(const J& value, bool allowZero)
{
    check(value.is_number_integer() && value >= (allowZero ? 0 : 1) && value.get<uint64_t>() <= 9007199254740991ULL,
          "Invalid RPC budget units");
    return value.get<int64_t>();
}
std::string utcDay(sqlite3* db) { return row(db, "SELECT date('now') AS day").at("day").get<std::string>(); }
} // namespace

RpcBudget::RpcBudget(const std::string& path, const J& config)
{
    fields(config, {"daily_cu", "monthly_cu", "default_cu", "methods"});
    check(config.contains("daily_cu") && config.contains("monthly_cu") && config.contains("default_cu"),
          "Expected daily, monthly and fallback RPC costs");
    dailyLimit = units(config.at("daily_cu"), false);
    monthlyLimit = units(config.at("monthly_cu"), false);
    defaultCost = units(config.at("default_cu"), false);
    if (config.contains("methods"))
    {
        const auto& methods = config.at("methods");
        check(methods.is_object() && methods.size() <= 128, "Expected at most 128 RPC prices");
        for (const auto& [method, price] : methods.items())
        {
            check(!method.empty() && method.size() <= 128 &&
                      std::ranges::all_of(method,
                                          [](char c)
                                          {
                                              return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                                     (c >= '0' && c <= '9') || c == '_';
                                          }),
                  "Invalid RPC method name");
            prices.emplace(method, units(price, true));
        }
    }

    db = openDB(path);
    sql(db.get(), "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;");
    sql(db.get(), schema);
}

int64_t RpcBudget::cost(const std::string& method) const
{
    const auto it = prices.find(method);
    return it == prices.end() ? defaultCost : it->second;
}

void RpcBudget::charge(const std::string& method)
{
    const auto price = cost(method);
    std::lock_guard lock(guard);
    bool denied = false;
    atomic(db.get(),
           [&]
           {
               // BEGIN IMMEDIATE serializes the check and charge across connections.
               const auto day = utcDay(db.get());
               const auto month = day.substr(0, 7);
               const auto used = row(db.get(),
                                     R"SQL(
            SELECT coalesce(sum(CASE WHEN day=? THEN cu ELSE 0 END),0) AS today,
                   coalesce(sum(cu),0) AS this_month
            FROM rpc_usage WHERE day BETWEEN ? AND ?
        )SQL",
                                     {day, month + "-01", month + "-31"});
               denied = price > 0 && (used.at("today").get<int64_t>() > dailyLimit - price ||
                                      used.at("this_month").get<int64_t>() > monthlyLimit - price);
               sql(db.get(),
                   R"SQL(
            INSERT INTO rpc_usage(day,method,calls,cu,rejected) VALUES (?,?,?,?,?)
            ON CONFLICT(day,method) DO UPDATE SET
                calls=calls+excluded.calls, cu=cu+excluded.cu, rejected=rejected+excluded.rejected
        )SQL",
                   {day, method, !denied, denied ? 0 : price, denied});
           });
    if (denied) fail(429, "RPC cost would exceed the daily or monthly allowance", "rpc_budget_exceeded");
}

J RpcBudget::snapshot()
{
    std::lock_guard lock(guard);
    const auto day = utcDay(db.get());
    const auto month = day.substr(0, 7);
    int64_t usedDay = 0, usedMonth = 0, rejectedDay = 0, rejectedMonth = 0;
    J methods = J::object();
    for (const auto& [method, price] : prices)
        methods[method] = {
            {"cost_cu", price}, {"calls_day", 0}, {"calls_month", 0}, {"used_day_cu", 0}, {"used_month_cu", 0}};

    auto records = rows(db.get(),
                        R"SQL(
        SELECT method, sum(calls) AS calls_month, sum(cu) AS used_month_cu, sum(rejected) AS rejected_month,
               sum(CASE WHEN day=? THEN calls ELSE 0 END) AS calls_day,
               sum(CASE WHEN day=? THEN cu ELSE 0 END) AS used_day_cu,
               sum(CASE WHEN day=? THEN rejected ELSE 0 END) AS rejected_day
        FROM rpc_usage WHERE day BETWEEN ? AND ? GROUP BY method
    )SQL",
                        {day, day, day, month + "-01", month + "-31"});
    for (const auto& item : records)
    {
        const auto& name = item.at("method").get_ref<const std::string&>();
        usedDay += item.at("used_day_cu").get<int64_t>();
        usedMonth += item.at("used_month_cu").get<int64_t>();
        rejectedDay += item.at("rejected_day").get<int64_t>();
        rejectedMonth += item.at("rejected_month").get<int64_t>();
        methods[name] = {{"cost_cu", cost(name)},
                         {"calls_day", item.at("calls_day")},
                         {"calls_month", item.at("calls_month")},
                         {"used_day_cu", item.at("used_day_cu")},
                         {"used_month_cu", item.at("used_month_cu")}};
    }
    return {{"day", day},
            {"month", month},
            {"daily_cu", dailyLimit},
            {"monthly_cu", monthlyLimit},
            {"default_cu", defaultCost},
            {"used_day_cu", usedDay},
            {"used_month_cu", usedMonth},
            {"rejected_day", rejectedDay},
            {"rejected_month", rejectedMonth},
            {"methods", std::move(methods)}};
}

std::shared_ptr<RpcBudget> makeRpcBudget(const std::string& path, const J& config)
{
    return config.is_null() ? nullptr : std::make_shared<RpcBudget>(path, config);
}
} // namespace dcn::contracts
