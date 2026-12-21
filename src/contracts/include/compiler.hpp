#pragma once
#include "common.hpp"
namespace dcn::contracts
{
inline const J compilers = J::array({"0.8.26", "0.8.28", "0.8.29", "0.8.30"});
J compileContract(const J&, const std::string& mode);
} // namespace dcn::contracts
