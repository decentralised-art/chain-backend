#include "registry_events.hpp"

#include "chain.hpp"

namespace dcn::pt
{
    std::string eventTopic(const std::string_view signature)
    {
        return chain::bytes32ToHex(chain::constructEventTopic(std::string(signature)));
    }
}
