#include "pt_reads.hpp"

#include <algorithm>
#include <format>
#include <set>
#include <tuple>
#include <vector>

#include "chain.hpp"
#include "condition.hpp"
#include "format_hash.hpp"
#include "hex.hpp"
#include "connector.hpp"
#include "publication.hpp"
#include "transformation.hpp"

namespace dcn::rpc
{
    namespace
    {
        std::string _calldata(const std::string & signature, const std::vector<pt::abi::Component> & arguments)
        {
            std::vector<std::uint8_t> out = chain::constructSelector(signature);
            const std::vector<std::uint8_t> body = pt::abi::encodeTuple(arguments);
            out.insert(out.end(), body.begin(), body.end());
            return chain::bytesToHex(out);
        }

        std::vector<pt::abi::Component> _entityKey(const pt::EntityKind kind, const std::string_view name)
        {
            return {
                pt::abi::uintComponent(static_cast<std::uint64_t>(kind)),
                pt::abi::stringComponent(std::string(name))};
        }
    }

    std::string ptProtocolId()
    {
        return chain::bytes32ToHex(chain::keccakString("decentralised.art.pt"));
    }

    asio::awaitable<std::expected<std::optional<RegistryEntry>,RpcError>> readRegistryEntry(
        const EthClient & client,std::string_view registry,pt::EntityKind kind,std::string_view name,
        std::string block_hash)
    {
        if(block_hash.empty())
        {
            const auto block=co_await client.blockByTag("latest");
            if(!block) co_return std::unexpected(block.error());
            if(!*block) co_return std::unexpected(RpcError::protocol("latest block is unavailable"));
            block_hash = (**block).hash;
        }
        const auto key=_entityKey(kind,name);
        const auto resolved=co_await client.callAtBlock(registry,_calldata("resolve(uint8,string)",key),block_hash);
        if(!resolved) co_return std::unexpected(resolved.error());
        const auto entity=addressFromWord(*resolved,"resolve");
        if(!entity) co_return std::unexpected(entity.error());
        if(*entity == chain::addressToHex(chain::Address{})) co_return std::optional<RegistryEntry>{};
        const auto author_word=co_await client.callAtBlock(registry,_calldata("authorOf(uint8,string)",key),block_hash);
        if(!author_word) co_return std::unexpected(author_word.error());
        const auto author=addressFromWord(*author_word,"authorOf");
        if(!author) co_return std::unexpected(author.error());
        const auto identity=co_await client.callAtBlock(*entity,_calldata("identity()",{}),block_hash);
        if(!identity) co_return std::unexpected(identity.error());
        const auto identity_bytes=evmc::from_hex(*identity);
        const auto hash=identity_bytes ? pt::decodeIdentityContentHash(*identity_bytes, kind, name) : std::nullopt;
        if(!hash) co_return std::unexpected(RpcError::protocol("identity did not return an entity identity"));
        co_return std::optional<RegistryEntry>{RegistryEntry{.entity_address=*entity,.author=*author,
            .content_hash=chain::bytes32ToHex(*hash)}};
    }

