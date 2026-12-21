#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void validateAbi(const J& abi);
std::string abiSignature(const J& fragment);
std::string abiSelector(const J& fragment);
J abiEncode(const J& abi, const std::string& method, const J& args, bool hasValue = false, bool deploy = false);
J abiDecode(const J& params, const std::string& raw);
J abiEvent(const J& fragment, const J& topics, const std::string& raw);
} // namespace dcn::contracts
