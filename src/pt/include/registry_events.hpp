#pragma once

#include <string>
#include <string_view>

#include "entity.hpp"

namespace dcn::pt
{
    // Canonical ABI signature of the one event a PT registry proxy emits for entities. The single
    // definition every decoder, log filter and receipt check derives its topic from.
    constexpr std::string_view ENTITY_PUBLISHED_SIGNATURE =
        "EntityPublished(address,uint8,string,address,bytes32)";

    // ERC-1967 proxies emit this when their implementation changes.
    constexpr std::string_view PROXY_UPGRADED_SIGNATURE = "Upgraded(address)";

    // 0x-prefixed lowercase keccak256 of an event signature: the log's topic0.
    std::string eventTopic(std::string_view signature);
}
