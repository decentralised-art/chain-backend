#include "particles.hpp"

#include <format>
#include "chain.hpp"

namespace dcn::parse
{
    template<>
    Result<json> parseToJson(std::vector<Particles> particles, use_json_t) 
    {
        json arr = json::array();

        for (const auto& particle : particles) {
            json obj;
            obj["path"] = particle.path();
            obj["data"] = particle.data();
            arr.push_back(obj);
        }

        return arr;
    }

    template<>
    Result<std::vector<Particles>> parseFromJson(json json_val, use_json_t) 
    {
        if (!json_val.is_array())
            return std::unexpected(ParseError{ParseError::Kind::TYPE_MISMATCH, "Invalid JSON object"});

        std::vector<Particles> result;

        for (const auto& item : json_val) {
            if (!item.contains("path") || !item.contains("data"))
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "path or data not found"});

            Particles particles;
            particles.set_path(item["path"].get<std::string>());

            for (const auto& val : item["data"]) {
                particles.add_data(val.get<std::uint32_t>());
            }

            result.push_back(std::move(particles));
        }

        return result;
    }
}

namespace dcn::pt
{
    parse::Result<std::vector<Particles>> decodeParticles(const std::vector<std::uint8_t> & output)
    {
        const auto malformed = [](const std::string_view what)
        {
            return std::unexpected(parse::ParseError{parse::ParseError::Kind::INVALID_VALUE, std::format("malformed {}", what)});
        };

        // (uint32[][] particles, string[] paths): two head words, each the offset of its array.
        const std::uint8_t * data = output.data();
        const std::size_t size = output.size();
        const auto paths_offset = chain::readWordAsSizeT(data, size, 32);
        const auto path_list = paths_offset ? chain::decodeAbiStringArray(data, size, *paths_offset) : std::nullopt;
        if(!path_list) return malformed("scalar paths");

        // uint32[][]: a head word per scalar, each the offset of its array from the first head.
        const auto array_offset = chain::readWordAsSizeT(data, size, 0);
        const auto count = array_offset ? chain::readWordAsSizeT(data, size, *array_offset) : std::nullopt;
        if(!count) return malformed("particle values");
        const std::size_t heads = *array_offset + 32;
        if(*count != path_list->size() || *count > (size - heads) / 32) return malformed("particle values");

        std::vector<Particles> result;
        result.reserve(*count);
        for(std::size_t i = 0; i < *count; ++i)
        {
            const auto element_offset = chain::readWordAsSizeT(data, size, heads + i * 32);
            if(!element_offset || *element_offset > size - heads) return malformed("particle values");
            const auto scalar_values = chain::decodeAbiUint32Array(data, size, heads + *element_offset);
            if(!scalar_values) return malformed("particle values");

            Particles particles;
            particles.set_path((*path_list)[i]);
            for(const std::uint32_t value : *scalar_values)
            {
                particles.add_data(value);
            }
            result.push_back(std::move(particles));
        }
        return result;
    }
}
