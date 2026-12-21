#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void attachRecovery(Context&, const std::string& journalPath, bool startup);
void reconcileRestore(Context&, const std::set<std::string>& pt, const J& ack);
} // namespace dcn::contracts
