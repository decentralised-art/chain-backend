#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void initDemand(Context&);
J demandIndex(Context&, const std::string& method, const J& request, int maxScopes);
J demandStats(Context&);
} // namespace dcn::contracts
