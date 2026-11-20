#include "unit-tests.hpp"
#include "events_test_harness.hpp"
#include "fake_eth_node.hpp"

#include "deploy.hpp"
#include "eth_tx.hpp"
#include "pt_reads.hpp"
#include "registry_events.hpp"
#include "registry_projector.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace dcn;
using namespace dcn::tests;
using namespace dcn::tests::events_harness;
using namespace dcn::tests::fake_eth;

// Defined in tests/src/pt/connector.cpp.
namespace dcn::tests
{
    struct EncodedConnectorAddedEvent
    {
        std::string data_hex;
        std::vector<std::string> topics_hex;
    };

    EncodedConnectorAddedEvent encodeConnectorAddedForTest(const ConnectorRecord & record, const chain::Address & connector_address);
}

namespace
{
    template<class AwaitableT>
    auto runAw(asio::io_context & io, AwaitableT aw)
    {
        auto future = asio::co_spawn(io, std::move(aw), asio::use_future);
        io.restart();
        io.run();
        return future.get();
    }

    // The registry these tests import from, and the origin protocol whose logs, publish calls
    // and lookups the fake chain answers with.
    const chain::Address ORIGIN = makeAddressFromByte(0xB0);
    const chain::Address OWNER = makeAddressFromByte(0x42);

    const pt::OriginProtocol & originProtocol()
    {
        const pt::OriginProtocol * protocol =
            pt::findOriginProtocol(chain::bytes32ToHex(chain::keccakString("hypermusic.pt")), 1);
        if(!protocol) throw std::runtime_error("the hypermusic.pt 1 origin protocol is not listed");
        return *protocol;
    }

    evmc::bytes32 addToWord(evmc::bytes32 word, std::uint64_t offset)
    {
        for(int i = 31; i >= 0 && offset != 0; --i)
        {
            const std::uint64_t sum = static_cast<std::uint64_t>(word.bytes[i]) + (offset & 0xFFu);
            word.bytes[i] = static_cast<std::uint8_t>(sum & 0xFFu);
            offset = (offset >> 8) + (sum >> 8);
        }
        return word;
    }

    std::string slotKey(const chain::Address & address, const evmc::bytes32 & slot)
    {
        return chain::addressToHex(address) + ":" + chain::bytes32ToHex(slot);
    }

    // The `ITransformation[][]` storage array of the origin connector at `connector`.
    void storeTransformations(FakeNode & node, const chain::Address & connector, const std::vector<std::vector<chain::Address>> & dimensions)
    {
        const evmc::bytes32 outer{originProtocol().connector_transformations_slot};
        node.storage_by_slot[slotKey(connector, outer)] = wordOfUint(dimensions.size());
        const evmc::bytes32 outer_data = chain::keccakBytes(std::span<const std::uint8_t>(outer.bytes, 32));
        for(std::size_t dim = 0; dim < dimensions.size(); ++dim)
        {
            const evmc::bytes32 inner = addToWord(outer_data, dim);
            node.storage_by_slot[slotKey(connector, inner)] = wordOfUint(dimensions[dim].size());
            const evmc::bytes32 inner_data = chain::keccakBytes(std::span<const std::uint8_t>(inner.bytes, 32));
            for(std::size_t op = 0; op < dimensions[dim].size(); ++op)
            {
                node.storage_by_slot[slotKey(connector, addToWord(inner_data, op))] = wordOfAddress(chain::addressToHex(dimensions[dim][op]));
            }
        }
    }

