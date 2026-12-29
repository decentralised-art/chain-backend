#include "unit-tests.hpp"
#include "events_test_harness.hpp"
#include "events_sql_assertions.hpp"
#include "fake_eth_node.hpp"

#include "registry_projector.hpp"
#include "registry_events.hpp"

#include <string>
#include <map>
#include <tuple>
#include <vector>

using namespace dcn;
using namespace dcn::tests;
using namespace dcn::tests::events_harness;

namespace
{
    class ArtifactReplica final : public rpc::IHttpClient
    {
    public:
        std::string bytes;
        rpc::Endpoint source{.tls=false,.host="replica.invalid",.port="80",.target="/"};
        asio::awaitable<std::expected<rpc::HttpResponse,rpc::RpcError>> request(
            std::string_view method,std::string target,std::string body,std::string_view) override
        {
            EXPECT_EQ(method,"GET");
            EXPECT_TRUE(target.starts_with("/artifact/0x"));
            EXPECT_TRUE(body.empty());
            co_return rpc::HttpResponse{.status=bytes.empty() ? 404 : 200,.body=bytes};
        }
        const rpc::Endpoint & endpoint() const override { return source; }
        void cancel() override {}
    };

    template<class AwaitableT>
    auto runAw(asio::io_context & io, AwaitableT aw)
    {
        auto future = asio::co_spawn(io, std::move(aw), asio::use_future);
        io.restart();
        io.run();
        return future.get();
    }

    pt::ArtifactBundle bundleOf(
        const pt::EntityKind kind,
        const std::string & name,
        const std::string & definition_json,
        const std::string & sol_src,
        const std::string & generated,
        const std::string & seed,
        std::vector<pt::ArtifactDependency> dependencies = {})
    {
        return pt::ArtifactBundle{
            .kind = kind,
            .name = name,
            .definition = json::parse(definition_json),
            .sol_src = sol_src,
            .generated_solidity = generated,
            .pt_revision = chain::bytes32ToHex(chain::keccakString(seed)),
            .solc_version = "0.8.30+" + seed,
            .imports = pt::artifactImports(generated),
            .dependencies = std::move(dependencies)};
    }

    // The artifact of a transformation `name` returning its input; `seed` stands for the build,
    // so the same definition can be built into other code.
    pt::ArtifactBundle transformationBundle(const std::string & name, const std::string & seed = "build")
    {
        TransformationRecord record;
        record.set_author(hexAddress(0x42));
        record.mutable_transformation()->set_name(name);
        record.mutable_transformation()->set_sol_src("return x;");
        const auto generated = constructTransformationSolidityCode(record.transformation());
        const auto definition = parse::parseToJson(record, parse::use_protobuf);
        if(!generated || !definition) throw std::runtime_error("cannot build the transformation artifact");
        return bundleOf(pt::EntityKind::TRANSFORMATION, name, *definition, "return x;", generated->code, seed);
    }

    // The EntityPublished row the local registry logs for the entity `bundle` describes, at
    // `block_number`, with its artifact retained by `registry` so the row can be hydrated.
    events::DecodedEvent localPublication(
        asio::io_context & io,
        registry::Registry & registry,
        const pt::ArtifactBundle & bundle,
        const std::int64_t block_number,
        const std::uint8_t block_hash_byte)
    {
        const auto bytes = pt::encodeArtifactBundle(bundle);
        if(!bytes) throw std::runtime_error(bytes.error());
        const std::string content_hash = pt::artifactContentHash(*bytes);
        if(!runAw(io, registry.putArtifact(content_hash, *bytes))) throw std::runtime_error("cannot retain the artifact");

        const auto event_type = bundle.kind == pt::EntityKind::CONNECTOR ? events::EventType::CONNECTOR_ADDED
            : bundle.kind == pt::EntityKind::TRANSFORMATION ? events::EventType::TRANSFORMATION_ADDED
            : events::EventType::CONDITION_ADDED;
        events::DecodedEvent event = makeDecodedEvent(
            block_number, 0, 1, block_hash_byte, static_cast<std::uint8_t>(block_hash_byte + 1), event_type);
        event.raw.topics[1] = addressTopic(makeAddressFromByte(0x42));
        event.raw.data_hex = encodePublishedEventData(bundle.kind, bundle.name, makeAddressFromByte(0x43));
        event.name = bundle.name;
        event.author = hexAddress(0x42);
        event.entity_kind = bundle.kind;
        event.content_hash = content_hash;
        return event;
    }
}

