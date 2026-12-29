#include "unit-tests.hpp"
#include "events_test_harness.hpp"
#include "fake_eth_node.hpp"

#include "registry_projector.hpp"

#include <optional>
#include <string>
#include <vector>

using namespace dcn;
using namespace dcn::tests;
using namespace dcn::tests::events_harness;

namespace
{
    // A canonical RPC source identity as produced by the design's recommended form
    // `eip155:<chain-id>:<lowercase-registry-address>`.
    const std::string REMOTE_SOURCE = "eip155:11155111:0x00000000000000000000000000000000000000ab";
    constexpr int REMOTE_CHAIN_ID = 11155111;

    template<class AwaitableT>
    auto runAw(asio::io_context & io, AwaitableT aw)
    {
        auto future = asio::co_spawn(io, std::move(aw), asio::use_future);
        io.restart();
        io.run();
        return future.get();
    }

    events::DecodedEvent makeRemoteEvent(
        const events::EventType type,
        const std::int64_t block_number,
        const std::uint8_t block_hash_byte,
        const std::string & name,
        std::string data_hex,
        std::string topic)
    {
        events::DecodedEvent event = makeDecodedEvent(block_number, 0, 0, block_hash_byte, 0xBB, type);
        event.raw.source_id = REMOTE_SOURCE;
        event.raw.chain_namespace = "eth";
        event.raw.chain_id = REMOTE_CHAIN_ID;
        event.raw.address = fake_eth::REGISTRY_ADDRESS;
        event.raw.topics[0] = std::move(topic);
        event.raw.data_hex = std::move(data_hex);
        event.name = name;
        return event;
    }

    TransformationRecord makeTransformation(const std::string & name, const chain::Address & author)
    {
        TransformationRecord record;
        record.set_author(chain::addressToHex(author));
        record.mutable_transformation()->set_name(name);
        record.mutable_transformation()->set_args_count(2);
        record.mutable_transformation()->set_sol_src("return x + args[0] + args[1];");
        return record;
    }

    // The chain side of one test: a registry at fake_eth::REGISTRY_ADDRESS read through `node`,
    // and the compiler that proves its publications.
    struct Chain
    {
        asio::io_context & io;
        TempEventsPaths storage;
        evm::EVM compiler;
        std::shared_ptr<fake_eth::FakeNode> node = std::make_shared<fake_eth::FakeNode>();

        Chain(asio::io_context & io_, const std::string & label)
            : io(io_)
            , storage(makeTempEventsPaths(label))
            , compiler(io_, EVMC_SHANGHAI, DECENTRALISED_ART_TEST_SOLC_PATH, DECENTRALISED_ART_TEST_PT_PATH)
        {
            io.restart();
            io.run();
        }

        // The EntityPublished row of `record` published by its author, with its artifact retained
        // by `registry` and its runtime code served by the node, and the entity's address.
        std::pair<events::DecodedEvent, chain::Address> publish(
            registry::Registry & registry,
            const TransformationRecord & record,
            const std::int64_t block_number,
            const std::uint8_t block_hash_byte)
        {
            const auto prepared = runAw(io, loader::prepareTransformationPublication(compiler, record, storage.root));
            if(!prepared) throw std::runtime_error("cannot prepare the publication");
            if(!runAw(io, registry.putArtifact(prepared->content_hash, prepared->artifact_bytes)))
            {
                throw std::runtime_error("cannot retain the artifact");
            }
            const pt::Publication & publication = prepared->publication;
            const chain::Address entity = pt::predictEntityAddress(
                *evmc::from_hex<chain::Address>(fake_eth::REGISTRY_ADDRESS), publication.kind, publication.name, prepared->creation_code);
            // The creation code proves the entity, so the node serves a stand-in runtime.
            const std::vector<std::uint8_t> runtime(publication.content_hash.bytes, publication.content_hash.bytes + 32);
            node->code = chain::bytesToHex(runtime);

            events::DecodedEvent event = makeRemoteEvent(
                events::EventType::TRANSFORMATION_ADDED, block_number, block_hash_byte, publication.name,
                chain::bytesToHex(pt::abi::encodeTuple({
                    pt::abi::uintComponent(static_cast<std::uint64_t>(publication.kind)),
                    pt::abi::stringComponent(publication.name),
                    pt::abi::addressComponent(entity),
                    pt::abi::bytes32Component(publication.content_hash)})),
                publishedTopic());
            event.raw.topics[1] = addressTopic(prepared->author);
            const auto decoded = events::PTEventDecoder{}.decode(event.raw);
            if(!decoded) throw std::runtime_error("the publication log does not decode");
            return {*decoded, entity};
        }