    asio::awaitable<std::expected<bool, RpcError>> verifyEntityCode(
        const EthClient & client, const pt::EntityKind kind, const chain::Address & target,
        const chain::Address & expected, const std::map<chain::Address, std::vector<std::uint8_t>> & code,
        const std::string & block_hash, std::map<chain::Address, std::vector<std::uint8_t>> & fetched_code)
    {
        struct Pending { pt::EntityKind kind; chain::Address target; chain::Address expected; unsigned depth; };
        std::vector<Pending> pending{{kind, target, expected, 0}};
        std::set<std::tuple<pt::EntityKind, chain::Address, chain::Address>> visited;
        while(!pending.empty())
        {
            const auto item = pending.back();
            pending.pop_back();
            if(item.kind == pt::EntityKind::CONNECTOR && item.depth > pt::MAX_CONNECTOR_DEPTH) co_return false;
            if(!visited.emplace(item.kind, item.target, item.expected).second) continue;
            const auto found = code.find(item.expected);
            if(found == code.end() || found->second.empty()) co_return false;
            auto actual = fetched_code.find(item.target);
            if(actual == fetched_code.end())
            {
                const auto hex = co_await client.getCodeAtBlock(chain::addressToHex(item.target), block_hash);
                if(!hex) co_return std::unexpected(hex.error());
                const auto bytes = evmc::from_hex(*hex);
                if(!bytes) co_return false;
                actual = fetched_code.emplace(item.target, std::vector<std::uint8_t>(bytes->begin(), bytes->end())).first;
            }
            std::vector<std::uint8_t> expected_code = found->second;
            std::vector<std::uint8_t> actual_code = actual->second;
            if(item.kind != pt::EntityKind::CONNECTOR)
            {
                if(actual_code != expected_code) co_return false;
                continue;
            }
            const auto local = pt::decodeConnectorClone(expected_code);
            const auto remote = pt::decodeConnectorClone(actual_code);
            if(!local || !remote || expected_code.size() != actual_code.size()
               || local->dependencies_offset != remote->dependencies_offset
               || local->dependencies.size() != remote->dependencies.size()) co_return false;
            // Implementation bytecode is compared exactly, as for a primitive.
            pending.push_back({pt::EntityKind::TRANSFORMATION, remote->implementation, local->implementation, item.depth});
            std::fill_n(expected_code.begin() + pt::CLONE_IMPLEMENTATION_AT, 20, 0);
            std::fill_n(actual_code.begin() + pt::CLONE_IMPLEMENTATION_AT, 20, 0);
            std::fill_n(expected_code.begin() + pt::CLONE_PREFIX + pt::CLONE_AUTHOR_AT, 20, 0);
            std::fill_n(actual_code.begin() + pt::CLONE_PREFIX + pt::CLONE_AUTHOR_AT, 20, 0);
            for(std::size_t i = 0; i < local->dependencies.size(); ++i)
            {
                if(local->dependencies[i].first != remote->dependencies[i].first) co_return false;
                pending.push_back({local->dependencies[i].first, remote->dependencies[i].second,
                    local->dependencies[i].second, item.depth + 1});
                const auto at = local->dependencies_offset + 21 * i + 1;
                std::fill_n(expected_code.begin() + at, 20, 0);
                std::fill_n(actual_code.begin() + at, 20, 0);
            }
            if(actual_code != expected_code) co_return false;
        }
        co_return true;
    }

    asio::awaitable<std::expected<PtIdentity, RpcError>> readPtIdentity(
        const EthClient & client,
        const std::string_view contract_address)
    {
        auto id_result = co_await client.call(contract_address, _calldata("protocolId()", {}));
        if(!id_result) co_return std::unexpected(id_result.error());

        const auto id_bytes = evmc::from_hex(*id_result);
        if(!id_bytes || id_bytes->size() != 32)
        {
            co_return std::unexpected(RpcError::protocol("protocolId() did not return one word"));
        }

        auto version_result = co_await client.call(contract_address, _calldata("protocolVersion()", {}));
        if(!version_result) co_return std::unexpected(version_result.error());

        const auto version = uint64FromWord(*version_result, "protocolVersion()");
        if(!version) co_return std::unexpected(version.error());

        co_return PtIdentity{
            .protocol_id = chain::normalizeHex(*id_result),
            .protocol_version = *version
        };
    }

