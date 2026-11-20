#include "pt_reads.hpp"

#include <algorithm>
#include <format>
#include <vector>

#include "chain.hpp"
#include "condition.hpp"
#include "connector.hpp"
#include "publication.hpp"
#include "registry_events.hpp"
#include "transformation.hpp"

namespace dcn::rpc
{
    asio::awaitable<std::expected<std::map<chain::Address, std::vector<std::uint8_t>>, RpcError>> readPublishedCreationCodes(
        const EthClient & client,
        const pt::OriginProtocol & protocol,
        const std::string_view tx_hash,
        const std::string_view block_hash,
        const chain::Address & registry)
    {
        using Result = std::map<chain::Address, std::vector<std::uint8_t>>;

        const auto transaction = co_await client.transactionByHash(tx_hash);
        if(!transaction) co_return std::unexpected(transaction.error());
        if(!*transaction)
        {
            co_return std::unexpected(RpcError::protocol(std::format("transaction {} is unknown", tx_hash)));
        }
        if(chain::normalizeHex((**transaction).block_hash) != chain::normalizeHex(std::string(block_hash)))
        {
            co_return std::unexpected(RpcError::protocol(std::format("transaction {} is not in block {}", tx_hash, block_hash)));
        }

        const auto calldata = evmc::from_hex((**transaction).input);
        if(!calldata) co_return Result{};
        co_return protocol.publishedCreationCodes(*calldata, registry);
    }

