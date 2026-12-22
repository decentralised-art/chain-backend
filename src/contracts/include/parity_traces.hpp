#pragma once

#include "common.hpp"

namespace dcn::contracts
{
// The caller pins a confirmed block with number, hash and transaction hashes.
J fetchTraces(
    Context& c, const std::string& method, const J& block, const std::string& address, const std::string& direction,
    bool comparePayload = false);

// Sparse address matches. Verify each returned height, hash and transaction against
// the canonical chain before publishing. No header RPCs are issued by this function.
J fetchTraceRange(Context& c, int64_t first, int64_t last, const std::string& account, const std::string& direction,
                  bool comparePayload = false);
// Check one trace_filter result against a transaction already verified by trace_block.
void probeTraceFilter(Context&, const J& block, const J& frames);
} // namespace dcn::contracts
