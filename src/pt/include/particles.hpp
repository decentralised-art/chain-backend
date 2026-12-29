#pragma once
#include <string>
#include <vector>

#include "particles.pb.h"

#include "parser.hpp"

namespace dcn::parse
{
    /**
     * @brief Converts a Particles object to a JSON object using JSON.
     * @param particles The Particles object to convert.
     */
    template<>
    Result<json> parseToJson(std::vector<Particles> particles, use_json_t);

    /**
     * @brief Parses a JSON string to a Particles object using JSON.
     * @param json The JSON string to parse.
     */
    template<>
    Result<std::vector<Particles>> parseFromJson(json json, use_json_t);
}

namespace dcn::pt
{
    /// The particles of every scalar from what Runner.genWithPaths returns: `uint32[][]`, one
    /// array per scalar, and `string[]`, the path of each scalar in the same order. The output
    /// comes from a node, so every offset and length is checked; the counts must agree.
    parse::Result<std::vector<Particles>> decodeParticles(const std::vector<std::uint8_t> & output);
}