    // A `publishConnector(bytes, Publication, ConnectorRegistration, bytes)` call of the origin
    // protocol, with an empty registration.
    std::vector<std::uint8_t> encodeOriginPublishConnectorCall(
        const std::vector<std::uint8_t> & creation_code,
        const std::string & name,
        const chain::Address & owner,
        const evmc::bytes32 & content_hash,
        const std::uint64_t nonce)
    {
        std::vector<std::uint8_t> call = chain::constructSelector(
            "publishConnector(bytes,(uint8,string,address,bytes32,bytes32,bytes32,bytes32,bytes32,uint256,uint256),"
            "(uint32,uint32[],string[],uint32[],uint32[],string[],string,int32[],uint32[],uint32[],uint32[],uint32[],string[],uint32[],int32[]),bytes)");
        const pt::abi::Component publication{.dynamic = true, .data = pt::abi::encodeTuple({
            pt::abi::uintComponent(0), pt::abi::stringComponent(name), pt::abi::addressComponent(owner),
            pt::abi::bytes32Component(content_hash), pt::abi::bytes32Component(bytes32OfFill(0xC1)),
            pt::abi::bytes32Component(chain::keccakBytes(creation_code)), pt::abi::bytes32Component(bytes32OfFill(0xC2)),
            pt::abi::bytes32Component(evmc::bytes32{}), pt::abi::uintComponent(nonce), pt::abi::uintComponent(1'900'000'000)})};
        const auto none32 = pt::abi::uint32ArrayComponent({});
        const auto no_names = pt::abi::stringArrayComponent({});
        const auto no_ints = pt::abi::int32ArrayComponent({});
        const pt::abi::Component registration{.dynamic = true, .data = pt::abi::encodeTuple({
            pt::abi::uintComponent(1), none32, no_names, none32, none32, no_names, pt::abi::stringComponent(""), no_ints,
            none32, none32, none32, none32, no_names, none32, no_ints})};
        const std::vector<std::uint8_t> arguments = pt::abi::encodeTuple({
            pt::abi::bytesComponent(creation_code), publication, registration, pt::abi::bytesComponent({})});
        call.insert(call.end(), arguments.begin(), arguments.end());
        return call;
    }

    json logJson(const std::string & data_hex, const std::vector<std::string> & topics, const std::string & tx_hash,
        const std::string & block_hash, const std::int64_t block, const int index)
    {
        return json{
            {"address", chain::addressToHex(ORIGIN)},
            {"topics", topics},
            {"data", data_hex},
            {"transactionHash", tx_hash},
            {"blockHash", block_hash},
            {"blockNumber", chain::toHexQuantity(block)},
            {"logIndex", chain::toHexQuantity(index)}};
    }

    // A transformation `name` the origin registry published for OWNER with `nonce` at `block`.
    struct OriginTransformation
    {
        std::string name;
        std::vector<std::uint8_t> creation_code;
        std::string runtime_hex;
        evmc::bytes32 content_hash{};
        chain::Address address{};
    };

    OriginTransformation publishOriginTransformation(FakeNode & node, const std::string & name, const std::uint8_t code_byte,
        const std::uint64_t nonce, const std::int64_t block)
    {
        OriginTransformation out{.name = name, .creation_code = {0x60, 0x80, 0x60, 0x40, 0x52, code_byte},
            .runtime_hex = std::format("0x60{:02x}", code_byte), .content_hash = bytes32OfFill(code_byte)};
        pt::Publication publication{.kind = pt::EntityKind::TRANSFORMATION, .name = name, .content_hash = out.content_hash,
            .salt = evmc::bytes32{nonce}};
        out.address = pt::predictEntityAddress(ORIGIN, publication, OWNER, out.creation_code);
        const std::string tx_hash = hexBytes(code_byte, 32);
        const std::string block_hash = hexBytes(static_cast<std::uint8_t>(block), 32);
        node.addTransaction(tx_hash, block_hash,
            encodeOriginPublishTransformationCall(out.creation_code, name, OWNER, out.content_hash, nonce));
        node.code_created_at[chain::addressToHex(out.address)] = block;
        node.code_by_address[chain::addressToHex(out.address)] = out.runtime_hex;
        node.logs_by_block_number[block].push_back(logJson(
            encodeSimpleAddedEventDataV2(OWNER, name, out.address, OWNER, 0),
            {pt::eventTopic(pt::TRANSFORMATION_ADDED_SIGNATURE)}, tx_hash, block_hash, block, 0));
        return out;
    }

    events::DecodedEvent importedEvent(const pt::EntityKind kind, const std::string & name, const chain::Address & entity,
        const std::int64_t log_index)
    {
        events::RawChainLog raw = makeDecodedEvent(30, 0, log_index, 0x30, 0x31, events::EventType::TRANSFORMATION_ADDED).raw;
        raw.source_id = std::format("eip155:{}:{}", CHAIN_ID, REGISTRY_ADDRESS);
        raw.address = REGISTRY_ADDRESS;
        raw.topics = {pt::eventTopic(pt::ENTITY_IMPORTED_SIGNATURE), std::nullopt, std::nullopt, std::nullopt};
        raw.data_hex = chain::bytesToHex(pt::abi::encodeTuple({
            pt::abi::uintComponent(static_cast<std::uint64_t>(kind)), pt::abi::stringComponent(name),
            pt::abi::addressComponent(entity), pt::abi::addressComponent(OWNER), pt::abi::addressComponent(ORIGIN)}));
        const auto decoded = events::PTEventDecoder{}.decode(raw);
        if(!decoded) throw std::runtime_error("an EntityImported log does not decode");
        return *decoded;
    }
}

// Every origin protocol is complete and has an identity of its own, never this backend's
// own protocol, and the logs it announces publications with lead back to it.
TEST(RegistryImport, ListsCompleteOriginProtocols)
{
    ASSERT_FALSE(pt::originProtocols().empty());
    const std::vector<std::string> announcement_topics = pt::announcementTopics();
    std::set<std::pair<std::string, std::uint64_t>> identities;
    for(const pt::OriginProtocol & protocol : pt::originProtocols())
    {
        SCOPED_TRACE(protocol.label());
        EXPECT_TRUE(identities.emplace(protocol.protocolId(), protocol.protocol_version).second);
        EXPECT_EQ(pt::findOriginProtocol(protocol.protocolId(), protocol.protocol_version), &protocol);
        EXPECT_TRUE(protocol.announced && protocol.connectorDefinition && protocol.publishedCreationCodes);
        ASSERT_FALSE(protocol.announcement_topics.empty());
        for(const std::string & topic : protocol.announcement_topics)
        {
            EXPECT_EQ(pt::originProtocolAnnouncing(topic), &protocol);
            EXPECT_NE(std::ranges::find(announcement_topics, topic), announcement_topics.end());
        }
        for(const auto & signatures : {protocol.contains_signatures, protocol.address_signatures})
        {
            for(const std::string_view signature : signatures) EXPECT_TRUE(signature.ends_with("(string)")) << signature;
        }
        EXPECT_TRUE(protocol.owner_signature.ends_with("(uint8,string)"));
        EXPECT_GE(protocol.connector_registry_argument_from_end, 32u);
    }
    EXPECT_EQ(pt::findOriginProtocol(rpc::ptProtocolId(), rpc::PT_PROTOCOL_VERSION), nullptr);
    EXPECT_EQ(pt::findOriginProtocol(originProtocol().protocolId(), originProtocol().protocol_version + 1), nullptr);

    // This protocol's own announcement is understood too, so its dependencies are located the
    // same way.
    const chain::Address entity = makeAddressFromByte(0x55);
    const auto announced = pt::decodeAnnouncement(
        chain::bytesToHex(pt::abi::encodeTuple({pt::abi::uintComponent(2), pt::abi::stringComponent("own_condition"),
            pt::abi::addressComponent(entity), pt::abi::bytes32Component(bytes32OfFill(0xAA)),
            pt::abi::bytes32Component(bytes32OfFill(0xBB)), pt::abi::bytes32Component(bytes32OfFill(0xCC)), pt::abi::uintComponent(0)})),
        {pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE), wordOfAddress(chain::addressToHex(OWNER))});
    ASSERT_TRUE(announced.has_value());
    EXPECT_EQ(announced->kind, pt::EntityKind::CONDITION);
    EXPECT_EQ(announced->name, "own_condition");
    EXPECT_EQ(announced->address, entity);
}

// EntityPublished names its sender as owner and carries the salt; EntityImported names the
// entity, its owner and the registry that deployed it. Both read as Added rows.
TEST(RegistryImport, DecodesPublishedAndImportedEvents)
{
    events::PTEventDecoder decoder;
    const chain::Address entity = makeAddressFromByte(0x55);

    events::RawChainLog published = makeDecodedEvent(10, 0, 0, 0x10, 0x11, events::EventType::TRANSFORMATION_ADDED).raw;
    published.topics = {pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE), wordOfAddress(chain::addressToHex(OWNER)), std::nullopt, std::nullopt};
    published.data_hex = chain::bytesToHex(pt::abi::encodeTuple({
        pt::abi::uintComponent(1), pt::abi::stringComponent("published_tf"), pt::abi::addressComponent(entity),
        pt::abi::bytes32Component(bytes32OfFill(0xAA)), pt::abi::bytes32Component(bytes32OfFill(0xBB)),
        pt::abi::bytes32Component(bytes32OfFill(0xCC)), pt::abi::uintComponent(7)}));
    const auto decoded = decoder.decode(published);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->event_type, events::EventType::TRANSFORMATION_ADDED);
    EXPECT_EQ(decoded->name, "published_tf");
    EXPECT_EQ(decoded->owner, chain::addressToHex(OWNER));
    EXPECT_EQ(decoded->caller, chain::addressToHex(OWNER));
    EXPECT_EQ(decoded->entity_address, chain::addressToHex(entity));
    EXPECT_EQ(decoded->content_hash, chain::bytes32ToHex(bytes32OfFill(0xAA)));
    EXPECT_EQ(decoded->runtime_code_hash, chain::bytes32ToHex(bytes32OfFill(0xCC)));

    // A second indexed topic is not this event's layout.
    events::RawChainLog extra_topic = published;
    extra_topic.topics[2] = wordOfAddress(chain::addressToHex(OWNER));
    EXPECT_FALSE(decoder.decode(extra_topic).has_value());

    const events::DecodedEvent imported = importedEvent(pt::EntityKind::CONNECTOR, "imported_connector", entity, 0);
    EXPECT_EQ(imported.event_type, events::EventType::CONNECTOR_ADDED);
    EXPECT_EQ(imported.entity_kind, pt::EntityKind::CONNECTOR);
    EXPECT_EQ(imported.name, "imported_connector");
    EXPECT_EQ(imported.owner, chain::addressToHex(OWNER));
    EXPECT_EQ(imported.entity_address, chain::addressToHex(entity));
    EXPECT_FALSE(imported.content_hash.has_value());
}

TEST(RegistryImport, StoresOriginEntitiesAndPinsPerSource)
{
    asio::io_context io;
    registry::Registry registry(io);
    const chain::Address connector = makeAddressFromByte(0x60);
    const registry::OriginEntity entity{.kind = pt::EntityKind::CONNECTOR, .name = "pinned_connector", .address = connector,
        .origin = ORIGIN, .protocol_id = originProtocol().protocolId(), .protocol_version = originProtocol().protocol_version,
        .runtime_code_hash = chain::bytes32ToHex(bytes32OfFill(0x01)), .definition = "{\"connector\":{}}"};
    ASSERT_TRUE(runAw(io, registry.putOriginEntity("source_a", entity)));
    const std::vector<pt::DependencyPin> pins{
        {.kind = pt::EntityKind::TRANSFORMATION, .name = "pinned_tf", .address = makeAddressFromByte(0x61)},
        {.kind = pt::EntityKind::CONNECTOR, .name = "pinned_composite", .address = makeAddressFromByte(0x62)}};
    ASSERT_TRUE(runAw(io, registry.putDependencyPins("source_a", connector, pins)));

    const auto read = runAw(io, registry.getOriginEntity("source_a", connector));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read->kind, entity.kind);
    EXPECT_EQ(read->name, entity.name);
    EXPECT_EQ(read->origin, entity.origin);
    EXPECT_EQ(read->protocol_id, entity.protocol_id);
    EXPECT_EQ(read->protocol_version, entity.protocol_version);
    EXPECT_EQ(read->runtime_code_hash, entity.runtime_code_hash);
    EXPECT_EQ(read->definition, entity.definition);
    const auto read_pins = runAw(io, registry.getDependencyPins("source_a", connector));
    ASSERT_TRUE(read_pins.has_value());
    ASSERT_EQ(read_pins->size(), 2u);
    EXPECT_EQ(read_pins->at(0).name, "pinned_composite");
    EXPECT_EQ(read_pins->at(0).address, makeAddressFromByte(0x62));
    EXPECT_EQ(read_pins->at(1).name, "pinned_tf");

