#pragma once

#include "common.hpp"

namespace dcn::contracts
{
// The projection lives on a separate SQLite handle. Only syncEventIndex uses RPC.
void initEventIndex(Context& c);
J syncEventIndex(Context& c, int64_t maxBlocks, int64_t keepBlocks);
J readEventIndex(Context& c, const std::string& path, const J& params);
} // namespace dcn::contracts