        std::size_t projectAll(events::SQLiteHotStore & store, registry::Registry & registry, const std::int64_t now_ms)
        {
            const auto write_strand = asio::make_strand(io);
            registry::RegistryProjector projector(store, registry, write_strand, {}, fake_eth::makeClient(node), nullptr, &compiler);
            return runAw(io, projector.projectBatch(64, now_ms));
        }
    };
}

// A chain publication of a name that already exists locally must be indexed as its own
// version and take precedence for reads; the local version stays stored.
TEST(RegistrySourcePrecedence, RemoteVersion_TakesPrecedence_AndLocalVersionStaysStored)
{
    const auto paths = makeTempEventsPaths("reg_src_precedence");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);
    Chain chain_side(io, "reg_src_precedence_chain");

    const std::string name = "shared_tf";
    const chain::Address local_author = makeAddressFromByte(0x42);
    const chain::Address remote_author = makeAddressFromByte(0x52);

    // Local simulation version: no chain address, so reads report the 0x0 sentinel.
    const registry::EntitySource local_source{
        .content_hash = chain::normalizeHex(hexBytes(0x11, 32))};
    ASSERT_TRUE(runAw(io, registry.addTransformationVersion(
        local_source, chain::Address{}, makeTransformation(name, local_author))));
    ASSERT_TRUE(runAw(io, registry.hasTransformation(name)));
    EXPECT_FALSE(runAw(io, registry.hasRemoteEntity(registry::EntityKind::TRANSFORMATION, name)));
    {
        const auto location = runAw(io, registry.getEntityLocation(registry::EntityKind::TRANSFORMATION, name));
        ASSERT_TRUE(location.has_value());
        EXPECT_EQ(location->source.source_id, "local");
        EXPECT_EQ(location->address, chain::Address{});
    }

    // ---- chain publication of the same name ----
    const auto [added, remote_entity] = chain_side.publish(registry, makeTransformation(name, remote_author), 100, 0xAA);
    const events::ChainBlockInfo added_block =
        makeBlockInfo(100, added.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);

    ASSERT_TRUE(awaitIngestBatchForSource(
        io, store, REMOTE_SOURCE, {added}, {added_block}, 101, 1'700'000'501'100, REMOTE_CHAIN_ID));
    ASSERT_TRUE(awaitApplyFinalityForSource(
        io, store, REMOTE_SOURCE, 200, 100, 100, 1'700'000'502'000, REMOTE_CHAIN_ID));
    EXPECT_EQ(chain_side.projectAll(store, registry, 1'700'000'503'000), 1u);

    EXPECT_TRUE(runAw(io, registry.hasRemoteEntity(registry::EntityKind::TRANSFORMATION, name)));
    {
        const auto location = runAw(io, registry.getEntityLocation(registry::EntityKind::TRANSFORMATION, name));
        ASSERT_TRUE(location.has_value());
        EXPECT_EQ(location->source.source_id, REMOTE_SOURCE);
        EXPECT_EQ(location->source.chain_id, REMOTE_CHAIN_ID);
        EXPECT_EQ(location->address, remote_entity);
        EXPECT_TRUE(location->source.definition_conflict);
    }

    EXPECT_TRUE(runAw(io, registry.hasLocalEntity(registry::EntityKind::TRANSFORMATION, name)));
}