    asio::awaitable<std::expected<PtIdentity, std::string>> verifyPtRegistry(
        const EthClient & client,
        const std::uint64_t expected_chain_id,
        const std::string_view registry_address)
    {
        const auto chain_id = co_await client.chainId();
        if(!chain_id)
        {
            co_return std::unexpected(std::format("eth_chainId failed: {}", chain_id.error().message));
        }

        if(*chain_id != expected_chain_id)
        {
            co_return std::unexpected(std::format(
                "configured chain id {} does not match endpoint chain id {}", expected_chain_id, *chain_id));
        }

        const auto code = co_await client.getCode(registry_address);
        if(!code)
        {
            co_return std::unexpected(std::format("eth_getCode failed: {}", code.error().message));
        }

        if(*code == "0x" || *code == "0X")
        {
            co_return std::unexpected("configured registry address has no deployed code");
        }

        const auto identity = co_await readPtIdentity(client, registry_address);
        if(!identity)
        {
            co_return std::unexpected(std::format(
                "registry does not expose PT protocol identity: {}", identity.error().message));
        }

        if(identity->protocol_id != ptProtocolId())
        {
            co_return std::unexpected("registry protocolId() is not the PT protocol identifier");
        }

        if(identity->protocol_version != PT_PROTOCOL_VERSION)
        {
            co_return std::unexpected(std::format(
                "registry protocol version {} is not supported by this server (expected {})",
                identity->protocol_version,
                PT_PROTOCOL_VERSION));
        }

        co_return *identity;
    }

    asio::awaitable<std::expected<void, std::string>> verifyConnectorImplementation(
        const EthClient & client,
        const std::string_view registry_address,
        const std::vector<std::uint8_t> & expected_runtime)
    {
        const auto word = co_await client.call(registry_address, _calldata("connectorImplementation()", {}));
        if(!word) co_return std::unexpected(std::format("connectorImplementation() failed: {}", word.error().message));
        const auto implementation = addressFromWord(*word, "connectorImplementation()");
        if(!implementation) co_return std::unexpected(implementation.error().message);
        const auto code_hex = co_await client.getCode(*implementation);
        if(!code_hex) co_return std::unexpected(std::format("eth_getCode failed: {}", code_hex.error().message));
        const auto code = evmc::from_hex(*code_hex);
        if(!code || !std::ranges::equal(*code, expected_runtime))
        {
            std::string code_hash = "unreadable";
            if(code) code_hash = chain::bytes32ToHex(chain::keccakBytes(code->data(), code->size()));
            co_return std::unexpected(std::format(
                "the registry's connector implementation {} (code hash {}) is not the ConnectorBase this server "
                "compiled (code hash {})",
                *implementation,
                code_hash,
                chain::bytes32ToHex(chain::keccakBytes(expected_runtime.data(), expected_runtime.size()))));
        }
        co_return std::expected<void, std::string>{};
    }

    asio::awaitable<std::expected<void, std::string>> verifyPtRunner(
        const EthClient & client,
        const std::string_view runner_address)
    {
        const auto identity = co_await readPtIdentity(client, runner_address);
        if(!identity)
        {
            co_return std::unexpected(std::format(
                "runner does not expose PT protocol identity: {}", identity.error().message));
        }
        if(identity->protocol_id != ptProtocolId() || identity->protocol_version != PT_PROTOCOL_VERSION)
        {
            co_return std::unexpected("runner protocol identity is not the supported PT protocol");
        }

        co_return std::expected<void, std::string>{};
    }

    asio::awaitable<std::expected<std::string, RpcError>> readOwner(
        const EthClient & client,
        const std::string_view contract_address)
    {
        auto result = co_await client.call(contract_address, _calldata("getOwner()", {}));
        if(!result) co_return std::unexpected(result.error());

        co_return addressFromWord(*result, "getOwner()");
    }

    asio::awaitable<std::expected<bool, RpcError>> registryContainsEntity(
        const EthClient & client,
        const std::string_view registry_address,
        const pt::EntityKind kind,
        const std::string_view name,
        const std::string_view tag)
    {
        auto result = co_await client.call(registry_address,
            _calldata("resolve(uint8,string)", _entityKey(kind,name)), tag);
        if(!result) co_return std::unexpected(result.error());
        const auto address = addressFromWord(*result, "resolve");
        if(!address) co_return std::unexpected(address.error());
        co_return *address != chain::addressToHex(chain::Address{});
    }
}
