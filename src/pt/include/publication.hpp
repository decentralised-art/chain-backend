#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "chain.hpp"
#include "connector.pb.h"
#include "entity.hpp"

namespace dcn::pt
{
    /// What a sender publishes; the registry makes the sender the owner. The registry deploys
    /// the entity with CREATE2 and refuses to register it unless its PT identity agrees with
    /// these fields. `salt` (a uint256) only makes the address unique.
    struct Publication
    {
        EntityKind kind = EntityKind::TRANSFORMATION;
        std::string name;
        evmc::bytes32 content_hash{};
        evmc::bytes32 metadata_hash{};
        evmc::bytes32 salt{};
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

    /// Metadata hash bound into a publication: keccak256 of canonical metadata JSON.
    evmc::bytes32 computeMetadataHash(EntityKind kind, const std::string & name);

    /// CREATE2 address a registry deploys `publication`, sent by `owner`, to:
    /// salt = keccak256(abi.encode(registry, kind, keccak256(name), owner, contentHash, salt)).
    chain::Address predictEntityAddress(
        const chain::Address & registry_address,
        const Publication & publication,
        const chain::Address & owner,
        std::span<const std::uint8_t> creation_code);

    std::vector<std::uint8_t> encodePublishCall(
        std::span<const std::uint8_t> creation_code,
        const Publication & publication);

    /// The Publication a `publish` call carries. Nullopt when the calldata is not a publish
    /// call or its publication tuple is malformed. The creation code is not decoded.
    std::optional<Publication> decodePublishCall(std::span<const std::uint8_t> calldata);

    /// The parts of a call `function(bytes creationCode, <tuple> publication, ...)`: the
    /// creation code, and the encoding of the publication tuple. Nullopt when `call` does not
    /// decode as one or carries no creation code.
    struct PublishCallParts
    {
        std::vector<std::uint8_t> creation_code;
        std::span<const std::uint8_t> publication;
    };
    std::optional<PublishCallParts> decodePublishCallParts(std::span<const std::uint8_t> call);

    /// Recovers the signer of a 65-byte `r || s || v` secp256k1 signature over `digest`.
    /// High-s signatures are rejected.
    std::optional<chain::Address> recoverSigner(
        const evmc::bytes32 & digest,
        std::span<const std::uint8_t> signature);
}