// A local version of a name whose chain version was projected first, as when empty databases
// are rebuilt, is stored beside it: it conflicts only with an earlier local version.
TEST(RegistrySourcePrecedence, LocalVersion_IsStoredBesideAnEarlierRemoteVersion)
{
    const auto paths = makeTempEventsPaths("reg_src_local_after_remote");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);
    Chain chain_side(io, "reg_src_local_after_remote_chain");

    const std::string name = "late_local_tf";
    const auto [added, remote_entity] = chain_side.publish(registry, makeTransformation(name, makeAddressFromByte(0x52)), 100, 0xAA);
    const events::ChainBlockInfo block =
        makeBlockInfo(100, added.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);
    ASSERT_TRUE(awaitIngestBatchForSource(
        io, store, REMOTE_SOURCE, {added}, {block}, 101, 1'700'000'501'100, REMOTE_CHAIN_ID));
    ASSERT_TRUE(awaitApplyFinalityForSource(
        io, store, REMOTE_SOURCE, 200, 100, 100, 1'700'000'502'000, REMOTE_CHAIN_ID));
    ASSERT_EQ(chain_side.projectAll(store, registry, 1'700'000'503'000), 1u);

    // A different author than the chain version's, in the form the registry stores.
    TransformationRecord local = makeTransformation(name, makeAddressFromByte(0x42));
    local.set_author(evmc::hex(makeAddressFromByte(0x42)));
    const registry::EntitySource local_source{.content_hash = chain::normalizeHex(hexBytes(0x11, 32))};
    EXPECT_TRUE(runAw(io, registry.addTransformationVersion(local_source, chain::Address{}, local)));
    EXPECT_TRUE(runAw(io, registry.hasLocalEntity(registry::EntityKind::TRANSFORMATION, name)));
    {
        const auto location = runAw(io, registry.getEntityLocation(registry::EntityKind::TRANSFORMATION, name));
        ASSERT_TRUE(location.has_value());
        EXPECT_EQ(location->source.source_id, REMOTE_SOURCE);
        EXPECT_EQ(location->address, remote_entity);
    }

    // The local version itself stays immutable.
    EXPECT_TRUE(runAw(io, registry.addTransformationVersion(local_source, chain::Address{}, local)));
    TransformationRecord other = local;
    other.set_author(evmc::hex(makeAddressFromByte(0x43)));
    EXPECT_FALSE(runAw(io, registry.addTransformationVersion(local_source, chain::Address{}, other)));
}

// Re-projecting the same chain publication must not fail: entity versions are keyed by
// (source_id, name) and written with replace semantics.
TEST(RegistrySourcePrecedence, RemoteAdd_IsIdempotentAcrossRepeatedProjection)
{
    const auto paths = makeTempEventsPaths("reg_src_idempotent");
    asio::io_context io;
    events::SQLiteHotStore store(paths.hot_db);
    registry::Registry registry(io);
    Chain chain_side(io, "reg_src_idempotent_chain");

    const std::string name = "idempotent_tf";
    const auto [added, entity] = chain_side.publish(registry, makeTransformation(name, makeAddressFromByte(0x52)), 100, 0xAA);
    const events::ChainBlockInfo block =
        makeBlockInfo(100, added.raw.block_hash, hexBytes(0x91, 32), 1'700'000'500, 1'700'000'501'000);

    ASSERT_TRUE(awaitIngestBatchForSource(
        io, store, REMOTE_SOURCE, {added}, {block}, 101, 1'700'000'501'100, REMOTE_CHAIN_ID));
    ASSERT_TRUE(awaitApplyFinalityForSource(
        io, store, REMOTE_SOURCE, 200, 100, 100, 1'700'000'502'000, REMOTE_CHAIN_ID));
    EXPECT_EQ(chain_side.projectAll(store, registry, 1'700'000'503'000), 1u);

    // A second registry instance replays the same changelog row from cursor 0; it holds the
    // artifact, as one recovered from a replica would.
    registry::Registry replayed_registry(io);
    const auto artifact = runAw(io, registry.getArtifact(*added.content_hash));
    ASSERT_TRUE(artifact.has_value());
    ASSERT_TRUE(runAw(io, replayed_registry.putArtifact(*added.content_hash, *artifact)));
    EXPECT_EQ(chain_side.projectAll(store, replayed_registry, 1'700'000'504'000), 1u);
    EXPECT_TRUE(runAw(io, replayed_registry.hasTransformation(name)));

    // And replaying it again against the already-populated registry still succeeds.
    ASSERT_TRUE(runAw(io, replayed_registry.setMaterializationCursor(0)));
    EXPECT_EQ(chain_side.projectAll(store, replayed_registry, 1'700'000'505'000), 1u);

    const auto location = runAw(io, replayed_registry.getEntityLocation(registry::EntityKind::TRANSFORMATION, name));
    ASSERT_TRUE(location.has_value());
    EXPECT_EQ(location->address, entity);
}
