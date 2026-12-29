#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

#include "chain.hpp"
#include "connector.pb.h"
#include "entity.hpp"

namespace dcn::pt
{
    /// What a sender publishes; the registry makes the sender the author. The registry deploys
    /// the entity with CREATE2 and refuses to register it unless its PT identity agrees with
    /// these fields. A name is published once.
    struct Publication
    {
        EntityKind kind = EntityKind::TRANSFORMATION;
        std::string name;
        evmc::bytes32 content_hash{};
    };

    /// Minimal ABI writer covering the publication calldata shapes. Only the types the
    /// registry factory takes are supported.
    namespace abi
    {
        /// One encoded argument: a static 32-byte word, or a dynamic tail blob that the
        /// enclosing tuple replaces with an offset word.
        struct Component
        {
            bool dynamic = false;
            std::vector<std::uint8_t> data;
        };

        Component staticWord(std::vector<std::uint8_t> word);
        Component uintComponent(std::uint64_t value);
        Component addressComponent(const chain::Address & value);
        Component bytes32Component(const evmc::bytes32 & value);
        Component bytesComponent(std::span<const std::uint8_t> value);
        Component stringComponent(const std::string & value);
        Component uint32ArrayComponent(const std::vector<std::uint32_t> & values);
        Component int32ArrayComponent(const std::vector<std::int32_t> & values);
        Component stringArrayComponent(const std::vector<std::string> & values);
        Component arrayComponent(const std::vector<Component> & values);

        /// head-then-tail encoding; dynamic components contribute an offset word measured
        /// from the start of the encoding.
        std::vector<std::uint8_t> encodeTuple(const std::vector<Component> & components);
    }

    /// Content hash bound into a publication: keccak256 of the exact artifact bytes.
    evmc::bytes32 computeContentHash(const std::string & artifact_bytes);

    /// The registry's key of a name, keccak256(abi.encode(kind, keccak256(name))), which is also
    /// the CREATE2 salt of the entity published under it.
    evmc::bytes32 entityKey(EntityKind kind, const std::string & name);

    /// CREATE2 address a registry deploys the entity published under `kind` and `name` to.
    chain::Address predictEntityAddress(
        const chain::Address & registry_address,
        EntityKind kind,
        const std::string & name,
        std::span<const std::uint8_t> creation_code);

    std::vector<std::uint8_t> encodePublishCall(
        std::span<const std::uint8_t> creation_code,
        const Publication & publication);

    /// RegistryBase.publishConnector(publication, definition, dependencyNames).
    std::vector<std::uint8_t> encodePublishConnectorCall(
        const Publication & publication,
        std::span<const std::uint8_t> definition,
        const std::vector<std::string> & dependency_names);

    /// ConnectorBase.build(registry, author, name, contentHash, definition, dependencyNames):
    /// the clone args the registry would deploy, which decodeConnectorBuildResult reads back.
    /// A zero registry rebuilds published immutable pins without consulting name resolution.
    std::vector<std::uint8_t> encodeConnectorBuildCall(
        const chain::Address & registry,
        const chain::Address & author,
        const Publication & publication,
        std::span<const std::uint8_t> definition,
        const std::vector<std::string> & dependency_names);

    /// The clone args in what `build` returns; nullopt when `output` is not an ABI-encoded `bytes`.
    std::optional<std::vector<std::uint8_t>> decodeConnectorBuildResult(std::span<const std::uint8_t> output);

    /// Creation code of an EIP-1167 clone of `implementation` with immutable `args` appended, as
    /// OpenZeppelin Clones deploys it. Its CREATE2 address is predictEntityAddress of this code.
    std::vector<std::uint8_t> connectorCloneCode(const chain::Address & implementation, std::span<const std::uint8_t> args);

    /// Bytes of a connector clone's runtime before its args, and bytes of the args header
    /// (ConnectorBase documents the layout).
    constexpr std::size_t CLONE_PREFIX = 45;
    constexpr std::size_t CLONE_HEADER = 65;
    /// Bytes of a clone's creation code before its runtime.
    constexpr std::size_t CLONE_CREATION_PREFIX = 10;
    /// Where the implementation address starts in a clone's runtime.
    constexpr std::size_t CLONE_IMPLEMENTATION_AT = 10;
    /// Fields of the args header, at these offsets into the args.
    constexpr std::size_t CLONE_AUTHOR_AT = 32;
    constexpr std::size_t CLONE_DIM_COUNT_AT = 62;
    constexpr std::size_t CLONE_NAME_LENGTH_AT = 63;
    /// EIP-170's limit on runtime code, and so the most args a clone can carry
    /// (ConnectorBase.MAX_ARGS).
    constexpr std::size_t MAX_RUNTIME_CODE = 24576;
    constexpr std::size_t MAX_CLONE_ARGS = MAX_RUNTIME_CODE - CLONE_PREFIX;

    /// Address fields of a canonical connector clone's runtime code.
    struct ConnectorClone
    {
        chain::Address implementation{};
        std::size_t dependencies_offset = 0;
        std::vector<std::pair<EntityKind, chain::Address>> dependencies;
    };
    std::optional<ConnectorClone> decodeConnectorClone(std::span<const std::uint8_t> runtime);

    /// The version every entity's identity() and the registry's protocolVersion() report
    /// (PTEntity.PT_ENTITY_VERSION).
    constexpr std::uint64_t PT_ENTITY_VERSION = 1;

    /// The content hash in what an entity's `identity()` returns, abi.encode(kind, version, name,
    /// contentHash). Nullopt unless the output decodes as one, of `kind` and `name` at
    /// PT_ENTITY_VERSION.
    std::optional<evmc::bytes32> decodeIdentityContentHash(
        std::span<const std::uint8_t> output, EntityKind kind, std::string_view name);

    /// Recovers the signer of a 65-byte `r || s || v` secp256k1 signature over `digest`.
    /// High-s signatures are rejected.
    std::optional<chain::Address> recoverSigner(
        const evmc::bytes32 & digest,
        std::span<const std::uint8_t> signature);
}