TEST(RegistryProjection, CompactPublicationRecoversFromReplicaAndRetriesUnavailableOrTamperedArtifacts)
{
    using namespace dcn::tests::fake_eth;
    const auto paths=makeTempEventsPaths("compact_artifact_recovery");
    asio::io_context io;
    evm::EVM compiler(io,EVMC_SHANGHAI,DECENTRALISED_ART_TEST_SOLC_PATH,DECENTRALISED_ART_TEST_PT_PATH);
    io.run();
    TransformationRecord record;
    record.set_author(chain::addressToHex(makeAddressFromByte(0x42)));
    record.mutable_transformation()->set_name("ReplicaTransform");
    record.mutable_transformation()->set_sol_src("return x + 1;");
    const auto prepared=runAw(io,loader::prepareTransformationPublication(compiler,record,paths.root));
    ASSERT_TRUE(prepared);
    const auto publication=prepared->publication;
    const auto registry_address=*evmc::from_hex<chain::Address>(REGISTRY_ADDRESS);
    const auto entity=pt::predictEntityAddress(registry_address,publication.kind,publication.name,prepared->creation_code);
    // The node serves the runtime the registry deploys.
    ASSERT_TRUE(runAw(io,compiler.addAccount(prepared->author,evm::DEFAULT_GAS_LIMIT)));
    ASSERT_TRUE(runAw(io,compiler.setGas(prepared->author,evm::DEFAULT_GAS_LIMIT)));
    const auto deployed=runAw(io,compiler.execute(prepared->author,compiler.getRegistryAddress(),
        pt::encodePublishCall(prepared->creation_code,publication),evm::DEFAULT_GAS_LIMIT,0));
    ASSERT_TRUE(deployed);
    const auto deployed_address=chain::readAddressWord(*deployed);
    ASSERT_TRUE(deployed_address);
    const auto runtime=runAw(io,compiler.getCode(*deployed_address));
    auto node=std::make_shared<FakeNode>();
    node->code=chain::bytesToHex(runtime);
    const std::string source_id=std::format("eip155:{}:{}",CHAIN_ID,REGISTRY_ADDRESS);
    events::RawChainLog raw=makeDecodedEvent(100,0,1,0xAA,0xBB,events::EventType::TRANSFORMATION_ADDED).raw;
    raw.source_id=source_id;
    raw.address=REGISTRY_ADDRESS;
    // The event alone proves the creation code rebuilt from the artifact: no transaction is read.
    raw.topics={pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE),wordOfAddress(chain::addressToHex(prepared->author)),
        std::nullopt,std::nullopt};
    raw.data_hex=chain::bytesToHex(pt::abi::encodeTuple({pt::abi::uintComponent(1),pt::abi::stringComponent(publication.name),
        pt::abi::addressComponent(entity),pt::abi::bytes32Component(publication.content_hash)}));
    events::PTEventDecoder decoder;
    const auto decoded=decoder.decode(raw);
    ASSERT_TRUE(decoded);
    events::SQLiteHotStore store(paths.hot_db);
    const auto block=makeBlockInfo(100,raw.block_hash,hexBytes(0x91,32),1'700'000'500,1'700'000'501'000);
    ASSERT_TRUE(awaitIngestBatchForSource(io,store,source_id,{*decoded},{block},101,1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinalityForSource(io,store,source_id,200,100,100,1'700'000'502'000));
    auto replica=std::make_shared<ArtifactReplica>();
    const auto db=(paths.root/"registry.sqlite").string();
    {
        registry::Registry recovered(io,db);
        registry::RegistryProjector projector(store,recovered,asio::make_strand(io),{},makeClient(node),replica,&compiler);
        EXPECT_EQ(runAw(io,projector.projectBatch(10,1'700'000'503'000)),0u);
        EXPECT_FALSE(runAw(io,recovered.hasTransformation(record.transformation().name())));
        replica->bytes=prepared->artifact_bytes+" ";
        EXPECT_EQ(runAw(io,projector.projectBatch(10,1'700'000'504'000)),0u);
        EXPECT_FALSE(runAw(io,recovered.getArtifact(prepared->content_hash)));
        replica->bytes=prepared->artifact_bytes;
        EXPECT_EQ(runAw(io,projector.projectBatch(10,1'700'000'505'000)),1u);
        const auto restored=runAw(io,recovered.getTransformationRecordHandle(record.transformation().name()));
        ASSERT_TRUE(restored);
        EXPECT_EQ((**restored).transformation().name(),record.transformation().name());
        EXPECT_EQ(chain::normalizeHex((**restored).author()),chain::normalizeHex(record.author()));
        EXPECT_TRUE((**restored).transformation().sol_src().empty());
        EXPECT_EQ(runAw(io,recovered.getArtifact(prepared->content_hash)),std::optional(prepared->artifact_bytes));
        // The deployed runtime code, by content hash, and the creation code rebuilt from the
        // artifact are kept, so simulation can replay the entity.
        EXPECT_EQ(runAw(io,recovered.getRuntimeCode(prepared->content_hash)),std::optional(runtime));
        EXPECT_TRUE(runAw(io,recovered.hasChainCreationCode(source_id,entity)));
    }
    registry::Registry reopened(io,db);
    EXPECT_EQ(runAw(io,reopened.getArtifact(prepared->content_hash)),std::optional(prepared->artifact_bytes));
}

// Anyone can resend an author's publication from their own account. The chain is the source of
// truth: the copy is projected with the author the registry recorded, not the one the artifact names.
TEST(RegistryProjection, ChainPublicationSentByAnotherAccountIsProjectedWithTheChainsAuthor)
{
    using namespace dcn::tests::fake_eth;
    const auto paths=makeTempEventsPaths("chain_copied_publication");
    asio::io_context io;
    evm::EVM compiler(io,EVMC_SHANGHAI,DECENTRALISED_ART_TEST_SOLC_PATH,DECENTRALISED_ART_TEST_PT_PATH);
    io.run();
    TransformationRecord record;
    record.set_author(chain::addressToHex(makeAddressFromByte(0x42)));
    record.mutable_transformation()->set_name("CopiedTransform");
    record.mutable_transformation()->set_sol_src("return x + 2;");
    const auto prepared=runAw(io,loader::prepareTransformationPublication(compiler,record,paths.root));
    ASSERT_TRUE(prepared);
    const auto publication=prepared->publication;
    const auto entity=pt::predictEntityAddress(*evmc::from_hex<chain::Address>(REGISTRY_ADDRESS),
        publication.kind,publication.name,prepared->creation_code);
    const auto copier=makeAddressFromByte(0x43);
    ASSERT_TRUE(runAw(io,compiler.addAccount(copier,evm::DEFAULT_GAS_LIMIT)));
    ASSERT_TRUE(runAw(io,compiler.setGas(copier,evm::DEFAULT_GAS_LIMIT)));
    const auto deployed=runAw(io,compiler.execute(copier,compiler.getRegistryAddress(),
        pt::encodePublishCall(prepared->creation_code,publication),evm::DEFAULT_GAS_LIMIT,0));
    ASSERT_TRUE(deployed);
    const auto deployed_address=chain::readAddressWord(*deployed);
    ASSERT_TRUE(deployed_address);
    auto node=std::make_shared<FakeNode>();
    node->code=chain::bytesToHex(runAw(io,compiler.getCode(*deployed_address)));

    const std::string source_id=std::format("eip155:{}:{}",CHAIN_ID,REGISTRY_ADDRESS);
    events::RawChainLog raw=makeDecodedEvent(100,0,1,0xAA,0xBB,events::EventType::TRANSFORMATION_ADDED).raw;
    raw.source_id=source_id;
    raw.address=REGISTRY_ADDRESS;
    raw.topics={pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE),wordOfAddress(chain::addressToHex(copier)),
        std::nullopt,std::nullopt};
    raw.data_hex=chain::bytesToHex(pt::abi::encodeTuple({pt::abi::uintComponent(1),pt::abi::stringComponent(publication.name),
        pt::abi::addressComponent(entity),pt::abi::bytes32Component(publication.content_hash)}));
    events::PTEventDecoder decoder;
    const auto decoded=decoder.decode(raw);
    ASSERT_TRUE(decoded);
    events::SQLiteHotStore store(paths.hot_db);
    const auto block=makeBlockInfo(100,raw.block_hash,hexBytes(0x91,32),1'700'000'500,1'700'000'501'000);
    ASSERT_TRUE(awaitIngestBatchForSource(io,store,source_id,{*decoded},{block},101,1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinalityForSource(io,store,source_id,200,100,100,1'700'000'502'000));

    auto replica=std::make_shared<ArtifactReplica>();
    replica->bytes=prepared->artifact_bytes;
    registry::Registry registry(io,(paths.root/"registry.sqlite").string());
    registry::RegistryProjector projector(store,registry,asio::make_strand(io),{.max_attempts=1},
        makeClient(node),replica,&compiler);
    EXPECT_EQ(runAw(io,projector.projectBatch(10,1'700'000'503'000)),1u);
    EXPECT_TRUE(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT,10).empty());
    EXPECT_TRUE(runAw(io,registry.hasChainCreationCode(source_id,entity)));
    const auto projected=runAw(io,registry.getTransformationRecordHandle(publication.name));
    ASSERT_TRUE(projected);
    EXPECT_EQ(chain::normalizeHex((**projected).author()),chain::normalizeHex(chain::addressToHex(copier)));
}

// A published connector is a clone of the registry's connector implementation, which must be the
// implementation this server compiles. The clone args the implementation builds from the
// artifact's definition at the publication's block must yield the connector's CREATE2 address;
// until they do, the connector is not projected.
TEST(RegistryProjection, ChainConnectorIsProvenByTheCloneItsDefinitionBuilds)
{
    using namespace dcn::tests::fake_eth;
    const auto paths=makeTempEventsPaths("chain_connector_clone_proof");
    asio::io_context io;
    evm::EVM compiler(io,EVMC_SHANGHAI,DECENTRALISED_ART_TEST_SOLC_PATH,DECENTRALISED_ART_TEST_PT_PATH);
    io.run();
    ConnectorRecord record;
    record.set_author(chain::addressToHex(makeAddressFromByte(0x42)));
    record.mutable_connector()->set_name("ProvenConnector");
    record.mutable_connector()->add_dimensions();
    const auto prepared=runAw(io,loader::prepareConnectorPublication(compiler,record,paths.root));
    ASSERT_TRUE(prepared);
    const auto implementation=compiler.connectorContract();
    ASSERT_TRUE(implementation);

    const auto publication=prepared->publication;
    registry::Registry publisher(io);
    const auto local_entity = runAw(io, loader::deployConnector(compiler, publisher, record, paths.root, std::nullopt));
    ASSERT_TRUE(local_entity);
    const auto local_runtime = runAw(io, compiler.getCode(*local_entity));
    ASSERT_TRUE(pt::decodeConnectorClone(local_runtime));
    const std::vector<std::uint8_t> args(local_runtime.begin() + 45, local_runtime.end());
    const auto clone_code = pt::connectorCloneCode(makeAddressFromByte(0x66), args);
    const chain::Address entity=pt::predictEntityAddress(*evmc::from_hex<chain::Address>(REGISTRY_ADDRESS),publication.kind,
        publication.name,clone_code);
    auto node=std::make_shared<FakeNode>();
    node->code="0x6000";
    node->code_by_address[chain::addressToHex(entity)] =
        chain::bytesToHex(std::span<const std::uint8_t>(clone_code).subspan(10));
    node->connector_build_args=args;
    const std::string source_id=std::format("eip155:{}:{}",CHAIN_ID,REGISTRY_ADDRESS);
    events::RawChainLog raw=makeDecodedEvent(100,0,1,0xAA,0xBB,events::EventType::CONNECTOR_ADDED).raw;
    raw.source_id=source_id;
    raw.address=REGISTRY_ADDRESS;
    raw.topics={pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE),wordOfAddress(chain::addressToHex(prepared->author)),
        std::nullopt,std::nullopt};
    raw.data_hex=chain::bytesToHex(pt::abi::encodeTuple({pt::abi::uintComponent(0),pt::abi::stringComponent(publication.name),
        pt::abi::addressComponent(entity),pt::abi::bytes32Component(publication.content_hash)}));
    events::PTEventDecoder decoder;
    const auto decoded=decoder.decode(raw);
    ASSERT_TRUE(decoded);
    events::SQLiteHotStore store(paths.hot_db);
    const auto block=makeBlockInfo(100,raw.block_hash,hexBytes(0x91,32),1'700'000'500,1'700'000'501'000);
    ASSERT_TRUE(awaitIngestBatchForSource(io,store,source_id,{*decoded},{block},101,1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinalityForSource(io,store,source_id,200,100,100,1'700'000'502'000));
    auto replica=std::make_shared<ArtifactReplica>();
    replica->bytes=prepared->artifact_bytes;

    registry::Registry registry(io,(paths.root/"registry.sqlite").string());
    registry::RegistryProjector projector(store,registry,asio::make_strand(io),{},makeClient(node),replica,&compiler);
    // Another implementation than this server's.
    EXPECT_EQ(runAw(io,projector.projectBatch(10,1'700'000'503'000)),0u);
    EXPECT_FALSE(runAw(io,registry.hasConnector("ProvenConnector")));

    // The right implementation, building other args.
    node->code=chain::bytesToHex(implementation->runtime_code);
    node->connector_build_args={0x0B, 0xAD};
    EXPECT_EQ(runAw(io,projector.projectBatch(10,1'700'000'504'000)),0u);
    EXPECT_FALSE(runAw(io,registry.hasConnector("ProvenConnector")));

    node->connector_build_args=args;
    EXPECT_EQ(runAw(io,projector.projectBatch(10,1'700'000'505'000)),1u);
    EXPECT_TRUE(runAw(io,registry.hasConnector("ProvenConnector")));
    const auto location=runAw(io,registry.getEntityLocation(pt::EntityKind::CONNECTOR,"ProvenConnector"));
    ASSERT_TRUE(location);
    EXPECT_EQ(location->address,entity);
    EXPECT_EQ(runAw(io,registry.getArtifact(prepared->content_hash)),std::optional(prepared->artifact_bytes));
    EXPECT_EQ(runAw(io,registry.getChainCreationCode(source_id,entity)),
        std::optional(pt::connectorCloneCode(makeAddressFromByte(0x66),args)));
    EXPECT_EQ(runAw(io,registry.getChainCreationCode(source_id,makeAddressFromByte(0x66))),
        std::optional(implementation->creation_code));
    const auto build_selector = selectorOf("build(address,address,string,bytes32,bytes,string[])");
    for(const auto & params : node->calls)
    {
        const auto data = params[0]["data"].get<std::string>();
        if(data.starts_with(build_selector))
        {
            const auto bytes = evmc::from_hex(data);
            ASSERT_TRUE(bytes);
            EXPECT_EQ(chain::readAddressWord(bytes->data(), bytes->size(), 4), chain::Address{});
        }
    }
}

// A connector's pins are checked against the entities this projector archived from their own
// publications, by address: no name is resolved and no dependency is read from the chain. A
// connector whose dependencies are not projected yet is not projected either.
TEST(RegistryProjection, ConnectorPinsAreVerifiedAgainstArchivedDependencies)
{
    using namespace dcn::tests::fake_eth;
    const auto paths = makeTempEventsPaths("archived_clone_pins");
    asio::io_context io;
    evm::EVM compiler(io, EVMC_SHANGHAI, DECENTRALISED_ART_TEST_SOLC_PATH, DECENTRALISED_ART_TEST_PT_PATH);
    io.run();
    registry::Registry publisher(io);
    const auto author = makeAddressFromByte(0x42);
    TransformationRecord transformation;
    transformation.set_author(chain::addressToHex(author));
    transformation.mutable_transformation()->set_name("HistoricalStep");
    transformation.mutable_transformation()->set_sol_src("return x + 1;");
    const auto tx = runAw(io, loader::deployTransformation(compiler, publisher, transformation, paths.root, std::nullopt));
    ASSERT_TRUE(tx);
    const auto tx_build = runAw(io, loader::prepareTransformationPublication(compiler, transformation, paths.root));
    ASSERT_TRUE(tx_build);
    ConnectorRecord child;
    child.set_author(chain::addressToHex(author));
    child.mutable_connector()->set_name("HistoricalChild");
    child.mutable_connector()->add_dimensions()->add_transformations()->set_name("HistoricalStep");
    const auto child_address = runAw(io, loader::deployConnector(compiler, publisher, child, paths.root, std::nullopt));
    ASSERT_TRUE(child_address);
    const auto child_build = runAw(io, loader::prepareConnectorPublication(compiler, child, paths.root));
    ASSERT_TRUE(child_build);
    ConnectorRecord root;
    root.set_author(chain::addressToHex(author));
    root.mutable_connector()->set_name("HistoricalRoot");
    root.mutable_connector()->add_dimensions()->set_composite("HistoricalChild");
    const auto root_address = runAw(io, loader::deployConnector(compiler, publisher, root, paths.root, std::nullopt));
    ASSERT_TRUE(root_address);
    const auto root_build = runAw(io, loader::prepareConnectorPublication(compiler, root, paths.root));
    ASSERT_TRUE(root_build);
    const auto implementation = compiler.connectorContract();
    ASSERT_TRUE(implementation);
    const auto registry_hex = chain::addressToHex(compiler.getRegistryAddress());
    const std::string source_id = std::format("eip155:{}:{}", CHAIN_ID, registry_hex);

    // The node serves code and the connectors' build calls; any other call, a name lookup or an
    // identity read included, is refused.
    auto node = std::make_shared<FakeNode>();
    std::map<std::string, std::string> answers;
    std::vector<events::DecodedEvent> published;
    std::vector<events::ChainBlockInfo> blocks;
    for(const auto & [build, address, block] : {
        std::tuple{&*tx_build, *tx, 98}, std::tuple{&*child_build, *child_address, 99},
        std::tuple{&*root_build, *root_address, 100}})
    {
        const auto address_hex = chain::addressToHex(address);
        const auto runtime = runAw(io, compiler.getCode(address));
        node->code_by_address[address_hex] = chain::bytesToHex(runtime);
        if(build->connector)
        {
            const auto clone = pt::decodeConnectorClone(runtime);
            ASSERT_TRUE(clone);
            node->code_by_address[chain::addressToHex(clone->implementation)] = chain::bytesToHex(implementation->runtime_code);
            pt::DependencyAddresses pins;
            const auto bundle = pt::decodeArtifactBundle(build->artifact_bytes);
            ASSERT_TRUE(bundle);
            ASSERT_EQ(clone->dependencies.size(), bundle->dependencies.size());
            for(std::size_t i = 0; i < bundle->dependencies.size(); ++i)
                pins.emplace(pt::DependencyKey{bundle->dependencies[i].kind, bundle->dependencies[i].name}, clone->dependencies[i].second);
            const auto definition = encodeConnectorDefinition(*build->connector, pins);
            ASSERT_TRUE(definition);
            const auto call = pt::encodeConnectorBuildCall({}, author, build->publication, definition->bytes, definition->dependency_names);
            const auto rebuilt = runAw(io, compiler.execute(author, clone->implementation, call, evm::DEFAULT_GAS_LIMIT, 0));
            ASSERT_TRUE(rebuilt);
            answers[chain::addressToHex(clone->implementation) + ":" + chain::bytesToHex(call)] = chain::bytesToHex(*rebuilt);
        }
        const auto & publication = build->publication;
        auto raw = makeDecodedEvent(block, 0, 0, static_cast<std::uint8_t>(block + 1), static_cast<std::uint8_t>(block),
            events::EventType::CONNECTOR_ADDED).raw;
        raw.source_id = source_id;
        raw.address = registry_hex;
        raw.topics = {pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE), addressTopic(author), std::nullopt, std::nullopt};
        raw.data_hex = chain::bytesToHex(pt::abi::encodeTuple({pt::abi::uintComponent(static_cast<unsigned>(publication.kind)),
            pt::abi::stringComponent(publication.name), pt::abi::addressComponent(address),
            pt::abi::bytes32Component(publication.content_hash)}));
        const auto event = events::PTEventDecoder{}.decode(raw);
        ASSERT_TRUE(event);
        published.push_back(*event);
        blocks.push_back(makeBlockInfo(block, raw.block_hash, hexBytes(static_cast<std::uint8_t>(block), 32),
            1'700'000'500 + block, 1'700'000'501'000));
    }
    node->call_override = [&answers](const json & request)
    {
        const auto & call = request["params"][0];
        const auto found = answers.find(chain::normalizeHex(call["to"].get<std::string>()) + ":" + call["data"].get<std::string>());
        return found == answers.end() ? rpcError(request, 3, "only build calls are served") : rpcResult(request, found->second);
    };

    // The root alone: its dependencies were never projected, so it is not either.
    {
        const auto lonely = makeTempEventsPaths("archived_clone_pins_lonely");
        events::SQLiteHotStore store(lonely.hot_db);
        registry::Registry alone(io);
        ASSERT_TRUE(runAw(io, alone.putArtifact(root_build->content_hash, root_build->artifact_bytes)));
        ASSERT_TRUE(awaitIngestBatchForSource(io, store, source_id, {published.back()}, {blocks.back()}, 101, 1'700'000'501'100));
        ASSERT_TRUE(awaitApplyFinalityForSource(io, store, source_id, 200, 100, 100, 1'700'000'502'000));
        registry::RegistryProjector projector(store, alone, asio::make_strand(io), {}, makeClient(node), nullptr, &compiler);
        EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'503'000)), 0u);
        EXPECT_FALSE(runAw(io, alone.hasConnector("HistoricalRoot")));
        EXPECT_FALSE(runAw(io, alone.hasChainCreationCode(source_id, *root_address)));
    }

    // In publication order, each entity is proven from what it carries and archived before its
    // dependents need it.
    registry::Registry recovered(io);
    for(const auto * build : {&*tx_build, &*child_build, &*root_build})
        ASSERT_TRUE(runAw(io, recovered.putArtifact(build->content_hash, build->artifact_bytes)));
    events::SQLiteHotStore store(paths.hot_db);
    ASSERT_TRUE(awaitIngestBatchForSource(io, store, source_id, published, blocks, 101, 1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinalityForSource(io, store, source_id, 200, 100, 100, 1'700'000'502'000));
    node->calls.clear();
    registry::RegistryProjector projector(store, recovered, asio::make_strand(io), {}, makeClient(node), nullptr, &compiler);
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'503'000)), 3u);
    EXPECT_TRUE(runAw(io, recovered.hasConnector("HistoricalRoot")));
    const auto expected = chain::computeFormatHash({{chain::keccakString("HistoricalChild"), chain::dimPathHash(0)}});
    EXPECT_EQ(runAw(io, recovered.getFormatHash("HistoricalRoot")), expected);

    const auto archived_tx = runAw(io, recovered.getChainEntity(source_id, *tx));
    ASSERT_TRUE(archived_tx);
    EXPECT_EQ(archived_tx->content_hash, tx_build->content_hash);
    EXPECT_FALSE(archived_tx->scalars);
    const auto archived_child = runAw(io, recovered.getChainEntity(source_id, *child_address));
    ASSERT_TRUE(archived_child);
    EXPECT_EQ(archived_child->content_hash, child_build->content_hash);
    ASSERT_TRUE(archived_child->scalars);
    EXPECT_EQ(archived_child->scalars->hash_entries.size(), 1u);
    EXPECT_EQ(archived_child->scalars->display_entries.at(0).scalar, "HistoricalChild");

    // Two build calls, one per connector, and nothing else.
    const auto build_selector = selectorOf("build(address,address,string,bytes32,bytes,string[])");
    EXPECT_EQ(node->calls.size(), 2u);
    for(const auto & params : node->calls)
        EXPECT_TRUE(params[0]["data"].get<std::string>().starts_with(build_selector));
    EXPECT_TRUE(node->transaction_requests.empty());
}