    // Each source keeps its own.
    EXPECT_FALSE(runAw(io, registry.getOriginEntity("source_b", connector)).has_value());
    const auto other_pins = runAw(io, registry.getDependencyPins("source_b", connector));
    ASSERT_TRUE(other_pins.has_value());
    EXPECT_TRUE(other_pins->empty());
}

// An origin connector's pins are what its constructor resolved: composites, bindings and the
// condition from its getters, transformations from the storage array its protocol names.
TEST(RegistryImport, ReadsTheDependenciesAnOriginConnectorPinned)
{
    asio::io_context io;
    auto node = std::make_shared<FakeNode>();
    const chain::Address connector = makeAddressFromByte(0x60);
    const chain::Address composite = makeAddressFromByte(0x62);
    const chain::Address binding = makeAddressFromByte(0x63);
    const chain::Address condition = makeAddressFromByte(0x64);
    const chain::Address first_tf = makeAddressFromByte(0x65);
    const chain::Address second_tf = makeAddressFromByte(0x66);

    Connector definition;
    definition.set_name("pinned_connector");
    definition.set_condition_name("pinned_condition");
    Dimension * scalar = definition.add_dimensions();
    scalar->add_transformations()->set_name("first_tf");
    scalar->add_transformations()->set_name("second_tf");
    Dimension * composed = definition.add_dimensions();
    composed->set_composite("pinned_composite");
    (*composed->mutable_bindings())["0"] = "pinned_binding";
    composed->add_transformations()->set_name("first_tf");
    storeTransformations(*node, connector, {{first_tf, second_tf}, {first_tf}});

    node->call_override = [&](const json & request) -> std::string
    {
        const json call = request.at("params").at(0);
        if(chain::normalizeHex(call.value("to", "")) != chain::addressToHex(connector)) return {};
        const std::string data = call.value("data", "");
        if(data.starts_with(selectorOf("getComposite(uint32)"))) return rpcResult(request, wordOfAddress(chain::addressToHex(composite)));
        if(data.starts_with(selectorOf("getBindingComposite(uint32,uint32)"))) return rpcResult(request, wordOfAddress(chain::addressToHex(binding)));
        if(data.starts_with(selectorOf("getCondition()"))) return rpcResult(request, wordOfAddress(chain::addressToHex(condition)));
        return {};
    };
    const auto client = makeClient(node);

    const auto pins = runAw(io, rpc::readConnectorPins(*client, originProtocol(), connector, definition, 30));
    ASSERT_TRUE(pins.has_value()) << pins.error().message;
    const auto pinned = [&](const pt::EntityKind kind, const std::string & name) -> std::optional<chain::Address>
    {
        for(const pt::DependencyPin & pin : *pins)
        {
            if(pin.kind == kind && pin.name == name) return pin.address;
        }
        return std::nullopt;
    };
    EXPECT_EQ(pins->size(), 5u);
    EXPECT_EQ(pinned(pt::EntityKind::CONNECTOR, "pinned_composite"), composite);
    EXPECT_EQ(pinned(pt::EntityKind::CONNECTOR, "pinned_binding"), binding);
    EXPECT_EQ(pinned(pt::EntityKind::CONDITION, "pinned_condition"), condition);
    EXPECT_EQ(pinned(pt::EntityKind::TRANSFORMATION, "first_tf"), first_tf);
    EXPECT_EQ(pinned(pt::EntityKind::TRANSFORMATION, "second_tf"), second_tf);

    // Storage that disagrees with the definition is not a pin set.
    storeTransformations(*node, connector, {{first_tf}, {first_tf}});
    EXPECT_FALSE(runAw(io, rpc::readConnectorPins(*client, originProtocol(), connector, definition, 30)).has_value());
    // Nor is one name pinned at two addresses.
    storeTransformations(*node, connector, {{first_tf, second_tf}, {second_tf}});
    EXPECT_FALSE(runAw(io, rpc::readConnectorPins(*client, originProtocol(), connector, definition, 30)).has_value());
}

