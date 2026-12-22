#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void initDemand(Context&);
std::string demandEvidenceId(int64_t chain, const J& frame);
J demandRelations(Context&, const std::string& root, const J& request, bool graph);
std::string demandKey(Context&, const J& request);
using TraceObservation = std::function<void(const std::string& method, const std::string& failure)>;
J demandIndex(Context&, const std::string& method, const J& request, int maxScopes, const TraceObservation& = {});
J demandReadiness(Context&, int64_t height, bool fixedSample);
J demandStats(Context&);
} // namespace dcn::contracts
