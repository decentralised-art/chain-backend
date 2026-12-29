#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <tuple>
#include <utility>

#include <secp256k1.h>
#include <secp256k1_recovery.h>

#include "address.hpp"
#include "crypto.hpp"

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
        const std::string PUBLICATION_TUPLE = "(uint8,string,bytes32)";

        abi::Component publicationComponent(const Publication & publication)
        {
            const std::vector<abi::Component> fields{
                abi::uintComponent(static_cast<std::uint64_t>(publication.kind)),
                abi::stringComponent(publication.name),
                abi::bytes32Component(publication.content_hash)
            };

            // The tuple holds a string, so it encodes as a dynamic component.
            return abi::Component{.dynamic = true, .data = abi::encodeTuple(fields)};
        }

        std::string publishSignature()
        {
            return std::format("publish(bytes,{})", PUBLICATION_TUPLE);
        }

        std::string publishConnectorSignature()
        {
            return std::format("publishConnector({},bytes,string[])", PUBLICATION_TUPLE);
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
    }

    evmc::bytes32 computeContentHash(const std::string & artifact_bytes)
    {
        return chain::keccakString(artifact_bytes);
    }

    evmc::bytes32 entityKey(const EntityKind kind, const std::string & name)
    {
        return chain::keccakBytes(abi::encodeTuple({
            abi::uintComponent(static_cast<std::uint64_t>(kind)),
            abi::bytes32Component(chain::keccakString(name))}));
    }

    chain::Address predictEntityAddress(
        const chain::Address & registry_address,
        const EntityKind kind,
        const std::string & name,
        const std::span<const std::uint8_t> creation_code)
    {
        const evmc::bytes32 salt = entityKey(kind, name);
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

    std::vector<std::uint8_t> encodePublishConnectorCall(
        const Publication & publication,
        const std::span<const std::uint8_t> definition,
        const std::vector<std::string> & dependency_names)
    {
        return encodeCall(publishConnectorSignature(), {publicationComponent(publication), abi::bytesComponent(definition),
            abi::stringArrayComponent(dependency_names)});
    }

    std::vector<std::uint8_t> encodeConnectorBuildCall(
        const chain::Address & registry,
        const chain::Address & author,
        const Publication & publication,
        const std::span<const std::uint8_t> definition,
        const std::vector<std::string> & dependency_names)
    {
        return encodeCall("build(address,address,string,bytes32,bytes,string[])", {
            abi::addressComponent(registry), abi::addressComponent(author), abi::stringComponent(publication.name),
            abi::bytes32Component(publication.content_hash), abi::bytesComponent(definition),
            abi::stringArrayComponent(dependency_names)});
    }

    std::optional<std::vector<std::uint8_t>> decodeConnectorBuildResult(const std::span<const std::uint8_t> output)
    {
        const auto offset = chain::readWordAsSizeT(output.data(), output.size(), 0);
        // An ABI bytes value is encoded as a string.
        const auto args = offset ? chain::decodeAbiString(output.data(), output.size(), *offset) : std::nullopt;
        if(!args) return std::nullopt;
        return std::vector<std::uint8_t>(args->begin(), args->end());
    }

    std::vector<std::uint8_t> connectorCloneCode(const chain::Address & implementation, const std::span<const std::uint8_t> args)
    {
        // PUSH2 <runtime length> RETURNDATASIZE DUP2 PUSH1 0x0a RETURNDATASIZE CODECOPY RETURN, then the
        // EIP-1167 runtime delegating to `implementation`, then the args.
        static constexpr std::uint8_t deploy[] = {0x3d, 0x81, 0x60, 0x0a, 0x3d, 0x39, 0xf3};
        static constexpr std::uint8_t prefix[] = {0x36, 0x3d, 0x3d, 0x37, 0x3d, 0x3d, 0x3d, 0x36, 0x3d, 0x73};
        static constexpr std::uint8_t suffix[] = {0x5a, 0xf4, 0x3d, 0x82, 0x80, 0x3e, 0x90, 0x3d, 0x91, 0x60, 0x2b, 0x57, 0xfd, 0x5b, 0xf3};
        const std::size_t runtime_length = sizeof(prefix) + 20 + sizeof(suffix) + args.size();
        std::vector<std::uint8_t> code{0x61, static_cast<std::uint8_t>(runtime_length >> 8), static_cast<std::uint8_t>(runtime_length)};
        code.insert(code.end(), std::begin(deploy), std::end(deploy));
        code.insert(code.end(), std::begin(prefix), std::end(prefix));
        code.insert(code.end(), implementation.bytes, implementation.bytes + 20);
        code.insert(code.end(), std::begin(suffix), std::end(suffix));
        code.insert(code.end(), args.begin(), args.end());
        return code;
    }

    std::optional<ConnectorClone> decodeConnectorClone(const std::span<const std::uint8_t> runtime)
    {
        constexpr std::size_t prefix = CLONE_PREFIX;
        constexpr std::size_t header = CLONE_HEADER;
        if(runtime.size() < prefix + header || runtime.size() > MAX_RUNTIME_CODE) return std::nullopt;
        ConnectorClone out;
        std::copy_n(runtime.data() + CLONE_IMPLEMENTATION_AT, 20, out.implementation.bytes);
        const auto canonical = connectorCloneCode(out.implementation, runtime.subspan(prefix));
        if(!std::equal(runtime.begin(), runtime.end(), canonical.begin() + CLONE_CREATION_PREFIX)) return std::nullopt;
        const std::size_t definition = prefix + header
            + 2 * runtime[prefix + CLONE_DIM_COUNT_AT] + runtime[prefix + CLONE_NAME_LENGTH_AT];
        if(definition >= runtime.size()) return std::nullopt;
        const std::size_t count = runtime[definition];
        out.dependencies_offset = definition + 1;
        if(count > (runtime.size() - out.dependencies_offset) / 21) return std::nullopt;
        for(std::size_t i = 0; i < count; ++i)
        {
            const auto at = out.dependencies_offset + 21 * i;
            if(runtime[at] > 2) return std::nullopt;
            chain::Address address{};
            std::copy_n(runtime.data() + at + 1, 20, address.bytes);
            if(address == chain::Address{}) return std::nullopt;
            out.dependencies.emplace_back(static_cast<EntityKind>(runtime[at]), address);
        }
        return out;
    }

    std::optional<evmc::bytes32> decodeIdentityContentHash(
        const std::span<const std::uint8_t> output, const EntityKind kind, const std::string_view name)
    {
        if(output.size() < 4 * 32) return std::nullopt;
        if(chain::readWordAsSizeT(output.data(), output.size(), 0) != static_cast<std::size_t>(kind)
           || chain::readWordAsSizeT(output.data(), output.size(), 32) != PT_ENTITY_VERSION)
            return std::nullopt;
        const auto name_offset = chain::readWordAsSizeT(output.data(), output.size(), 64);
        if(!name_offset || chain::decodeAbiString(output.data(), output.size(), *name_offset) != name) return std::nullopt;
        evmc::bytes32 content_hash{};
        std::copy_n(output.data() + 3 * 32, 32, content_hash.bytes);
        return content_hash;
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