// An origin publication is located by its code's creation block, and its creation code is the
// one in the origin protocol's publish call whose CREATE2 address is the entity's.
TEST(RegistryImport, RecoversAnOriginPublication)
{
    asio::io_context io;
    auto node = std::make_shared<FakeNode>();
    const OriginTransformation tf = publishOriginTransformation(*node, "recovered_tf", 0x01, 0, 10);
    const auto client = makeClient(node);

    const auto recovered = runAw(io, rpc::recoverOriginPublication(*client, originProtocol(), ORIGIN, pt::EntityKind::TRANSFORMATION, tf.name, tf.address, 30));
    ASSERT_TRUE(recovered.has_value()) << recovered.error().message;
    ASSERT_TRUE(recovered->has_value());
    EXPECT_EQ((**recovered).location.block_number, 10);
    EXPECT_EQ((**recovered).creation_code, std::optional(tf.creation_code));
    EXPECT_EQ(chain::bytesToHex((**recovered).runtime_code), tf.runtime_hex);

    // A transaction that does not carry the call: the publication is found, its code is not.
    node->addTransaction(hexBytes(0x01, 32), hexBytes(10, 32), {0x12, 0x34});
    const auto without_code = runAw(io, rpc::recoverOriginPublication(*client, originProtocol(), ORIGIN, pt::EntityKind::TRANSFORMATION, tf.name, tf.address, 30));
    ASSERT_TRUE(without_code.has_value());
    ASSERT_TRUE(without_code->has_value());
    EXPECT_FALSE((**without_code).creation_code.has_value());

    // Another registry's log is not this entity's publication.
    const auto elsewhere = runAw(io, rpc::recoverOriginPublication(
        *client, originProtocol(), makeAddressFromByte(0xB1), pt::EntityKind::TRANSFORMATION, tf.name, tf.address, 30));
    ASSERT_TRUE(elsewhere.has_value());
    ASSERT_TRUE(elsewhere->has_value());
    EXPECT_FALSE((**elsewhere).creation_code.has_value());
}

