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
    struct Reservation;
    // The calling worker owns this scope through synchronous RPC dispatch.
    class Scope
    {
        friend class RpcBudget;
        std::string client;
        std::shared_ptr<Reservation> ticket;
        Scope* previous;

    public:
        explicit Scope(std::string clientId, std::shared_ptr<Reservation> reservation = nullptr);
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        ~Scope();
    };
    RpcBudget(const std::string& path,
              const J& config,
              const J& accounts = nullptr,
              const std::string& project = "local");
    std::shared_ptr<Reservation> reserve(const std::string& client);
    void charge(const std::string& method, bool reference = false);
    J snapshot();

private:
    struct Ledger;
    std::shared_ptr<Ledger> ledger;
    static thread_local Scope* scope;
    void chargeProject(const std::string& method);
    J projectSnapshot();
    int64_t cost(const std::string& method) const;
    std::mutex guard;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db {nullptr, sqlite3_close_v2};
    std::map<std::string, int64_t> prices;
    int64_t dailyLimit = 0, monthlyLimit = 0, defaultCost = 0;
};

std::shared_ptr<RpcBudget> makeRpcBudget(const std::string& path,
                                         const J& config,
                                         const J& accounts = nullptr,
                                         const std::string& project = "local");
} // namespace dcn::contracts
