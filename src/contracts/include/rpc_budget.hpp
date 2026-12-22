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
        std::function<void(const std::string&, bool, int64_t)> debit;
        std::function<void()> checkJob;
        Scope* previous;

    public:
        // debit(method, isReference, cu) commits the job's attempt before dispatch.
        // Both callbacks may throw. They must never acquire the RPC budget recursively.
        explicit Scope(std::string clientId,
                       std::shared_ptr<Reservation> reservation = nullptr,
                       std::function<void(const std::string&, bool, int64_t)> onDebit = {},
                       std::function<void()> onCheck = {});
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        ~Scope();
    };
    RpcBudget(const std::string& path,
              const J& config,
              const J& accounts = nullptr,
              const std::string& project = "local");
    // Call once after acquiring the project writer leases, before recovering or
    // accepting demand jobs. Only that writer's unused holds are reclaimed.
    void reclaimJobs(const std::string& lineage);
    std::shared_ptr<Reservation> reserve(const std::string& client);
    static void checkpoint();
    void charge(const std::string& method, bool reference = false);
    J pricing() const;
    J snapshot();

private:
    struct Ledger;
    std::shared_ptr<Ledger> ledger;
    static thread_local Scope* scope;
    static void debitJob(const std::string& method, bool reference, int64_t cu);
    void chargeProject(const std::string& method, bool reference, int64_t jobCost);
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