// A local publication is hydrated from its artifact; without the artifact it is not.
TEST(RegistryProjection, LocalPublication_IsMaterializedFromItsArtifact)
{
    const auto paths = makeTempEventsPaths("reg_proj_tf");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);

    const events::DecodedEvent event = localPublication(io, registry, transformationBundle("scale_tf_proj"), 100, 0xAA);
    events::DecodedEvent unknown = event;
    unknown.raw.log_index = 2;
    unknown.name = "unknown_tf_proj";
    unknown.content_hash = chain::bytes32ToHex(chain::keccakString("an artifact nobody retained"));

    const events::ChainBlockInfo block =
        makeBlockInfo(100, event.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);
    ASSERT_TRUE(awaitIngestBatch(io, store, CHAIN_ID, {event, unknown}, {block}, 101, 1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 100, 100, 1'700'000'502'000));

    const auto write_strand = asio::make_strand(io);
    registry::RegistryProjector projector(store, registry, write_strand);
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'503'000)), 1u);

    EXPECT_TRUE(runAw(io, registry.hasTransformation("scale_tf_proj")));
    EXPECT_FALSE(runAw(io, registry.hasTransformation("unknown_tf_proj")));
    EXPECT_GT(projector.cursor(), 0);
}

// A connector is materialized after the transformation it depends on, with its format hash.
TEST(RegistryProjection, LocalConnector_IsMaterializedAfterItsTransformationWithItsFormatHash)
{
    const auto paths = makeTempEventsPaths("reg_proj_conn");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);

    const pt::ArtifactBundle transformation = transformationBundle("scale_tf_conn_proj");
    const events::DecodedEvent tf_event = localPublication(io, registry, transformation, 100, 0xAA);

    ConnectorRecord record;
    record.set_author(hexAddress(0x42));
    record.mutable_connector()->set_name("test_connector_proj");
    record.mutable_connector()->add_dimensions()->add_transformations()->set_name("scale_tf_conn_proj");
    const auto definition = parse::parseToJson(record, parse::use_protobuf);
    ASSERT_TRUE(validateConnector(record.connector()) && definition);
    const events::DecodedEvent conn_event = localPublication(io, registry, bundleOf(
        pt::EntityKind::CONNECTOR, "test_connector_proj", *definition, "", "", "build",
        {pt::ArtifactDependency{.kind = pt::EntityKind::TRANSFORMATION, .name = "scale_tf_conn_proj",
            .content_hash = *tf_event.content_hash}}), 101, 0xCC);

    const events::ChainBlockInfo tf_block =
        makeBlockInfo(100, tf_event.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);
    const events::ChainBlockInfo conn_block =
        makeBlockInfo(101, conn_event.raw.block_hash, hexBytes(0x92, 32), 1'700'000'510, 1'700'000'511'000);
    ASSERT_TRUE(awaitIngestBatch(io, store, CHAIN_ID, {tf_event, conn_event}, {tf_block, conn_block}, 102, 1'700'000'511'100));
    ASSERT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 101, 101, 1'700'000'512'000));

    const auto write_strand = asio::make_strand(io);
    registry::RegistryProjector projector(store, registry, write_strand);
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'513'000)), 2u);

    EXPECT_TRUE(runAw(io, registry.hasTransformation("scale_tf_conn_proj")));
    EXPECT_TRUE(runAw(io, registry.hasConnector("test_connector_proj")));
    const auto hash = runAw(io, registry.getFormatHash("test_connector_proj"));
    ASSERT_TRUE(hash.has_value());
    EXPECT_NE(*hash, evmc::bytes32{});
    EXPECT_GT(projector.cursor(), 0);
}

