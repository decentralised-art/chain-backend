#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <tuple>
#include <utility>

#include <nlohmann/json.hpp>
#include <secp256k1.h>
#include <secp256k1_recovery.h>

#include "address.hpp"
#include "crypto.hpp"
#include "parser.hpp"

#include "publication.hpp"

namespace dcn::pt::abi
{
    namespace
    {
        constexpr std::size_t WORD = 32;

        std::vector<std::uint8_t> zeroWord()
        {
            return std::vector<std::uint8_t>(WORD, 0);
        }

        std::vector<std::uint8_t> uintWord(const std::uint64_t value)
        {
            std::vector<std::uint8_t> word = zeroWord();
            for(std::size_t i = 0; i < 8; ++i)
            {
                word[WORD - 1 - i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
            }
            return word;
        }

        std::vector<std::uint8_t> int32Word(const std::int32_t value)
        {
            // Two's-complement sign extension to 32 bytes.
            const std::uint8_t fill = (value < 0) ? 0xFFu : 0x00u;
            std::vector<std::uint8_t> word(WORD, fill);
            const std::uint32_t bits = static_cast<std::uint32_t>(value);
            for(std::size_t i = 0; i < 4; ++i)
            {
                word[WORD - 1 - i] = static_cast<std::uint8_t>((bits >> (8 * i)) & 0xFFu);
            }
            return word;
        }

        void appendPadded(std::vector<std::uint8_t> & out, std::span<const std::uint8_t> bytes)
        {
            out.insert(out.end(), bytes.begin(), bytes.end());
            const std::size_t padding = (WORD - (bytes.size() % WORD)) % WORD;
            out.insert(out.end(), padding, 0);
        }
    }

    Component staticWord(std::vector<std::uint8_t> word)
    {
        return Component{.dynamic = false, .data = std::move(word)};
    }

    Component uintComponent(const std::uint64_t value)
    {
        return staticWord(uintWord(value));
    }

    Component addressComponent(const chain::Address & value)
    {
        std::vector<std::uint8_t> word = zeroWord();
        std::memcpy(word.data() + 12, value.bytes, 20);
        return staticWord(std::move(word));
    }

    Component bytes32Component(const evmc::bytes32 & value)
    {
        std::vector<std::uint8_t> word(value.bytes, value.bytes + WORD);
        return staticWord(std::move(word));
    }

    Component bytesComponent(std::span<const std::uint8_t> value)
    {
        std::vector<std::uint8_t> out = uintWord(value.size());
        appendPadded(out, value);
        return Component{.dynamic = true, .data = std::move(out)};
    }

    Component stringComponent(const std::string & value)
    {
        return bytesComponent(std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t *>(value.data()), value.size()));
    }

    Component uint32ArrayComponent(const std::vector<std::uint32_t> & values)
    {
        std::vector<std::uint8_t> out = uintWord(values.size());
        for(const std::uint32_t value : values)
        {
            const std::vector<std::uint8_t> word = uintWord(value);
            out.insert(out.end(), word.begin(), word.end());
        }
        return Component{.dynamic = true, .data = std::move(out)};
    }

    Component int32ArrayComponent(const std::vector<std::int32_t> & values)
    {
        std::vector<std::uint8_t> out = uintWord(values.size());
        for(const std::int32_t value : values)
        {
            const std::vector<std::uint8_t> word = int32Word(value);
            out.insert(out.end(), word.begin(), word.end());
        }
        return Component{.dynamic = true, .data = std::move(out)};
    }

    Component stringArrayComponent(const std::vector<std::string> & values)
    {
        std::vector<Component> elements;
        elements.reserve(values.size());
        for(const std::string & value : values)
        {
            elements.push_back(stringComponent(value));
        }

        return arrayComponent(elements);
    }

    Component arrayComponent(const std::vector<Component> & values)
    {
        std::vector<std::uint8_t> out = uintWord(values.size());
        const std::vector<std::uint8_t> body = encodeTuple(values);
        out.insert(out.end(), body.begin(), body.end());
        return Component{.dynamic = true, .data = std::move(out)};
    }

