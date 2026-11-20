#include "origin_protocol.hpp"

#include <algorithm>
#include <format>

#include "address.hpp"
#include "condition.hpp"
#include "connector.hpp"
#include "publication.hpp"
#include "registry_events.hpp"
#include "transformation.hpp"

namespace dcn::pt
{
    namespace
    {
        // The "hypermusic.pt" protocol, version 1. Its registry publishes with
        // publishTransformation, publishCondition and publishConnector, announces with
        // TransformationAdded, ConditionAdded and ConnectorAdded, and deploys with the CREATE2
        // salt keccak256(abi.encode(registry, kind, keccak256(name), owner, contentHash, nonce)).
        // Its connectors resolve their dependencies in their constructor
        // (registry, contentHash, metadataHash).
        namespace hypermusic_pt_1
        {
            const std::string PUBLICATION_TUPLE =
                "(uint8,string,address,bytes32,bytes32,bytes32,bytes32,bytes32,uint256,uint256)";
            const std::string CONNECTOR_REGISTRATION_TUPLE =
                "(uint32,uint32[],string[],uint32[],uint32[],string[],string,int32[],"
                "uint32[],uint32[],uint32[],uint32[],string[],uint32[],int32[])";

            std::optional<AnnouncedEntity> announced(const std::string & data_hex, const std::vector<std::string> & topics)
            {
                if(topics.empty()) return std::nullopt;
                if(topics[0] == eventTopic(TRANSFORMATION_ADDED_SIGNATURE))
                {
                    const auto event = decodeTransformationAddedEvent(data_hex, topics);
                    if(event) return AnnouncedEntity{EntityKind::TRANSFORMATION, event->name, event->transformation_address};
                }
                else if(topics[0] == eventTopic(CONDITION_ADDED_SIGNATURE))
                {
                    const auto event = decodeConditionAddedEvent(data_hex, topics);
                    if(event) return AnnouncedEntity{EntityKind::CONDITION, event->name, event->condition_address};
                }
                else if(topics[0] == eventTopic(CONNECTOR_ADDED_SIGNATURE))
                {
                    const auto event = decodeConnectorAddedEvent(data_hex, topics);
                    if(event) return AnnouncedEntity{EntityKind::CONNECTOR, event->name, event->connector_address};
                }
                return std::nullopt;
            }

            std::optional<ConnectorRecord> connectorDefinition(const std::string & data_hex, const std::vector<std::string> & topics)
            {
                const auto event = decodeConnectorAddedEvent(data_hex, topics);
                if(!event) return std::nullopt;
                return buildConnectorRecordFromEvent(*event);
            }

            std::map<chain::Address, std::vector<std::uint8_t>> publishedCreationCodes(
                const std::span<const std::uint8_t> calldata,
                const chain::Address & registry)
            {
                const std::vector<std::vector<std::uint8_t>> selectors{
                    chain::constructSelector(std::format("publishTransformation(bytes,{},bytes)", PUBLICATION_TUPLE)),
                    chain::constructSelector(std::format("publishCondition(bytes,{},bytes)", PUBLICATION_TUPLE)),
                    chain::constructSelector(std::format("publishConnector(bytes,{},{},bytes)",
                        PUBLICATION_TUPLE, CONNECTOR_REGISTRATION_TUPLE))};

                std::map<chain::Address, std::vector<std::uint8_t>> codes;
                for(std::size_t offset = 0; offset + 4 <= calldata.size(); ++offset)
                {
                    const auto at = calldata.begin() + static_cast<std::ptrdiff_t>(offset);
                    if(std::none_of(selectors.begin(), selectors.end(),
                           [&](const auto & selector) { return std::equal(selector.begin(), selector.end(), at); }))
                    {
                        continue;
                    }

                    // The tuple is kind, name, owner, contentHash, metadataHash, creationCodeHash,
                    // runtimeCodeHash, registrationHash, nonce, deadline.
                    auto parts = decodePublishCallParts(calldata.subspan(offset));
                    if(!parts) continue;
                    const std::span<const std::uint8_t> tuple = parts->publication;
                    const auto kind = chain::readWordAsSizeT(tuple.data(), tuple.size(), 0);
                    const auto name_offset = chain::readWordAsSizeT(tuple.data(), tuple.size(), 32);
                    auto name = name_offset ? chain::decodeAbiString(tuple.data(), tuple.size(), *name_offset) : std::nullopt;
                    const auto owner = chain::readAddressWord(tuple.data(), tuple.size(), 2 * 32);
                    if(!kind || *kind > 2 || !name || !owner || tuple.size() < 9 * 32) continue;

                    Publication publication{.kind = static_cast<EntityKind>(*kind), .name = std::move(*name)};
                    std::copy_n(tuple.data() + 3 * 32, 32, publication.content_hash.bytes);
                    // The registry's publication nonce takes the place of the salt.
                    std::copy_n(tuple.data() + 8 * 32, 32, publication.salt.bytes);
                    const chain::Address address = predictEntityAddress(registry, publication, *owner, parts->creation_code);
                    codes.try_emplace(address, std::move(parts->creation_code));
                }
                return codes;
            }