// ---------------------------------------------------------------------------
// The projector reads from the changelog cursor:
//   - non-finalized rows are skipped and the cursor advances past them;
//   - after finalization (the row re-surfaces with a higher change_seq), the
//     next projectBatch materializes it.
// ---------------------------------------------------------------------------
TEST_F(UnitTest, Events_RegistryProjector_ChangelogCursor_MaterializesOnFinalize)
{
    const auto paths = makeTempEventsPaths("reg_proj_changelog_cursor");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);

    const std::string name = "changelog_cursor_tf";
    const events::DecodedEvent event = localPublication(io, registry, transformationBundle(name), 100, 0xAA);
    const events::ChainBlockInfo block =
        makeBlockInfo(100, event.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);

    // --- Step 1: Ingest as OBSERVED (not yet finalized) ---
    ASSERT_TRUE(awaitIngestBatch(io, store, CHAIN_ID, {event}, {block}, 101, 1'700'000'501'100));

    const auto write_strand = asio::make_strand(io);
    registry::RegistryProjector projector(store, registry, write_strand);

    EXPECT_EQ(projector.cursor(), 0);

    // --- Step 2: projectBatch skips the non-finalized row but advances cursor past it ---
    const std::size_t projected_first = runAw(io, projector.projectBatch(10, 1'700'000'502'000));
    EXPECT_GE(projected_first, 1u);                          // row was consumed (skipped)
    EXPECT_FALSE(runAw(io, registry.hasTransformation(name))); // NOT materialized yet
    EXPECT_GT(projector.cursor(), 0);                         // cursor advanced past observed row

    // --- Step 3: applyFinality re-surfaces the row with a higher change_seq ---
    ASSERT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 100, 100, 1'700'000'503'000));

    const std::int64_t cursor_after_skip = projector.cursor();

    // --- Step 4: projectBatch now finds the finalized row and materializes it ---
    const std::size_t projected_second = runAw(io, projector.projectBatch(10, 1'700'000'504'000));
    EXPECT_GE(projected_second, 1u);
    EXPECT_TRUE(runAw(io, registry.hasTransformation(name)));
    EXPECT_GT(projector.cursor(), cursor_after_skip); // cursor advanced beyond finalized row
}

