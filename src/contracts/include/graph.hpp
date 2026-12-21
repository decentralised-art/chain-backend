#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void validateDependencies(const J& abi, const J& dependencies);
J registerDeployment(Context&, const std::string& owner, const J& abi, const J& dependencies, const J& block);
void removeDeployment(Context&, const std::string& owner, const std::string& txHash);
J versionAt(Context&, const std::string& target, const std::string& code, const J& block);
J graphStatus(Context&, const std::string& owner = {});
J syncGraph(Context&, int64_t tip, const std::string& owner = {});
} // namespace dcn::contracts
