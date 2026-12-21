#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void initLiveCalls(Context&);

// Operator-provided call frames anchored to local block and receipt identities.
// These reports do not establish independently verified execution evidence.
J liveCalls(Context&, const std::string& method, const J& request);
} // namespace dcn::contracts