// A local entity redeployed with other code, as after a compiler upgrade, keeps its
// definition; its local version takes the hashes of the newer publication.
TEST(RegistryProjection, LocalTransformation_RebuiltWithOtherCodeTakesTheNewHashes)
{
    asio::io_context io;
    const auto write_strand = asio::make_strand(io);
    registry::Registry registry(io);

    const auto project = [&](const std::string & label, const std::string & seed)
    {
        const events::DecodedEvent event = localPublication(io, registry, transformationBundle("rebuilt_tf", seed), 100, 0xAA);

        const auto paths = makeTempEventsPaths(label);
        events::SQLiteHotStore store(paths.hot_db);
        const events::ChainBlockInfo block =
            makeBlockInfo(100, event.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);
        EXPECT_TRUE(awaitIngestBatch(io, store, CHAIN_ID, {event}, {block}, 101, 1'700'000'501'100));
        EXPECT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 100, 100, 1'700'000'502'000));

        // Each fresh hot store numbers its changes from the start.
        EXPECT_TRUE(runAw(io, registry.setMaterializationCursor(0)));
        registry::RegistryProjector projector(store, registry, write_strand);
        EXPECT_GE(runAw(io, projector.projectBatch(10, 1'700'000'503'000)), 1u);
        return event;
    };

    const events::DecodedEvent old_build = project("reg_proj_local_old_build", "old");
    auto location = runAw(io, registry.getEntityLocation(registry::EntityKind::TRANSFORMATION, "rebuilt_tf"));
    ASSERT_TRUE(location.has_value());
    EXPECT_EQ(location->source.source_id, "local");
    EXPECT_EQ(location->source.content_hash, *old_build.content_hash);

    const events::DecodedEvent new_build = project("reg_proj_local_new_build", "new");
    location = runAw(io, registry.getEntityLocation(registry::EntityKind::TRANSFORMATION, "rebuilt_tf"));
    ASSERT_TRUE(location.has_value());
    EXPECT_NE(*new_build.content_hash, *old_build.content_hash);
    EXPECT_EQ(location->source.content_hash, *new_build.content_hash);
}

