#pragma once

#include "contracts_rpc.hpp"

#include <chrono>
#include <vector>

namespace dcn::contracts
{
// Endpoint identities are deployment configuration. They are never supplied by API clients.
std::vector<Provider> eventSpares(const std::string& primary, const std::string& reference, const J& urls,
                                  std::shared_ptr<RpcBudget> budget = nullptr);

// Single-writer state for the event projection only. A candidate pair lives for an
// entire attempt, including the final header checks before committing the cursor.
class EventRpcPool
{
    using Clock = std::chrono::steady_clock;
    const std::chrono::milliseconds cooldown;
    std::vector<Rpc> nodes;
    std::vector<Clock::time_point> retryAfter;
    size_t dataSlot = 0, controlSlot;
    uint64_t failures = 0, switches = 0, resamples = 0;

    J run(Context& base, const std::function<J(Context&)>& action);

public:
    EventRpcPool(const Context&, const std::vector<Provider>& spares, std::chrono::milliseconds cooldown);
    J sync(Context& base, int64_t maxBlocks, int64_t keepBlocks);
    int64_t recent(Context& base);
    J snapshot() const;
};
} // namespace dcn::contracts
