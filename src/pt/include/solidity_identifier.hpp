#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace dcn::pt
{
    bool isValidSolidityIdentifier(std::string_view value);
}