// ---------------------------------------------------------------------------
// A finalized row that cannot be materialized (a publication without its hashes) is
// retried for the configured retry budget and then dead-lettered, so the cursor — and
// with it the prune watermark shared by every projector — is never wedged, later rows
// still materialize, and the quarantined row is exempt from pruning (no chain event
// data is lost).
// ---------------------------------------------------------------------------
TEST(RegistryProjection, PoisonRow_IsRetriedThenDeadLettered_AndDoesNotWedgePipeline)
{
    const auto paths = makeTempEventsPaths("reg_proj_poison");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);

    // Poison event: makeDecodedEvent's publication carries no artifact hashes, so it can
    // never be hydrated.
    events::DecodedEvent poison_event =
        makeDecodedEvent(100, 0, 1, 0xAA, 0xBB, events::EventType::TRANSFORMATION_ADDED);
    poison_event.name = "poison_tf";

    // Good event behind it: blocked while the poison row parks the cursor.
    const std::string good_name = "unwedged_tf";
    const events::DecodedEvent good_event = localPublication(io, registry, transformationBundle(good_name), 101, 0xCC);

    const events::ChainBlockInfo block_a =
        makeBlockInfo(100, poison_event.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);
    const events::ChainBlockInfo block_b =
        makeBlockInfo(101, good_event.raw.block_hash, hexBytes(0x92, 32), 1'700'000'510, 1'700'000'511'000);

    ASSERT_TRUE(awaitIngestBatch(
        io, store, CHAIN_ID, {poison_event, good_event}, {block_a, block_b}, 102, 1'700'000'511'100));

    const events::ProjectorRetryConfig retry_cfg{};
    const auto write_strand = asio::make_strand(io);
    registry::RegistryProjector projector(store, registry, write_strand, retry_cfg);

    // Drain the observed rows (skipped, cursor advances past them).
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'512'000)), 2u);
    const std::int64_t cursor_after_observed = projector.cursor();
    EXPECT_GT(cursor_after_observed, 0);

    // Finalize both rows so they re-surface with higher change_seqs.
    ASSERT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 101, 101, 1'700'000'513'000));

    // Failing passes 1..MAX-1: the poison row parks the cursor; nothing is consumed
    // and the good row behind it stays blocked.
    for(std::size_t attempt = 1; attempt < retry_cfg.max_attempts; ++attempt)
    {
        EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'514'000)), 0u) << "attempt " << attempt;
        EXPECT_EQ(projector.cursor(), cursor_after_observed) << "attempt " << attempt;
        EXPECT_FALSE(runAw(io, registry.hasTransformation(good_name))) << "attempt " << attempt;
    }

    // Final attempt: retry budget exhausted → poison row dead-lettered and skipped,
    // good row materializes, cursor (prune watermark) advances past both.
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'515'000)), 2u);
    EXPECT_TRUE(runAw(io, registry.hasTransformation(good_name)));
    EXPECT_FALSE(runAw(io, registry.hasTransformation("poison_tf")));
    EXPECT_GT(projector.cursor(), cursor_after_observed);

    // The poison row is quarantined, not lost: it is visible via readDeadLetters
    // and exempt from pruning even though the cursor has moved past it.
    {
        const auto dead = store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10);
        ASSERT_EQ(dead.size(), 1u);
        EXPECT_EQ(dead.front().block_number, 100);
    }

    (void)store.pruneConsumedRaw("local", projector.cursor(), 1'000, 100);
    EXPECT_EQ(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).size(), 1u);

    // The idle-time sweep retries the row; it still cannot be hydrated, so it stays
    // dead-lettered (retained) rather than being dropped.
    EXPECT_EQ(runAw(io, projector.projectBatch(
        10, 1'700'000'515'000 + retry_cfg.sweep_interval_ms)), 0u);
    EXPECT_EQ(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).size(), 1u);
}

