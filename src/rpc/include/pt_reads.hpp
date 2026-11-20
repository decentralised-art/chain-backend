#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <asio.hpp>

#include "eth_client.hpp"
#include "origin_protocol.hpp"
#include "publication.hpp"

namespace dcn::pt
{
    enum class EntityKind : std::uint8_t;
}

namespace dcn::rpc
{
    struct RegistryEntry
    {
        std::string entity_address;
        std::string owner;
        std::string content_hash;
    };

    asio::awaitable<std::expected<std::optional<RegistryEntry>,RpcError>> readRegistryEntry(
        const EthClient & client, std::string_view registry, pt::EntityKind kind, std::string_view name);
    // PT protocol reads over eth_call against a registry or runner proxy.

    // The creation code of every publish call of `protocol` in the calldata of `tx_hash`,
    // which emitted its registry events in the block with `block_hash`, keyed by the address
    // `registry` deployed it to (see pt::OriginProtocol::publishedCreationCodes). Empty when
    // the calldata holds none (a relay that builds the call on chain). An unknown
    // transaction, or one mined in another block, is an error: the event names it.
    asio::awaitable<std::expected<std::map<chain::Address, std::vector<std::uint8_t>>, RpcError>> readPublishedCreationCodes(
        const EthClient & client,
        const pt::OriginProtocol & protocol,
        std::string_view tx_hash,
        std::string_view block_hash,
        const chain::Address & registry);

    // The registry log that published `kind` `name` at `entity_address`, no later than
    // `latest_block`: a log any known protocol announces a publication with (see
    // pt::decodeAnnouncement). The entity's code first appears in the block it was published
    // in, which a binary search over historical eth_getCode finds; that block's logs then name
    // the publication. Needs a node serving historical state. nullopt when no such
    // publication is found.
    struct PublicationLocation
    {
        std::string tx_hash;
        std::string block_hash;
        std::int64_t block_number = 0;
        std::int64_t log_index = 0;
        std::string data_hex;
        std::vector<std::string> topics;
    };
    asio::awaitable<std::expected<std::optional<PublicationLocation>, RpcError>> findEntityPublication(
        const EthClient & client,
        std::string_view registry_address,
        pt::EntityKind kind,
        std::string_view name,
        const chain::Address & entity_address,
        std::int64_t latest_block);

    // The origin protocol of the registry at `registry`, from its protocolId() and
    // protocolVersion(). An error names a registry that cannot be read or whose protocol the
    // backend cannot import from.
    asio::awaitable<std::expected<const pt::OriginProtocol *, std::string>> identifyOriginProtocol(
        const EthClient & client,
        std::string_view registry);

    // An entity's publication, recovered from the registry `origin` of `protocol` that
    // deployed it: the log that announced it; the creation code its transaction carried,
    // proven by its CREATE2 address (nullopt when the transaction carries no publish call, as
    // with a relay that builds the call on chain); and its runtime code at `latest_block`.
    struct OriginPublication
    {
        PublicationLocation location;
        std::optional<std::vector<std::uint8_t>> creation_code;
        std::vector<std::uint8_t> runtime_code;
    };
    // nullopt when no publication of `entity` is found (see findEntityPublication).
    asio::awaitable<std::expected<std::optional<OriginPublication>, RpcError>> recoverOriginPublication(
        const EthClient & client,
        const pt::OriginProtocol & protocol,
        const chain::Address & origin,
        pt::EntityKind kind,
        std::string_view name,
        const chain::Address & entity,
        std::int64_t latest_block);

    // The dependencies the connector at `connector`, deployed by a registry of `protocol`,
    // resolved in its constructor, for every dependency name of `definition`: composites,
    // bindings and the condition from its getComposite, getBindingComposite and getCondition,
    // transformations from its `ITransformation[][]` storage array. Read at `block`; the
    // connector never changes them after construction.
    asio::awaitable<std::expected<std::vector<pt::DependencyPin>, RpcError>> readConnectorPins(
        const EthClient & client,
        const pt::OriginProtocol & protocol,
        const chain::Address & connector,
        const Connector & definition,
        std::int64_t block);

    struct PtIdentity
    {
        std::string protocol_id;
        std::uint64_t protocol_version = 0;
    };

    // keccak256("decentralised.art.pt"), as declared by RegistryBase and Runner.
    std::string ptProtocolId();
    constexpr std::uint64_t PT_PROTOCOL_VERSION = 3;

    asio::awaitable<std::expected<PtIdentity, RpcError>> readPtIdentity(
        const EthClient & client,
        std::string_view contract_address);

    // Positively identifies a configured proxy address as a compatible PT registry:
    // chain id, deployed code, protocol id and protocol version must all agree.
    // Returns a human-readable reason on rejection.
    asio::awaitable<std::expected<PtIdentity, std::string>> verifyPtRegistry(
        const EthClient & client,
        std::uint64_t expected_chain_id,
        std::string_view registry_address);

    // Positively identifies a configured runner proxy by its PT protocol identity and
    // version. A runner serves any registry passed to Runner.gen, so it carries no link to
    // check. Returns a human-readable reason on rejection.
    asio::awaitable<std::expected<void, std::string>> verifyPtRunner(
        const EthClient & client,
        std::string_view runner_address);

    // OwnableBase `getOwner()` of the registry or runner proxy.
    asio::awaitable<std::expected<std::string, RpcError>> readOwner(
        const EthClient & client,
        std::string_view contract_address);

    // `contains{Connector,Transformation,Condition}(name)`; PT keeps a separate name
    // space per entity kind.
    asio::awaitable<std::expected<bool, RpcError>> registryContainsEntity(
        const EthClient & client,
        std::string_view registry_address,
        pt::EntityKind kind,
        std::string_view name,
        std::string_view tag = BLOCK_TAG_LATEST);

    // `getEntityContentHash(kind, name)`; the zero hash when the name is not registered.
    asio::awaitable<std::expected<std::string, RpcError>> readEntityContentHash(
        const EthClient & client,
        std::string_view registry_address,
        pt::EntityKind kind,
        std::string_view name);

    // `getEntityOwner(kind, name)`; the zero address when the name is not registered.
    asio::awaitable<std::expected<std::string, RpcError>> readEntityOwner(
        const EthClient & client,
        std::string_view registry_address,
        pt::EntityKind kind,
        std::string_view name);

    // `get{Connector,Transformation,Condition}(name)`; reverts when the name is missing.
    asio::awaitable<std::expected<std::string, RpcError>> readEntityAddress(
        const EthClient & client,
        std::string_view registry_address,
        pt::EntityKind kind,
        std::string_view name);

    // The entry the registry `registry` of `protocol` holds for `kind` `name` at `tag`: its
    // entity and owner. nullopt when it does not hold the name.
    struct OriginEntry
    {
        std::string entity_address;
        std::string owner;
    };
    asio::awaitable<std::expected<std::optional<OriginEntry>, RpcError>> readOriginEntry(
        const EthClient & client,
        const pt::OriginProtocol & protocol,
        std::string_view registry,
        pt::EntityKind kind,
        std::string_view name,
        std::string_view tag);
}