            OriginProtocol protocol()
            {
                return OriginProtocol{
                    .protocol_name = "hypermusic.pt",
                    .protocol_version = 1,
                    .announcement_topics = {
                        eventTopic(TRANSFORMATION_ADDED_SIGNATURE),
                        eventTopic(CONDITION_ADDED_SIGNATURE),
                        eventTopic(CONNECTOR_ADDED_SIGNATURE)},
                    .announced = &announced,
                    .connectorDefinition = &connectorDefinition,
                    .publishedCreationCodes = &publishedCreationCodes,
                    .contains_signatures = {
                        "containsConnector(string)", "containsTransformation(string)", "containsCondition(string)"},
                    .address_signatures = {
                        "getConnector(string)", "getTransformation(string)", "getCondition(string)"},
                    .owner_signature = "getEntityOwner(uint8,string)",
                    // After PTEntityBase's _name, _contentHash and _metadataHash and ConnectorBase's _registry.
                    .connector_transformations_slot = 4,
                    .connector_registry_argument_from_end = 3 * 32};
            }
        }

        // The entity an EntityPublished log of this protocol announces.
        std::optional<AnnouncedEntity> published(const std::string & data_hex, const std::vector<std::string> & topics)
        {
            if(topics.empty() || topics[0] != eventTopic(ENTITY_PUBLISHED_SIGNATURE)) return std::nullopt;
            const auto bytes = evmc::from_hex(data_hex);
            if(!bytes) return std::nullopt;
            const auto kind = chain::readUint32Word(bytes->data(), bytes->size(), 0);
            const auto name_offset = chain::readWordAsSizeT(bytes->data(), bytes->size(), 32);
            const auto address = chain::readAddressWord(bytes->data(), bytes->size(), 64);
            auto name = name_offset ? chain::decodeAbiString(bytes->data(), bytes->size(), *name_offset) : std::nullopt;
            if(!kind || *kind > 2 || !address || !name) return std::nullopt;
            return AnnouncedEntity{static_cast<EntityKind>(*kind), std::move(*name), *address};
        }
    }

    std::string OriginProtocol::protocolId() const
    {
        return chain::bytes32ToHex(chain::keccakString(protocol_name));
    }

    std::string OriginProtocol::label() const
    {
        return std::format("{} {}", protocol_name, protocol_version);
    }

    std::span<const OriginProtocol> originProtocols()
    {
        static const std::vector<OriginProtocol> protocols{hypermusic_pt_1::protocol()};
        return protocols;
    }

    const OriginProtocol * findOriginProtocol(const std::string_view protocol_id, const std::uint64_t protocol_version)
    {
        const std::string id = chain::normalizeHex(std::string(protocol_id));
        for(const OriginProtocol & protocol : originProtocols())
        {
            if(protocol.protocolId() == id && protocol.protocol_version == protocol_version) return &protocol;
        }
        return nullptr;
    }

    const OriginProtocol * originProtocolAnnouncing(const std::string_view topic0)
    {
        const std::string topic = chain::normalizeHex(std::string(topic0));
        for(const OriginProtocol & protocol : originProtocols())
        {
            if(std::ranges::find(protocol.announcement_topics, topic) != protocol.announcement_topics.end()) return &protocol;
        }
        return nullptr;
    }

    std::vector<std::string> announcementTopics()
    {
        std::vector<std::string> topics{eventTopic(ENTITY_PUBLISHED_SIGNATURE)};
        for(const OriginProtocol & protocol : originProtocols())
        {
            for(const std::string & topic : protocol.announcement_topics)
            {
                if(std::ranges::find(topics, topic) == topics.end()) topics.push_back(topic);
            }
        }
        return topics;
    }

    std::optional<AnnouncedEntity> decodeAnnouncement(const std::string & data_hex, const std::vector<std::string> & topics)
    {
        if(auto entity = published(data_hex, topics)) return entity;
        if(topics.empty()) return std::nullopt;
        const OriginProtocol * protocol = originProtocolAnnouncing(topics[0]);
        return protocol ? protocol->announced(data_hex, topics) : std::nullopt;
    }
}
