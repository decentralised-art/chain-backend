#pragma once
#include "server.hpp"

namespace dcn::contracts
{
bool enabled();
void mount(server::Server&, uint64_t chainId, unsigned port);
} // namespace dcn::contracts