// An imported origin connector is recorded with the dependency it pinned, not with the
// entity its name resolves to today: here its transformation was cleared and republished
// after the connector, and the name was imported at the new address.
TEST(RegistryImport, ProjectsImportsWithTheDependenciesTheConnectorPinned)
{
    asio::io_context io;
    auto node = std::make_shared<FakeNode>();
    const std::string source_id = std::format("eip155:{}:{}", CHAIN_ID, REGISTRY_ADDRESS);

    const OriginTransformation pinned_tf = publishOriginTransformation(*node, "rebound_tf", 0x01, 0, 10);
    const OriginTransformation current_tf = publishOriginTransformation(*node, "rebound_tf", 0x02, 2, 20);

    ConnectorRecord connector_record;
    connector_record.set_owner(chain::addressToHex(OWNER));
    connector_record.mutable_connector()->set_name("pinned_connector");
    connector_record.mutable_connector()->add_dimensions()->add_transformations()->set_name("rebound_tf");
    const std::vector<std::uint8_t> connector_code{0x60, 0x80, 0x60, 0x40, 0x52, 0x03};
    const evmc::bytes32 connector_content = bytes32OfFill(0x03);
    const chain::Address connector = pt::predictEntityAddress(ORIGIN,
        pt::Publication{.kind = pt::EntityKind::CONNECTOR, .name = "pinned_connector", .content_hash = connector_content,
            .salt = evmc::bytes32{std::uint64_t{1}}},
        OWNER, connector_code);
    node->addTransaction(hexBytes(0x03, 32), hexBytes(15, 32),
        encodeOriginPublishConnectorCall(connector_code, "pinned_connector", OWNER, connector_content, 1));
    node->code_created_at[chain::addressToHex(connector)] = 15;
    node->code_by_address[chain::addressToHex(connector)] = "0x6003";
    const auto added = encodeConnectorAddedForTest(connector_record, connector);
    node->logs_by_block_number[15].push_back(logJson(added.data_hex, added.topics_hex, hexBytes(0x03, 32), hexBytes(15, 32), 15, 0));
    storeTransformations(*node, connector, {{pinned_tf.address}});

    // The connector's format, as the registry computes it for this definition.
    evmc::bytes32 format_hash{};
    {
        registry::Registry scratch(io);
        TransformationRecord transformation;
        transformation.set_owner(chain::addressToHex(OWNER));
        transformation.mutable_transformation()->set_name("rebound_tf");
        ASSERT_TRUE(runAw(io, scratch.addTransformation(makeAddressFromByte(0x01), transformation)));
        ASSERT_TRUE(runAw(io, scratch.addConnector(makeAddressFromByte(0x02), connector_record)));
        const auto computed = runAw(io, scratch.getFormatHash("pinned_connector"));
        ASSERT_TRUE(computed.has_value());
        format_hash = *computed;
    }
    node->call_override = [&](const json & request) -> std::string
    {
        const json call = request.at("params").at(0);
        const std::string to = chain::normalizeHex(call.value("to", ""));
        const std::string data = call.value("data", "");
        if(to == chain::addressToHex(ORIGIN) && data.starts_with(selectorOf("protocolId()")))
        {
            return rpcResult(request, originProtocol().protocolId());
        }
        if(to == chain::addressToHex(ORIGIN) && data.starts_with(selectorOf("protocolVersion()")))
        {
            return rpcResult(request, wordOfUint(originProtocol().protocol_version));
        }
        if(data.starts_with(selectorOf("contentHash()")))
        {
            if(to == chain::addressToHex(current_tf.address)) return rpcResult(request, chain::bytes32ToHex(current_tf.content_hash));
            if(to == chain::addressToHex(connector)) return rpcResult(request, chain::bytes32ToHex(connector_content));
        }
        if(data.starts_with(selectorOf("getArgsCount()"))) return rpcResult(request, wordOfUint(0));
        if(data.starts_with(selectorOf("getFormatHash()"))) return rpcResult(request, chain::bytes32ToHex(format_hash));
        return {};
    };

    const auto paths = makeTempEventsPaths("registry_import_pins");
    events::SQLiteHotStore store(paths.hot_db);
    const events::ChainBlockInfo block = makeBlockInfo(30, hexBytes(0x30, 32), hexBytes(0x29, 32), 1'700'000'500, 1'700'000'501'000);
    ASSERT_TRUE(awaitIngestBatchForSource(io, store, source_id, {
        importedEvent(pt::EntityKind::TRANSFORMATION, "rebound_tf", current_tf.address, 0),
        importedEvent(pt::EntityKind::CONNECTOR, "pinned_connector", connector, 1)}, {block}, 31, 1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinalityForSource(io, store, source_id, 200, 30, 30, 1'700'000'502'000));

    registry::Registry registry(io);
    registry::RegistryProjector projector(store, registry, asio::make_strand(io), {}, makeClient(node));
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'503'000)), 2u);

    const auto transformation = runAw(io, registry.getEntityLocation(pt::EntityKind::TRANSFORMATION, "rebound_tf"));
    ASSERT_TRUE(transformation.has_value());
    EXPECT_EQ(transformation->address, current_tf.address);
    const auto imported_connector = runAw(io, registry.getConnectorRecordHandle("pinned_connector"));
    ASSERT_TRUE(imported_connector && *imported_connector);
    EXPECT_EQ(chain::normalizeHex((**imported_connector).owner()), chain::addressToHex(OWNER));
    EXPECT_EQ(runAw(io, registry.getFormatHash("pinned_connector")), std::optional(format_hash));

    // The connector keeps calling the transformation it pinned, recorded with its code.
    const auto pins = runAw(io, registry.getDependencyPins(source_id, connector));
    ASSERT_TRUE(pins.has_value());
    ASSERT_EQ(pins->size(), 1u);
    EXPECT_EQ(pins->front().name, "rebound_tf");
    EXPECT_EQ(pins->front().address, pinned_tf.address);
    const auto pinned = runAw(io, registry.getOriginEntity(source_id, pinned_tf.address));
    ASSERT_TRUE(pinned.has_value());
    EXPECT_EQ(pinned->origin, ORIGIN);
    EXPECT_EQ(pinned->runtime_code_hash, chain::bytes32ToHex(chain::keccakBytes(*evmc::from_hex(pinned_tf.runtime_hex))));
    EXPECT_EQ(runAw(io, registry.getChainCreationCode(source_id, pinned_tf.address)), std::optional(pinned_tf.creation_code));
    EXPECT_EQ(runAw(io, registry.getChainCreationCode(source_id, current_tf.address)), std::optional(current_tf.creation_code));
    EXPECT_EQ(runAw(io, registry.getChainCreationCode(source_id, connector)), std::optional(connector_code));
    const auto connector_entity = runAw(io, registry.getOriginEntity(source_id, connector));
    ASSERT_TRUE(connector_entity.has_value());
    EXPECT_FALSE(connector_entity->definition.empty());
}

