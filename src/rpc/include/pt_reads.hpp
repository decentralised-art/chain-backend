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
        std::string author;
        std::string content_hash;
    };

    asio::awaitable<std::expected<std::optional<RegistryEntry>,RpcError>> readRegistryEntry(
        const EthClient & client, std::string_view registry, pt::EntityKind kind, std::string_view name,
        std::string block_hash = {});

    /// Compares executable graphs, allowing connector authors and pinned addresses to differ.
    /// Every implementation and every transitive dependency must execute the expected code.
    /// fetched_code is shared only by verifications at the same pinned block in one request.
    asio::awaitable<std::expected<bool, RpcError>> verifyEntityCode(
        const EthClient & client, pt::EntityKind kind, const chain::Address & target,
        const chain::Address & expected, const std::map<chain::Address, std::vector<std::uint8_t>> & code,
        const std::string & block_hash, std::map<chain::Address, std::vector<std::uint8_t>> & fetched_code);
    // PT protocol reads over eth_call against a registry or runner proxy.

    struct PtIdentity
    {
        std::string protocol_id;
        std::uint64_t protocol_version = 0;
    };

    // keccak256("decentralised.art.pt"), as declared by RegistryBase and Runner.
    std::string ptProtocolId();
    constexpr std::uint64_t PT_PROTOCOL_VERSION = pt::PT_ENTITY_VERSION;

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

    // The registry's connectorImplementation() runs `expected_runtime`, the ConnectorBase this server
    // compiled; chain connectors are verified and published against it. Returns a human-readable
    // reason, with both code hashes, on rejection.
    asio::awaitable<std::expected<void, std::string>> verifyConnectorImplementation(
        const EthClient & client,
        std::string_view registry_address,
        const std::vector<std::uint8_t> & expected_runtime);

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

    // Whether `resolve(kind, name)` names an entity; PT keeps a separate name space per
    // entity kind.
    asio::awaitable<std::expected<bool, RpcError>> registryContainsEntity(
        const EthClient & client,
        std::string_view registry_address,
        pt::EntityKind kind,
        std::string_view name,
        std::string_view tag = BLOCK_TAG_LATEST);
}