    asio::awaitable<std::expected<std::optional<PublicationLocation>, RpcError>> findEntityPublication(
        const EthClient & client,
        const std::string_view registry_address,
        const pt::EntityKind kind,
        const std::string_view name,
        const chain::Address & entity_address,
        const std::int64_t latest_block)
    {
        using Result = std::optional<PublicationLocation>;
        const std::string entity_hex = chain::addressToHex(entity_address);

        const auto hasCode = [&client, &entity_hex](const std::int64_t block) -> asio::awaitable<std::expected<bool, RpcError>>
        {
            const auto code = co_await client.getCode(entity_hex, chain::toHexQuantity(block));
            if(!code) co_return std::unexpected(code.error());
            co_return *code != "0x";
        };

        // The code exists from its publication block on: the first block holding it.
        const auto at_latest = co_await hasCode(latest_block);
        if(!at_latest) co_return std::unexpected(at_latest.error());
        if(!*at_latest) co_return Result{};
        std::int64_t low = 0;
        std::int64_t high = latest_block;
        while(low < high)
        {
            const std::int64_t middle = low + (high - low) / 2;
            const auto present = co_await hasCode(middle);
            if(!present) co_return std::unexpected(present.error());
            if(*present) high = middle;
            else low = middle + 1;
        }

        // The filter is built before the co_await: GCC cannot compile an initializer_list
        // that lives across one.
        const LogFilter filter{
            .from_block = low,
            .to_block = low,
            .address = std::string(registry_address),
            .topic0 = pt::announcementTopics()};
        const auto logs = co_await client.getLogs(filter);
        if(!logs) co_return std::unexpected(logs.error());

        for(const json & log : *logs)
        {
            const auto data = log.find("data");
            const auto topics = log.find("topics");
            const auto tx_hash = log.find("transactionHash");
            const auto block_hash = log.find("blockHash");
            const auto log_index = log.find("logIndex");
            if(data == log.end() || topics == log.end() || tx_hash == log.end() || block_hash == log.end()
               || log_index == log.end() || !data->is_string() || !topics->is_array() || !tx_hash->is_string()
               || !block_hash->is_string() || !log_index->is_string())
            {
                continue;
            }
            std::vector<std::string> topic_list;
            for(const json & topic : *topics)
            {
                if(topic.is_string()) topic_list.push_back(chain::normalizeHex(topic.get<std::string>()));
            }
            if(topic_list.empty()) continue;

            const std::string data_hex = data->get<std::string>();
            const auto announced = pt::decodeAnnouncement(data_hex, topic_list);
            const bool matches = announced && announced->kind == kind && announced->name == name
                && announced->address == entity_address;
            const auto index = parse::parseHexQuantity(log_index->get<std::string>());
            if(matches && index)
            {
                co_return Result{PublicationLocation{
                    .tx_hash = tx_hash->get<std::string>(),
                    .block_hash = block_hash->get<std::string>(),
                    .block_number = low,
                    .log_index = *index,
                    .data_hex = data_hex,
                    .topics = std::move(topic_list)}};
            }
        }
        co_return Result{};
    }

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
        const EthClient & client,std::string_view registry,pt::EntityKind kind,std::string_view name)
    {
        const auto block=co_await client.blockByTag("latest");
        if(!block) co_return std::unexpected(block.error());
        if(!*block) co_return std::unexpected(RpcError::protocol("latest block is unavailable"));
        const auto key=_entityKey(kind,name);
        const auto resolved=co_await client.callAtBlock(registry,_calldata("resolve(uint8,string)",key),(**block).hash);
        if(!resolved) co_return std::unexpected(resolved.error());
        const auto entity=addressFromWord(*resolved,"resolve");
        if(!entity) co_return std::unexpected(entity.error());
        if(*entity == chain::addressToHex(chain::Address{})) co_return std::optional<RegistryEntry>{};
        const auto owner_word=co_await client.callAtBlock(registry,_calldata("ownerOf(uint8,string)",key),(**block).hash);
        if(!owner_word) co_return std::unexpected(owner_word.error());
        const auto owner=addressFromWord(*owner_word,"ownerOf");
        if(!owner) co_return std::unexpected(owner.error());
        const auto content=co_await client.callAtBlock(*entity,_calldata("contentHash()",{}),(**block).hash);
        if(!content) co_return std::unexpected(content.error());
        const auto hash=evmc::from_hex<evmc::bytes32>(*content);
        if(!hash) co_return std::unexpected(RpcError::protocol("contentHash did not return one word"));
        co_return std::optional<RegistryEntry>{RegistryEntry{.entity_address=*entity,.owner=*owner,.content_hash=chain::bytes32ToHex(*hash)}};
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

    asio::awaitable<std::expected<std::string, RpcError>> readEntityContentHash(
        const EthClient & client,
        const std::string_view registry_address,
        const pt::EntityKind kind,
        const std::string_view name)
    {
        const auto block = co_await client.blockByTag("latest");
        if(!block) co_return std::unexpected(block.error());
        if(!*block) co_return std::unexpected(RpcError::protocol("latest block is unavailable"));
        const auto resolved = co_await client.callAtBlock(registry_address,
            _calldata("resolve(uint8,string)", _entityKey(kind,name)), (**block).hash);
        if(!resolved) co_return std::unexpected(resolved.error());
        const auto entity = addressFromWord(*resolved,"resolve");
        if(!entity) co_return std::unexpected(entity.error());
        if(*entity == chain::addressToHex(chain::Address{})) co_return chain::bytes32ToHex(evmc::bytes32{});
        auto result = co_await client.callAtBlock(*entity,_calldata("contentHash()",{}),(**block).hash);
        if(!result) co_return std::unexpected(result.error());

        const auto bytes = evmc::from_hex(*result);
        if(!bytes || bytes->size() != 32)
        {
            co_return std::unexpected(RpcError::protocol("getEntityContentHash did not return one word"));
        }

        co_return chain::normalizeHex(*result);
    }

    asio::awaitable<std::expected<std::string, RpcError>> readEntityOwner(
        const EthClient & client,
        const std::string_view registry_address,
        const pt::EntityKind kind,
        const std::string_view name)
    {
        auto result = co_await client.call(
            registry_address, _calldata("ownerOf(uint8,string)", _entityKey(kind, name)));
        if(!result) co_return std::unexpected(result.error());

        co_return addressFromWord(*result, "getEntityOwner");
    }

    asio::awaitable<std::expected<std::string, RpcError>> readEntityAddress(
        const EthClient & client,
        const std::string_view registry_address,
        const pt::EntityKind kind,
        const std::string_view name)
    {
        auto result = co_await client.call(registry_address,_calldata("resolve(uint8,string)",_entityKey(kind,name)));
        if(!result) co_return std::unexpected(result.error());
        co_return addressFromWord(*result,"resolve");
    }

    namespace
    {
        // `word` + `offset` as 256-bit big-endian integers.
        evmc::bytes32 _addToWord(evmc::bytes32 word, std::uint64_t offset)
        {
            for(int i = 31; i >= 0 && offset != 0; --i)
            {
                const std::uint64_t sum = static_cast<std::uint64_t>(word.bytes[i]) + (offset & 0xFFu);
                word.bytes[i] = static_cast<std::uint8_t>(sum & 0xFFu);
                offset = (offset >> 8) + (sum >> 8);
            }
            return word;
        }

        asio::awaitable<std::expected<evmc::bytes32, RpcError>> _readStorageWord(
            const EthClient & client,
            const std::string & address_hex,
            const evmc::bytes32 & slot,
            const std::string & tag)
        {
            const auto word_hex = co_await client.getStorageAt(address_hex, chain::bytes32ToHex(slot), tag);
            if(!word_hex) co_return std::unexpected(word_hex.error());
            const auto word = evmc::from_hex<evmc::bytes32>(*word_hex);
            if(!word) co_return std::unexpected(RpcError::protocol("eth_getStorageAt did not return one word"));
            co_return *word;
        }

        chain::Address _wordAddress(const evmc::bytes32 & word)
        {
            chain::Address address{};
            std::copy(word.bytes + 12, word.bytes + 32, address.bytes);
            return address;
        }
    }

    asio::awaitable<std::expected<const pt::OriginProtocol *, std::string>> identifyOriginProtocol(
        const EthClient & client,
        const std::string_view registry)
    {
        const auto identity = co_await readPtIdentity(client, registry);
        if(!identity) co_return std::unexpected(std::format("cannot identify {}: {}", registry, identity.error().message));
        const pt::OriginProtocol * protocol = pt::findOriginProtocol(identity->protocol_id, identity->protocol_version);
        if(!protocol)
        {
            co_return std::unexpected(std::format("{} runs PT protocol {} version {}, which entities cannot be imported from",
                registry, identity->protocol_id, identity->protocol_version));
        }
        co_return protocol;
    }

    asio::awaitable<std::expected<std::optional<OriginPublication>, RpcError>> recoverOriginPublication(
        const EthClient & client,
        const pt::OriginProtocol & protocol,
        const chain::Address & origin,
        const pt::EntityKind kind,
        const std::string_view name,
        const chain::Address & entity,
        const std::int64_t latest_block)
    {
        using Result = std::optional<OriginPublication>;
        const auto located = co_await findEntityPublication(
            client, chain::addressToHex(origin), kind, name, entity, latest_block);
        if(!located) co_return std::unexpected(located.error());
        if(!*located) co_return Result{};

        auto codes = co_await readPublishedCreationCodes(client, protocol, (**located).tx_hash, (**located).block_hash, origin);
        if(!codes) co_return std::unexpected(codes.error());
        std::optional<std::vector<std::uint8_t>> creation_code;
        if(const auto code = codes->find(entity); code != codes->end()) creation_code = std::move(code->second);

        const auto runtime_hex = co_await client.getCode(chain::addressToHex(entity), chain::toHexQuantity(latest_block));
        if(!runtime_hex) co_return std::unexpected(runtime_hex.error());
        const auto runtime = evmc::from_hex(*runtime_hex);
        if(!runtime || runtime->empty())
        {
            co_return std::unexpected(RpcError::protocol(std::format("{} has no runtime code", chain::addressToHex(entity))));
        }

        co_return Result{OriginPublication{
            .location = std::move(**located),
            .creation_code = std::move(creation_code),
            .runtime_code = std::vector<std::uint8_t>(runtime->begin(), runtime->end())}};
    }

    asio::awaitable<std::expected<std::vector<pt::DependencyPin>, RpcError>> readConnectorPins(
        const EthClient & client,
        const pt::OriginProtocol & protocol,
        const chain::Address & connector,
        const Connector & definition,
        const std::int64_t block)
    {
        const std::string address_hex = chain::addressToHex(connector);
        const std::string tag = chain::toHexQuantity(block);

        std::vector<pt::DependencyPin> pins;
        // One constructor resolves a name once, so a name never pins two addresses.
        const auto pin = [&pins](const pt::EntityKind kind, const std::string & name, const chain::Address & address) -> bool
        {
            for(const pt::DependencyPin & existing : pins)
            {
                if(existing.kind == kind && existing.name == name) return existing.address == address;
            }
            pins.push_back(pt::DependencyPin{.kind = kind, .name = name, .address = address});
            return true;
        };
        const auto conflict = [&address_hex](const std::string & name)
        {
            return RpcError::protocol(std::format("connector {} pins '{}' at two addresses", address_hex, name));
        };

        // Composites, bindings and the condition through the connector's getters.
        const auto readAddress = [&](const std::string & signature, const std::vector<pt::abi::Component> & arguments)
            -> asio::awaitable<std::expected<chain::Address, RpcError>>
        {
            const std::string calldata = _calldata(signature, arguments);
            const auto word = co_await client.call(address_hex, calldata, tag);
            if(!word) co_return std::unexpected(word.error());
            const auto address = addressFromWord(*word, signature);
            if(!address) co_return std::unexpected(address.error());
            const auto parsed = evmc::from_hex<chain::Address>(*address);
            if(!parsed || *parsed == chain::Address{})
            {
                co_return std::unexpected(RpcError::protocol(std::format("{} of {} is unset", signature, address_hex)));
            }
            co_return *parsed;
        };

        for(int dim = 0; dim < definition.dimensions_size(); ++dim)
        {
            const Dimension & dimension = definition.dimensions(dim);
            const std::vector<pt::abi::Component> dim_argument{pt::abi::uintComponent(static_cast<std::uint64_t>(dim))};
            if(!dimension.composite().empty())
            {
                const auto composite = co_await readAddress("getComposite(uint32)", dim_argument);
                if(!composite) co_return std::unexpected(composite.error());
                if(!pin(pt::EntityKind::CONNECTOR, dimension.composite(), *composite)) co_return std::unexpected(conflict(dimension.composite()));
            }
            for(const auto & [slot, binding] : dimension.bindings())
            {
                const auto slot_id = parse::parseUint32Decimal(slot);
                if(!slot_id) co_return std::unexpected(RpcError::protocol(std::format("binding slot '{}' is not a number", slot)));
                const std::vector<pt::abi::Component> binding_arguments{
                    pt::abi::uintComponent(static_cast<std::uint64_t>(dim)), pt::abi::uintComponent(*slot_id)};
                const auto composite = co_await readAddress("getBindingComposite(uint32,uint32)", binding_arguments);
                if(!composite) co_return std::unexpected(composite.error());
                if(!pin(pt::EntityKind::CONNECTOR, binding, *composite)) co_return std::unexpected(conflict(binding));
            }
        }
        if(!definition.condition_name().empty())
        {
            const auto condition = co_await readAddress("getCondition()", {});
            if(!condition) co_return std::unexpected(condition.error());
            if(!pin(pt::EntityKind::CONDITION, definition.condition_name(), *condition))
            {
                co_return std::unexpected(conflict(definition.condition_name()));
            }
        }

        // Transformations from the `ITransformation[][]` array at the protocol's slot p:
        // dimension d's array at keccak256(p) + d, holding its length, with element j, one
        // address per slot, at keccak256(keccak256(p) + d) + j.
        const evmc::bytes32 outer_slot = evmc::bytes32{protocol.connector_transformations_slot};
        const auto outer_length = co_await _readStorageWord(client, address_hex, outer_slot, tag);
        if(!outer_length) co_return std::unexpected(outer_length.error());
        if(*outer_length != evmc::bytes32{static_cast<std::uint64_t>(definition.dimensions_size())})
        {
            co_return std::unexpected(RpcError::protocol(std::format(
                "connector {} stores another dimension count than its definition", address_hex)));
        }
        const evmc::bytes32 outer_data = chain::keccakBytes(std::span<const std::uint8_t>(outer_slot.bytes, 32));
        for(int dim = 0; dim < definition.dimensions_size(); ++dim)
        {
            const Dimension & dimension = definition.dimensions(dim);
            const evmc::bytes32 inner_slot = _addToWord(outer_data, static_cast<std::uint64_t>(dim));
            const auto inner_length = co_await _readStorageWord(client, address_hex, inner_slot, tag);
            if(!inner_length) co_return std::unexpected(inner_length.error());
            if(*inner_length != evmc::bytes32{static_cast<std::uint64_t>(dimension.transformations_size())})
            {
                co_return std::unexpected(RpcError::protocol(std::format(
                    "connector {} stores another transformation count for dimension {}", address_hex, dim)));
            }
            const evmc::bytes32 inner_data = chain::keccakBytes(std::span<const std::uint8_t>(inner_slot.bytes, 32));
            for(int op = 0; op < dimension.transformations_size(); ++op)
            {
                const auto element = co_await _readStorageWord(
                    client, address_hex, _addToWord(inner_data, static_cast<std::uint64_t>(op)), tag);
                if(!element) co_return std::unexpected(element.error());
                const chain::Address transformation = _wordAddress(*element);
                const std::string & name = dimension.transformations(op).name();
                if(transformation == chain::Address{})
                {
                    co_return std::unexpected(RpcError::protocol(std::format(
                        "connector {} stores no address for transformation '{}'", address_hex, name)));
                }
                if(!pin(pt::EntityKind::TRANSFORMATION, name, transformation)) co_return std::unexpected(conflict(name));
            }
        }
        co_return pins;
    }

    asio::awaitable<std::expected<std::optional<OriginEntry>, RpcError>> readOriginEntry(
        const EthClient & client,
        const pt::OriginProtocol & protocol,
        const std::string_view registry_address,
        const pt::EntityKind kind,
        const std::string_view name,
        const std::string_view tag)
    {
        const auto ordinal = static_cast<std::size_t>(kind);
        const std::string contains(protocol.contains_signatures.at(ordinal));
        const std::string lookup(protocol.address_signatures.at(ordinal));
        const std::vector<pt::abi::Component> argument{pt::abi::stringComponent(std::string(name))};

        const auto present = co_await client.call(registry_address, _calldata(contains, argument), tag);
        if(!present) co_return std::unexpected(present.error());
        const auto flag = uint64FromWord(*present, contains);
        if(!flag) co_return std::unexpected(flag.error());
        if(*flag == 0) co_return std::optional<OriginEntry>{};

        const auto address = co_await client.call(registry_address, _calldata(lookup, argument), tag);
        if(!address) co_return std::unexpected(address.error());
        auto entity = addressFromWord(*address, lookup);
        if(!entity) co_return std::unexpected(entity.error());

        const std::string owner_signature(protocol.owner_signature);
        const auto owner_word = co_await client.call(registry_address, _calldata(owner_signature, _entityKey(kind, name)), tag);
        if(!owner_word) co_return std::unexpected(owner_word.error());
        auto owner = addressFromWord(*owner_word, owner_signature);
        if(!owner) co_return std::unexpected(owner.error());
        co_return std::optional<OriginEntry>{OriginEntry{.entity_address = std::move(*entity), .owner = std::move(*owner)}};
    }
}
