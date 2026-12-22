#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void attachRecovery(Context&, const std::string& journalPath, bool startup);
// Acknowledgement can only release the hold. Enabling relay requires a separate restart.
void reconcileRestore(Context&, const std::set<std::string>& pt, const J& ack, bool onDemand = false);
} // namespace dcn::contracts
