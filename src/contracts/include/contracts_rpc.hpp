#pragma once
#include "common.hpp"
#include "rpc_budget.hpp"

#include <memory>
namespace dcn::contracts
{
struct Provider
{
    Rpc call;
    std::function<J(const std::string&, const J&)> callCode;
    std::function<J()> snapshot;
};
Provider makeProvider(const std::string& url, std::shared_ptr<RpcBudget> budget = nullptr, bool reference = false);
void verifyChain(Context&);
} // namespace dcn::contracts