// ---------------------------------------------------------------------------
// A dead-lettered row whose failure cause goes away is recovered by the idle-time
// sweep: the event materializes into the registry, the dead-letter bit clears, and
// the row becomes prunable again.
// ---------------------------------------------------------------------------
TEST(RegistryProjection, DeadLetteredRow_IsRecoveredBySweep_AndBecomesPrunable)
{
    const auto paths = makeTempEventsPaths("reg_proj_dead_letter_recover");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);

    const std::string name = "dead_letter_recovered_tf";
    const events::DecodedEvent event = localPublication(io, registry, transformationBundle(name), 100, 0xAA);

    const events::ChainBlockInfo block =
        makeBlockInfo(100, event.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);

    ASSERT_TRUE(awaitIngestBatch(io, store, CHAIN_ID, {event}, {block}, 101, 1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 100, 100, 1'700'000'502'000));

    // Quarantined history: the row is dead-lettered and the cursor is already past
    // it, exactly the state an exhausted retry budget leaves behind.
    const auto changes = store.readChangesSince(0, 10);
    ASSERT_EQ(changes.size(), 1u);
    ASSERT_TRUE(store.markDeadLetter(
        events::REGISTRY_DEAD_LETTER_BIT, changes.front().source_id,
        changes.front().block_hash, changes.front().log_index));
    ASSERT_TRUE(runAw(io, registry.setMaterializationCursor(changes.front().change_seq)));

    const auto write_strand = asio::make_strand(io);
    registry::RegistryProjector projector(store, registry, write_strand);
    EXPECT_EQ(projector.cursor(), changes.front().change_seq);

    // While dead-lettered, the row is exempt from pruning.
    EXPECT_EQ(store.pruneConsumedRaw("local", projector.cursor(), 1'000, 100), 0u);
    EXPECT_FALSE(runAw(io, registry.hasTransformation(name)));

    // Idle pass → the sweep recovers the event into the registry and clears the bit.
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'503'000)), 1u);
    EXPECT_TRUE(runAw(io, registry.hasTransformation(name)));
    EXPECT_TRUE(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).empty());

    // Once resolved, the row becomes prunable again.
    EXPECT_EQ(store.pruneConsumedRaw("local", projector.cursor(), 1'000, 100), 1u);
}

// ---------------------------------------------------------------------------
// The retry budget is configurable: with max_attempts=2 a failing row parks the
// cursor for exactly one pass and is dead-lettered on the second, instead of the
// default five.
// ---------------------------------------------------------------------------
TEST(RegistryProjection, RetryBudget_IsConfigurable)
{
    const auto paths = makeTempEventsPaths("reg_proj_retry_budget");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);

    // makeDecodedEvent's publication carries no artifact hashes, so it fails on every pass.
    events::DecodedEvent poison_event =
        makeDecodedEvent(100, 0, 1, 0xAA, 0xBB, events::EventType::TRANSFORMATION_ADDED);
    poison_event.name = "budget_poison_tf";

    const events::ChainBlockInfo block =
        makeBlockInfo(100, poison_event.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);

    ASSERT_TRUE(awaitIngestBatch(io, store, CHAIN_ID, {poison_event}, {block}, 101, 1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 100, 100, 1'700'000'502'000));

    const events::ProjectorRetryConfig retry_cfg{.max_attempts = 2};
    const auto write_strand = asio::make_strand(io);
    registry::RegistryProjector projector(store, registry, write_strand, retry_cfg);

    const std::int64_t cursor_before = projector.cursor();

    // Pass 1: failure parks the cursor; the row is not yet quarantined.
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'503'000)), 0u);
    EXPECT_EQ(projector.cursor(), cursor_before);
    EXPECT_TRUE(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).empty());

    // Pass 2: budget exhausted → dead-lettered, cursor advances past the row.
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'504'000)), 1u);
    EXPECT_GT(projector.cursor(), cursor_before);
    EXPECT_EQ(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).size(), 1u);
}

