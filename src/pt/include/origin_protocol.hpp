#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "chain.hpp"
#include "connector.pb.h"
#include "entity.hpp"

namespace dcn::pt
{
    /// A dependency a connector resolved by name when it was constructed and has called at
    /// `address` ever since, whatever the name resolves to later.
    struct DependencyPin
    {
        EntityKind kind = EntityKind::TRANSFORMATION;
        std::string name{};
        chain::Address address{};
    };

    /// An entity a registry log announces as published.
    struct AnnouncedEntity
    {
        EntityKind kind = EntityKind::TRANSFORMATION;
        std::string name{};
        chain::Address address{};
    };

    /// How the backend reads the entities a registry of another PT protocol deployed, so the
    /// registry of this protocol can import them (RegistryBase.importEntities) and simulation
    /// can replay them. A deployed protocol never changes, so neither does its entry; the
    /// backend imports only from the protocols listed by originProtocols().
    struct OriginProtocol
    {
        // protocolId() of the protocol's registry is keccak256 of this name.
        std::string_view protocol_name;
        std::uint64_t protocol_version = 0;

        // topic0 of the logs the registry announces a published entity with, and the entity
        // such a log announces (nullopt for any other log).
        std::vector<std::string> announcement_topics;
        std::optional<AnnouncedEntity> (*announced)(const std::string & data_hex, const std::vector<std::string> & topics) = nullptr;

        // A connector's definition, from the log that announced it.
        std::optional<ConnectorRecord> (*connectorDefinition)(const std::string & data_hex, const std::vector<std::string> & topics) = nullptr;

        // The creation code of every publish call found anywhere in `calldata`, keyed by the
        // address `registry` deploys it to with CREATE2: the transaction's own calldata when it
        // called the registry directly, or the inner calls a relay (a multisig, a smart account,
        // a multicall) embeds verbatim. The CREATE2 address binds the creation code, so the code
        // found for an entity's address is the code it was deployed from, whether or not that
        // copy of the call is the one that executed. Empty when no publish call is present, e.g.
        // a relay that builds the call on chain.
        std::map<chain::Address, std::vector<std::uint8_t>> (*publishedCreationCodes)(
            std::span<const std::uint8_t> calldata, const chain::Address & registry) = nullptr;

        // The registry's lookups of a name, by EntityKind ordinal, each `<function>(string)`:
        // whether it holds the name, and the entity it maps the name to. A connector's
        // constructor resolves its dependencies with these same calls on its registry argument.
        std::array<std::string_view, 3> contains_signatures{};
        std::array<std::string_view, 3> address_signatures{};
        // The owner of an entry, `<function>(uint8 kind, string name)`.
        std::string_view owner_signature;

        // Storage slot of a connector's `ITransformation[][]` array, one dimension per element
        // and one address per slot: the transformations its constructor resolved.
        std::uint64_t connector_transformations_slot = 0;
        // A connector's creation code ends with its constructor arguments; the registry
        // argument starts this many bytes before the end.
        std::size_t connector_registry_argument_from_end = 0;

        // 0x-prefixed keccak256(protocol_name).
        std::string protocolId() const;
        // "<protocol_name> <protocol_version>", for messages.
        std::string label() const;
    };

    /// Every protocol the backend can import entities from.
    std::span<const OriginProtocol> originProtocols();

    /// The origin protocol with this identity; nullptr when the backend cannot import from it.
    const OriginProtocol * findOriginProtocol(std::string_view protocol_id, std::uint64_t protocol_version);

    /// The origin protocol whose registry announces entities with logs of `topic0`.
    const OriginProtocol * originProtocolAnnouncing(std::string_view topic0);

    /// topic0 of every log a known registry announces a published entity with: this
    /// protocol's EntityPublished and every origin protocol's announcements.
    std::vector<std::string> announcementTopics();

    /// The entity such a log announces; nullopt for any other log.
    std::optional<AnnouncedEntity> decodeAnnouncement(const std::string & data_hex, const std::vector<std::string> & topics);
}
