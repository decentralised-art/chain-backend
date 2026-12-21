#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void assertProfile(Context&);
J historyStatus(Context&);

// Decode a stack-enabled EVM structLog stream. The verifier also requires
// program counters for all entries, including the first step of each child.
J decodeTrace(const J& trace, const J& transaction);
} // namespace dcn::contracts