namespace
{
    // The first string argument of a call to a single-string function.
    std::string stringArgumentOf(const std::string & data_hex)
    {
        const auto bytes = evmc::from_hex(data_hex);
        if(!bytes || bytes->size() < 4) return {};
        const std::uint8_t * arguments = bytes->data() + 4;
        const std::size_t size = bytes->size() - 4;
        const auto offset = chain::readWordAsSizeT(arguments, size, 0);
        const auto name = offset ? chain::decodeAbiString(arguments, size, *offset) : std::nullopt;
        return name.value_or("");
    }
}

// The import copies every entry of the origin registry that still exists at the snapshot
// and can be replayed exactly, and reports the ones it leaves out.
TEST(RegistryImport, ImportsTheReplayableEntriesOfAnOriginRegistry)
{
    asio::io_context io;
    auto node = std::make_shared<FakeNode>();
    const OriginTransformation kept = publishOriginTransformation(*node, "kept_tf", 0x01, 0, 10);
    const OriginTransformation relayed = publishOriginTransformation(*node, "relayed_tf", 0x02, 1, 12);
    const OriginTransformation cleared = publishOriginTransformation(*node, "cleared_tf", 0x03, 2, 14);
    // A relay built the publish call on chain: its transaction carries none.
    node->addTransaction(hexBytes(0x02, 32), hexBytes(12, 32), {0x12, 0x34});

    const std::map<std::string, chain::Address> entries{{"kept_tf", kept.address}, {"relayed_tf", relayed.address}};
    node->call_override = [&](const json & request) -> std::string
    {
        const json call = request.at("params").at(0);
        if(chain::normalizeHex(call.value("to", "")) != chain::addressToHex(ORIGIN)) return {};
        const std::string data = call.value("data", "");
        if(data.starts_with(selectorOf("protocolId()"))) return rpcResult(request, originProtocol().protocolId());
        if(data.starts_with(selectorOf("protocolVersion()"))) return rpcResult(request, wordOfUint(originProtocol().protocol_version));
        if(data.starts_with(selectorOf("getEntityOwner(uint8,string)"))) return rpcResult(request, wordOfAddress(chain::addressToHex(OWNER)));
        const auto entry = entries.find(stringArgumentOf(data));
        if(data.starts_with(selectorOf("containsTransformation(string)"))) return rpcResult(request, wordOfUint(entry != entries.end()));
        if(data.starts_with(selectorOf("getTransformation(string)")) && entry != entries.end())
        {
            return rpcResult(request, wordOfAddress(chain::addressToHex(entry->second)));
        }
        return {};
    };
    node->on_send = [&node](const std::string & raw_tx)
    {
        const std::string tx_hash = publish::transactionHash(raw_tx);
        node->receipts_by_hash[chain::normalizeHex(tx_hash)] = json{
            {"status", "0x1"}, {"transactionHash", tx_hash}, {"blockNumber", chain::toHexQuantity(31)},
            {"blockHash", hexBytes(0x31, 32)}, {"gasUsed", "0x5208"}, {"logs", json::array()}};
    };
    const auto client = makeClient(node);
    const auto deployer = makeOwnerSigner();
    publish::DeploymentManifest manifest = makeManifest();
    manifest.owner = chain::addressToHex(deployer->address());

    const auto report = runAw(io, publish::importRegistry(*client, *deployer, manifest, publish::RegistryImportConfig{
        .origin = ORIGIN, .from_block = 10, .snapshot_block = 30, .log_batch_blocks = 1, .batch_size = 10},
        publish::DeployConfig{.receipt_deadline_ms = 1'000, .receipt_poll_interval_ms = 1}));
    ASSERT_TRUE(report.has_value()) << report.error();
    EXPECT_EQ(report->snapshot_block, 30);
    EXPECT_EQ(report->imported, 1u);
    EXPECT_EQ(report->already_registered, 0u);
    ASSERT_EQ(report->excluded.size(), 1u);
    EXPECT_NE(report->excluded.front().find("relayed_tf"), std::string::npos);

    ASSERT_EQ(node->sent_raw_transactions.size(), 1u);
    const auto sent = publish::decodeSignedTransaction(node->sent_raw_transactions.front());
    ASSERT_TRUE(sent.has_value());
    EXPECT_EQ(sent->transaction.to, evmc::from_hex<chain::Address>(REGISTRY_ADDRESS));
    const std::vector<std::uint8_t> selector = chain::constructSelector("importEntities((uint8,string,address,address,address)[])");
    ASSERT_GE(sent->transaction.data.size(), 4u);
    EXPECT_TRUE(std::equal(selector.begin(), selector.end(), sent->transaction.data.begin()));
    const auto carries = [&](const chain::Address & address)
    {
        return std::search(sent->transaction.data.begin(), sent->transaction.data.end(),
            address.bytes, address.bytes + 20) != sent->transaction.data.end();
    };
    EXPECT_TRUE(carries(kept.address));
    EXPECT_TRUE(carries(ORIGIN));
    EXPECT_FALSE(carries(relayed.address));
    EXPECT_FALSE(carries(cleared.address));

    // A registry of a protocol that is not an origin protocol, here this backend's own, is
    // refused before anything is read.
    const auto foreign = runAw(io, publish::importRegistry(*client, *deployer, manifest, publish::RegistryImportConfig{
        .origin = makeAddressFromByte(0xB1), .snapshot_block = 30}));
    EXPECT_FALSE(foreign.has_value());

    // Opening publishing is one call of the deployment owner.
    ASSERT_TRUE(runAw(io, publish::openPublishing(*client, *deployer, manifest,
        publish::DeployConfig{.receipt_deadline_ms = 1'000, .receipt_poll_interval_ms = 1})).has_value());
    ASSERT_EQ(node->sent_raw_transactions.size(), 2u);
    const auto opened = publish::decodeSignedTransaction(node->sent_raw_transactions.back());
    ASSERT_TRUE(opened.has_value());
    EXPECT_EQ(opened->transaction.data, chain::constructSelector("openPublishing()"));
    publish::DeploymentManifest foreign_owner = manifest;
    foreign_owner.owner = hexAddress(0x77);
    EXPECT_FALSE(runAw(io, publish::openPublishing(*client, *deployer, foreign_owner)).has_value());
}
