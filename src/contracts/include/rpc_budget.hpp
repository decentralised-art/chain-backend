#pragma once

#include "common.hpp"

#include <map>
#include <memory>
#include <mutex>

namespace dcn::contracts
{
class RpcBudget
{
public:
    RpcBudget(const std::string& path, const J& config);
    void charge(const std::string& method);
    J snapshot();

private:
    int64_t cost(const std::string& method) const;
    std::mutex guard;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db {nullptr, sqlite3_close_v2};
    std::map<std::string, int64_t> prices;
    int64_t dailyLimit, monthlyLimit, defaultCost;
};

std::shared_ptr<RpcBudget> makeRpcBudget(const std::string& path, const J& config);
} // namespace dcn::contracts