// ---------------------------------------------------------------------------
// While dead-lettering is deferred, as during the startup storage import, a row waiting for
// an artifact is retried on every pass without using up its attempts and materializes once
// the artifact arrives. Afterwards the retry budget applies again.
// ---------------------------------------------------------------------------
TEST(RegistryProjection, DeferredDeadLetters_RetryARowWithoutUsingUpItsAttempts)
{
    const auto paths = makeTempEventsPaths("reg_proj_defer_dead_letters");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);
    // Holds the artifact until the "import" hands it over.
    registry::Registry importer(io);

    const std::string name = "deferred_tf";
    const events::DecodedEvent waiting = localPublication(io, importer, transformationBundle(name), 100, 0xAA);
    events::DecodedEvent poison = makeDecodedEvent(101, 0, 1, 0xCC, 0xDD, events::EventType::TRANSFORMATION_ADDED);
    poison.name = "deferred_poison_tf";

    const events::ChainBlockInfo block_a =
        makeBlockInfo(100, waiting.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);
    const events::ChainBlockInfo block_b =
        makeBlockInfo(101, poison.raw.block_hash, hexBytes(0x92, 32), 1'700'000'510, 1'700'000'511'000);
    ASSERT_TRUE(awaitIngestBatch(io, store, CHAIN_ID, {waiting, poison}, {block_a, block_b}, 102, 1'700'000'511'100));
    ASSERT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 101, 101, 1'700'000'512'000));

    const events::ProjectorRetryConfig retry_cfg{.max_attempts = 2};
    const auto write_strand = asio::make_strand(io);
    registry::RegistryProjector projector(store, registry, write_strand, retry_cfg);
    projector.deferDeadLetters(true);
    const std::int64_t cursor_before = projector.cursor();

    for(std::size_t pass = 0; pass < 2 * retry_cfg.max_attempts; ++pass)
    {
        EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'513'000)), 0u) << "pass " << pass;
        EXPECT_EQ(projector.cursor(), cursor_before) << "pass " << pass;
    }
    EXPECT_TRUE(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).empty());

    const auto artifact = runAw(io, importer.getArtifact(*waiting.content_hash));
    ASSERT_TRUE(artifact.has_value());
    ASSERT_TRUE(runAw(io, registry.putArtifact(*waiting.content_hash, *artifact)));
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'514'000)), 1u);
    EXPECT_TRUE(runAw(io, registry.hasTransformation(name)));

    // The poison row behind it was deferred as well, and is dead-lettered on its budget once
    // deferral ends.
    EXPECT_TRUE(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).empty());
    projector.deferDeadLetters(false);
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'515'000)), 0u);
    EXPECT_EQ(runAw(io, projector.projectBatch(10, 1'700'000'516'000)), 1u);
    EXPECT_EQ(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).size(), 1u);
}

// ---------------------------------------------------------------------------
// The sweep interval is configurable: an idle pass inside the interval does not
// retry dead letters, one at the interval boundary does.
// ---------------------------------------------------------------------------
TEST(RegistryProjection, DeadLetterSweepInterval_IsConfigurable)
{
    const auto paths = makeTempEventsPaths("reg_proj_sweep_interval");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);

    const std::string name = "sweep_interval_tf";
    const events::DecodedEvent event = localPublication(io, registry, transformationBundle(name), 100, 0xAA);

    const events::ChainBlockInfo block =
        makeBlockInfo(100, event.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);

    ASSERT_TRUE(awaitIngestBatch(io, store, CHAIN_ID, {event}, {block}, 101, 1'700'000'501'100));
    ASSERT_TRUE(awaitApplyFinality(io, store, CHAIN_ID, 200, 100, 100, 1'700'000'502'000));

    const auto changes = store.readChangesSince(0, 10);
    ASSERT_EQ(changes.size(), 1u);
    ASSERT_TRUE(runAw(io, registry.setMaterializationCursor(changes.front().change_seq)));

    const events::ProjectorRetryConfig retry_cfg{.sweep_interval_ms = 10'000};
    const auto write_strand = asio::make_strand(io);
    registry::RegistryProjector projector(store, registry, write_strand, retry_cfg);

    // First idle pass at T: nothing is dead-lettered yet, but the sweep runs and
    // anchors its timestamp at T.
    const std::int64_t t0 = 1'700'000'600'000;
    EXPECT_EQ(runAw(io, projector.projectBatch(10, t0)), 0u);

    // Quarantine the (recoverable) row after the anchor pass.
    ASSERT_TRUE(store.markDeadLetter(
        events::REGISTRY_DEAD_LETTER_BIT, changes.front().source_id,
        changes.front().block_hash, changes.front().log_index));

    // Inside the interval: the sweep is throttled, so the row is not retried.
    EXPECT_EQ(runAw(io, projector.projectBatch(10, t0 + retry_cfg.sweep_interval_ms - 1)), 0u);
    EXPECT_FALSE(runAw(io, registry.hasTransformation(name)));
    EXPECT_EQ(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).size(), 1u);

    // At the interval boundary: the sweep runs, recovers the row, clears the bit.
    EXPECT_EQ(runAw(io, projector.projectBatch(10, t0 + retry_cfg.sweep_interval_ms)), 1u);
    EXPECT_TRUE(runAw(io, registry.hasTransformation(name)));
    EXPECT_TRUE(store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, 10).empty());
}