    std::vector<std::uint8_t> encodeTuple(const std::vector<Component> & components)
    {
        const std::size_t tail_offset = components.size() * WORD;

        std::vector<std::uint8_t> head;
        std::vector<std::uint8_t> tail;
        head.reserve(tail_offset);

        for(const Component & component : components)
        {
            if(!component.dynamic)
            {
                head.insert(head.end(), component.data.begin(), component.data.end());
                continue;
            }

            const std::vector<std::uint8_t> offset = uintWord(tail_offset + tail.size());
            head.insert(head.end(), offset.begin(), offset.end());
            tail.insert(tail.end(), component.data.begin(), component.data.end());
        }

        head.insert(head.end(), tail.begin(), tail.end());
        return head;
    }
}

namespace dcn::pt
{
    namespace
    {
        const std::string PUBLICATION_TUPLE = "(uint8,string,bytes32,bytes32,uint256)";

        abi::Component publicationComponent(const Publication & publication)
        {
            const std::vector<abi::Component> fields{
                abi::uintComponent(static_cast<std::uint64_t>(publication.kind)),
                abi::stringComponent(publication.name),
                abi::bytes32Component(publication.content_hash),
                abi::bytes32Component(publication.metadata_hash),
                abi::bytes32Component(publication.salt)
            };

            // The tuple holds a string, so it encodes as a dynamic component.
            return abi::Component{.dynamic = true, .data = abi::encodeTuple(fields)};
        }

        std::string publishSignature()
        {
            return std::format("publish(bytes,{})", PUBLICATION_TUPLE);
        }

        std::vector<std::uint8_t> encodeCall(
            const std::string & signature,
            const std::vector<abi::Component> & arguments)
        {
            std::vector<std::uint8_t> out = chain::constructSelector(signature);
            const std::vector<std::uint8_t> body = abi::encodeTuple(arguments);
            out.insert(out.end(), body.begin(), body.end());
            return out;
        }

        std::optional<evmc::bytes32> tupleWord(const std::span<const std::uint8_t> tuple, const std::size_t index)
        {
            if(tuple.size() < (index + 1) * 32) return std::nullopt;
            evmc::bytes32 out{};
            std::copy_n(tuple.data() + index * 32, 32, out.bytes);
            return out;
        }

        std::optional<EntityKind> tupleKind(const std::span<const std::uint8_t> tuple)
        {
            const auto encoded = chain::readWordAsSizeT(tuple.data(), tuple.size(), 0);
            if(!encoded || *encoded > 2) return std::nullopt;
            return static_cast<EntityKind>(*encoded);
        }

        std::optional<std::string> tupleName(const std::span<const std::uint8_t> tuple)
        {
            const auto offset = chain::readWordAsSizeT(tuple.data(), tuple.size(), 32);
            if(!offset) return std::nullopt;
            return chain::decodeAbiString(tuple.data(), tuple.size(), *offset);
        }

    }

    evmc::bytes32 computeContentHash(const std::string & artifact_bytes)
    {
        return chain::keccakString(artifact_bytes);
    }

    evmc::bytes32 computeMetadataHash(const EntityKind kind, const std::string & name)
    {
        const std::string canonical = parse::dumpJsonLossy(nlohmann::json{
            {"entity_type", std::string(entityKindName(kind))},
            {"name", name},
            {"schema_version", 1}
        });
        return chain::keccakString(canonical);
    }

    chain::Address predictEntityAddress(
        const chain::Address & registry_address,
        const Publication & publication,
        const chain::Address & owner,
        const std::span<const std::uint8_t> creation_code)
    {
        const std::vector<std::uint8_t> salt_preimage = abi::encodeTuple({
            abi::addressComponent(registry_address),
            abi::uintComponent(static_cast<std::uint64_t>(publication.kind)),
            abi::bytes32Component(chain::keccakString(publication.name)),
            abi::addressComponent(owner),
            abi::bytes32Component(publication.content_hash),
            abi::bytes32Component(publication.salt)});
        const evmc::bytes32 salt = chain::keccakBytes(salt_preimage);
        const evmc::bytes32 code_hash = chain::keccakBytes(creation_code);

        std::vector<std::uint8_t> preimage{0xFF};
        preimage.insert(preimage.end(), registry_address.bytes, registry_address.bytes + 20);
        preimage.insert(preimage.end(), salt.bytes, salt.bytes + 32);
        preimage.insert(preimage.end(), code_hash.bytes, code_hash.bytes + 32);

        const evmc::bytes32 digest = chain::keccakBytes(preimage);
        chain::Address address{};
        std::copy(digest.bytes + 12, digest.bytes + 32, address.bytes);
        return address;
    }

