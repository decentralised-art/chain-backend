#include <array>
#include <cstring>
#include <span>

#include "events_ingest.hpp"
#include "emitted_log_source.hpp"
#include "chain.hpp"
#include "parser.hpp"
#include "pt.hpp"
#include "registry_events.hpp"

namespace dcn::events
{
    namespace
    {
        std::optional<evmc::bytes32> readBytes32(const std::span<const std::uint8_t> data, const std::size_t offset)
        {
            if(offset > data.size() || data.size() - offset < 32) return std::nullopt;
            evmc::bytes32 value{};
            std::memcpy(value.bytes, data.data() + offset, 32);
            return value;
        }
    }

    std::string_view toString(const CursorKind kind)
    {
        switch(kind)
        {
        case CursorKind::LOCAL_SEQUENCE: return "local_sequence";
        case CursorKind::NEXT_BLOCK: return "next_block";
        }
        return "next_block";
    }

    std::optional<CursorKind> parseCursorKind(const std::string_view value)
    {
        if(value == "local_sequence") return CursorKind::LOCAL_SEQUENCE;
        if(value == "next_block") return CursorKind::NEXT_BLOCK;
        return std::nullopt;
    }

    PTEventDecoder::PTEventDecoder()
        : _published_topic(pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE))
    {
    }

    std::optional<DecodedEvent> PTEventDecoder::decode(const RawChainLog& log) const
    {
        if (!log.topics[0].has_value())
        {
            return std::nullopt;
        }

        std::vector<std::string> topics_hex;
        topics_hex.reserve(log.topics.size());
        for (const auto& topic : log.topics)
        {
            if (topic.has_value())
            {
                topics_hex.push_back(*topic);
            }
        }

        // EntityPublished: author indexed; kind, name, entity, content hash.
        const auto data = evmc::from_hex(log.data_hex);
        if(chain::normalizeHex(topics_hex.front()) != _published_topic || topics_hex.size() != 2u
           || !data || data->size() < 160u) return std::nullopt;
        const auto kind_id = chain::readUint32Word(data->data(),data->size(),0);
        const auto name_offset = chain::readWordAsSizeT(data->data(),data->size(),32);
        const auto entity = chain::readAddressWord(data->data(),data->size(),64);
        if(!kind_id || *kind_id > 2 || !name_offset || !entity || *entity == chain::Address{}) return std::nullopt;
        const auto name = chain::decodeAbiString(data->data(),data->size(),*name_offset);
        if(!name || !pt::isValidEntityName(*name)) return std::nullopt;
        const auto author_bytes = evmc::from_hex(topics_hex[1]);
        if(!author_bytes || author_bytes->size() != 32) return std::nullopt;
        const auto author = chain::readAddressWord(author_bytes->data(),32,0);
        const auto content = readBytes32(*data,96);
        if(!author || !content) return std::nullopt;
        const auto kind = static_cast<pt::EntityKind>(*kind_id);
        DecodedEvent decoded{.raw=log,
            .event_type=kind==pt::EntityKind::CONNECTOR ? EventType::CONNECTOR_ADDED
                : kind==pt::EntityKind::TRANSFORMATION ? EventType::TRANSFORMATION_ADDED : EventType::CONDITION_ADDED,
            .state=log.removed ? EventState::REMOVED : EventState::OBSERVED,
            .name=*name,.author=chain::addressToHex(*author),.entity_address=chain::addressToHex(*entity),
            .content_hash=chain::bytes32ToHex(*content),.entity_kind=kind};
        decoded.decoded_json=parse::dumpJsonLossy(json{{"name",decoded.name},{"author",decoded.author},{"content_hash",*decoded.content_hash}});
        return decoded;
    }
} // namespace dcn::events