    std::vector<std::uint8_t> encodePublishCall(
        std::span<const std::uint8_t> creation_code,
        const Publication & publication)
    {
        return encodeCall(publishSignature(), {abi::bytesComponent(creation_code), publicationComponent(publication)});
    }

    std::optional<PublishCallParts> decodePublishCallParts(const std::span<const std::uint8_t> call)
    {
        if(call.size() < 4) return std::nullopt;
        const std::uint8_t * arguments = call.data() + 4;
        const std::size_t arguments_size = call.size() - 4;
        const auto code_offset = chain::readWordAsSizeT(arguments, arguments_size, 0);
        const auto tuple_offset = chain::readWordAsSizeT(arguments, arguments_size, 32);
        if(!code_offset || !tuple_offset || *tuple_offset > arguments_size) return std::nullopt;
        // An ABI bytes value is encoded as a string.
        const auto code = chain::decodeAbiString(arguments, arguments_size, *code_offset);
        if(!code || code->empty()) return std::nullopt;
        return PublishCallParts{
            .creation_code = std::vector<std::uint8_t>(code->begin(), code->end()),
            .publication = std::span<const std::uint8_t>(arguments + *tuple_offset, arguments_size - *tuple_offset)};
    }

    std::optional<Publication> decodePublishCall(const std::span<const std::uint8_t> calldata)
    {
        const std::vector<std::uint8_t> selector = chain::constructSelector(publishSignature());
        if(calldata.size() < 4 || !std::equal(selector.begin(), selector.end(), calldata.begin())) return std::nullopt;

        const auto parts = decodePublishCallParts(calldata);
        if(!parts) return std::nullopt;
        const std::span<const std::uint8_t> tuple = parts->publication;
        auto kind = tupleKind(tuple);
        auto name = tupleName(tuple);
        const auto content_hash = tupleWord(tuple, 2);
        const auto metadata_hash = tupleWord(tuple, 3);
        const auto salt = tupleWord(tuple, 4);
        if(!kind || !name || !content_hash || !metadata_hash || !salt) return std::nullopt;

        return Publication{
            .kind = *kind,
            .name = std::move(*name),
            .content_hash = *content_hash,
            .metadata_hash = *metadata_hash,
            .salt = *salt};
    }

    std::optional<chain::Address> recoverSigner(
        const evmc::bytes32 & digest,
        const std::span<const std::uint8_t> signature)
    {
        if(signature.size() != 65) return std::nullopt;

        // Wallets emit v as 27/28; a raw 0/1 recovery id is also accepted.
        int recovery_id = static_cast<int>(signature[64]);
        if(recovery_id >= 27) recovery_id -= 27;
        if(recovery_id != 0 && recovery_id != 1) return std::nullopt;

        // Recovery involves no secret key, so the static context is sufficient.
        const secp256k1_context * ctx = secp256k1_context_static;

        secp256k1_ecdsa_recoverable_signature parsed;
        if(!secp256k1_ecdsa_recoverable_signature_parse_compact(ctx, &parsed, signature.data(), recovery_id))
        {
            return std::nullopt;
        }

        secp256k1_ecdsa_signature normalized;
        secp256k1_ecdsa_recoverable_signature_convert(ctx, &normalized, &parsed);
        if(secp256k1_ecdsa_signature_normalize(ctx, nullptr, &normalized) != 0)
        {
            return std::nullopt;
        }

        secp256k1_pubkey pubkey;
        if(!secp256k1_ecdsa_recover(ctx, &pubkey, &parsed, digest.bytes))
        {
            return std::nullopt;
        }

        std::array<std::uint8_t, 65> serialized{};
        std::size_t length = serialized.size();
        secp256k1_ec_pubkey_serialize(ctx, serialized.data(), &length, &pubkey, SECP256K1_EC_UNCOMPRESSED);
        return chain::ethAddressFromPublicKey(serialized.data(), length);
    }
}
