#include "unit-tests.hpp"
#include "pt_reads.hpp"

#include <algorithm>
#include <cstring>
#include <expected>
#include <fstream>
#include <filesystem>
#include <format>
#include <future>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#ifndef DECENTRALISED_ART_TEST_SOLC_PATH
    #error "DECENTRALISED_ART_TEST_SOLC_PATH is not defined"
#endif

#ifndef DECENTRALISED_ART_TEST_PT_PATH
    #error "DECENTRALISED_ART_TEST_PT_PATH is not defined"
#endif

using namespace dcn;
using namespace dcn::tests;

// Authorization and event invariants of the registry-owned publication path.
// Every case here drives the real contracts through the in-process EVM.
namespace
{
    template<class AwaitableT>
    auto runAwaitable(asio::io_context & io_context, AwaitableT awaitable)
    {
        auto future = asio::co_spawn(io_context, std::move(awaitable), asio::use_future);
        io_context.restart();
        io_context.run();
        return future.get();
    }

    std::filesystem::path solcPath()
    {
        return std::filesystem::path(DECENTRALISED_ART_TEST_SOLC_PATH);
    }

    std::filesystem::path ptPath()
    {
        return std::filesystem::path(DECENTRALISED_ART_TEST_PT_PATH);
    }

    std::filesystem::path makeStoragePath(const std::string & suffix)
    {
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() / std::format("dcn_pt_publication_{}", suffix);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        for(const char * dir : {"transformations", "conditions", "connectors"})
        {
            std::filesystem::create_directories(root / dir / "build", ec);
        }
        return root;
    }

    chain::Address makeAddressFromByte(const std::uint8_t value)
    {
        chain::Address address{};
        address.bytes[19] = value;
        return address;
    }

    struct PublicationFixture
    {
        asio::io_context io_context;
        std::unique_ptr<evm::EVM> evm_instance;
        registry::Registry registry;
        std::filesystem::path storage_path;
        chain::Address owner{};

        explicit PublicationFixture(const std::string & suffix)
            : registry(io_context)
            , storage_path(makeStoragePath(suffix))
            , owner(makeAddressFromByte(0x61))
        {
            evm_instance = std::make_unique<evm::EVM>(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
            io_context.run();

            (void)runAwaitable(io_context, evm_instance->addAccount(owner, evm::DEFAULT_GAS_LIMIT));
            (void)runAwaitable(io_context, evm_instance->setGas(owner, evm::DEFAULT_GAS_LIMIT));
        }

        std::expected<chain::Address, pt::PTDeployError> publishTransformation(
            const std::string & name,
            const chain::Address & record_owner)
        {
            TransformationRecord record;
            record.set_owner(chain::addressToHex(record_owner));
            record.mutable_transformation()->set_name(name);
            record.mutable_transformation()->set_sol_src("return x;");

            return runAwaitable(
                io_context,
                loader::deployTransformation(*evm_instance, registry, record, storage_path));
        }

        std::vector<std::uint8_t> encodeRegistryCall(
            const std::string & signature,
            const std::vector<pt::abi::Component> & arguments)
        {
            std::vector<std::uint8_t> call = chain::constructSelector(signature);
            const std::vector<std::uint8_t> body = pt::abi::encodeTuple(arguments);
            call.insert(call.end(), body.begin(), body.end());
            return call;
        }

        std::expected<std::vector<std::uint8_t>, chain::ExecuteError> callRegistry(
            const chain::Address & caller,
            std::vector<std::uint8_t> call)
        {
            (void)runAwaitable(io_context, evm_instance->addAccount(caller, evm::DEFAULT_GAS_LIMIT));
            (void)runAwaitable(io_context, evm_instance->setGas(caller, evm::DEFAULT_GAS_LIMIT));
            return runAwaitable(
                io_context,
                evm_instance->execute(
                    caller,
                    evm_instance->getRegistryAddress(),
                    std::move(call),
                    evm::DEFAULT_GAS_LIMIT,
                    0));
        }
    };

    bool reverted(const auto & result)
    {
        return !result.has_value() && result.error().kind == chain::ExecuteError::Kind::TRANSACTION_REVERTED;
    }
}

// The publication path is the only way to register: the removed self-registration ABI
// no longer resolves, so a direct call falls through to the reverting fallback.
TEST_F(UnitTest, PT_Publication_RemovedSelfRegistrationAbi_Reverts)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("removed_abi");

    const auto result = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall(
            "registerTransformation(string,address,(address,uint32))",
            {pt::abi::stringComponent("Ghost"),
             pt::abi::addressComponent(makeAddressFromByte(0x71)),
             pt::abi::addressComponent(fixture.owner),
             pt::abi::uintComponent(0)}));

    EXPECT_TRUE(reverted(result));
}

TEST_F(UnitTest, PT_CustomErrors_EntityCallsPreserveValidation)
{
    PublicationFixture fixture("entity_custom_errors");

    TransformationRecord transformation;
    transformation.set_owner(chain::addressToHex(fixture.owner));
    transformation.mutable_transformation()->set_name("CheckedTransform");
    transformation.mutable_transformation()->set_args_count(1);
    transformation.mutable_transformation()->set_sol_src("return x + args[0];");
    const auto transformation_address = runAwaitable(fixture.io_context,
        loader::deployTransformation(*fixture.evm_instance, fixture.registry, transformation, fixture.storage_path));
    ASSERT_TRUE(transformation_address);

    ConditionRecord condition;
    condition.set_owner(chain::addressToHex(fixture.owner));
    condition.mutable_condition()->set_name("CheckedCondition");
    condition.mutable_condition()->set_args_count(1);
    condition.mutable_condition()->set_sol_src("return args[0] > 0;");
    const auto condition_address = runAwaitable(fixture.io_context,
        loader::deployCondition(*fixture.evm_instance, fixture.registry, condition, fixture.storage_path));
    ASSERT_TRUE(condition_address);

    ConnectorRecord connector;
    connector.set_owner(chain::addressToHex(fixture.owner));
    connector.mutable_connector()->set_name("CheckedConnector");
    connector.mutable_connector()->add_dimensions();
    const auto connector_address = runAwaitable(fixture.io_context,
        loader::deployConnector(*fixture.evm_instance, fixture.registry, connector, fixture.storage_path));
    ASSERT_TRUE(connector_address);

    const auto expect_error = [&](const chain::Address & address, const std::string & signature,
        const std::vector<pt::abi::Component> & arguments, const std::string & error)
    {
        SCOPED_TRACE(signature);
        runAwaitable(fixture.io_context, fixture.evm_instance->setGas(fixture.owner, evm::DEFAULT_GAS_LIMIT));
        const auto result = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.owner, address, fixture.encodeRegistryCall(signature, arguments), evm::DEFAULT_GAS_LIMIT, 0));
        ASSERT_TRUE(reverted(result));
        EXPECT_EQ(result.error().result_bytes, chain::constructSelector(error));
    };
    const auto empty_array = pt::abi::Component{.dynamic = true, .data = std::vector<std::uint8_t>(32, 0)};
    const auto zero = pt::abi::uintComponent(0);
    const auto one = pt::abi::uintComponent(1);
    expect_error(*transformation_address, "run(uint32,uint32[])", {zero, empty_array}, "ArgumentCountMismatch()");
    expect_error(*transformation_address, "runRange(uint32,uint32,uint32,uint32[])",
        {zero, zero, zero, empty_array}, "ArgumentCountMismatch()");
    expect_error(*transformation_address, "runAt(uint32,uint32,uint32[],uint32[])",
        {zero, zero, empty_array, empty_array}, "ArgumentCountMismatch()");
    expect_error(*condition_address, "check(int32[])", {empty_array}, "ArgumentCountMismatch()");
    expect_error(*connector_address, "getScalarHash(uint32)", {one}, "ScalarIdOutOfRange()");
    expect_error(*connector_address, "getComposite(uint32)", {one}, "InvalidDimensionId()");
    expect_error(*connector_address, "getBindingComposite(uint32,uint32)", {one, zero}, "InvalidDimensionId()");
    expect_error(*connector_address, "transform(uint32,uint32,uint32)", {one, zero, zero}, "InvalidDimensionId()");
    expect_error(*connector_address, "transformRange(uint32,uint32,uint32,uint32)",
        {one, zero, zero, zero}, "InvalidDimensionId()");
    expect_error(*connector_address, "transformAt(uint32,uint32,uint32,uint32[])",
        {one, zero, zero, empty_array}, "InvalidDimensionId()");
    const auto runner = fixture.evm_instance->getRunnerAddress();
    const auto registry_address = pt::abi::addressComponent(fixture.evm_instance->getRegistryAddress());
    const auto missing = pt::abi::stringComponent("MissingConnector");
    expect_error(runner, "gen(address,string,uint32,(uint32,uint32,uint32)[])",
        {registry_address, missing, zero, empty_array}, "InvalidParticlesCount()");
    expect_error(runner, "gen(address,string,uint32,(uint32,uint32,uint32)[])",
        {registry_address, missing, one, empty_array}, "RunnerConnectorMissing()");
}

// A successful publication registers the entity under its sender, who becomes its owner
// in the registry (not in the entity).
TEST_F(UnitTest, PT_Publication_RegistersEntityOwnedByItsSender)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("register_owner");

    // The local registry publishes from the start.
    const auto open = fixture.callRegistry(fixture.owner, chain::constructSelector("publishingOpen()"));
    ASSERT_TRUE(open.has_value());
    EXPECT_EQ(chain::readUint64Word(*open), 1u);

    const auto published = fixture.publishTransformation("PublishedTransform", fixture.owner);
    ASSERT_TRUE(published.has_value())
        << std::format("publish failed: kind={}", static_cast<int>(published.error().kind));
    EXPECT_NE(*published, chain::Address{});

    const auto entity_owner = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall(
            "ownerOf(uint8,string)",
            {pt::abi::uintComponent(static_cast<std::uint64_t>(pt::EntityKind::TRANSFORMATION)),
             pt::abi::stringComponent("PublishedTransform")}));
    ASSERT_TRUE(entity_owner.has_value());
    const auto owner_address = chain::readAddressWord(*entity_owner);
    ASSERT_TRUE(owner_address.has_value());
    EXPECT_EQ(*owner_address, fixture.owner);

    // The published entity itself exposes no ownership surface.
    const auto entity_get_owner = runAwaitable(
        fixture.io_context, evm::fetchOwner(*fixture.evm_instance, *published));
    EXPECT_FALSE(entity_get_owner.has_value());
}

// Publishing the same name twice is refused, so a name is claimed exactly once.
TEST_F(UnitTest, PT_Publication_DuplicateName_IsRefused)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("duplicate_name");

    ASSERT_TRUE(fixture.publishTransformation("DuplicateTransform", fixture.owner).has_value());

    const auto second = fixture.publishTransformation("DuplicateTransform", fixture.owner);
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error().kind, pt::PTDeployError::Kind::TRANSFORMATION_ALREADY_REGISTERED);
}

// Only the owner can clear an entity's active registry entry.
TEST_F(UnitTest, PT_Publication_ClearTransformation_IsOwnerOnly)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("clear_authorization");
    ASSERT_TRUE(fixture.publishTransformation("ClearableTransform", fixture.owner).has_value());

    const chain::Address stranger = makeAddressFromByte(0x62);
    const auto stranger_clear = fixture.callRegistry(
        stranger,
        fixture.encodeRegistryCall(
            "clear(uint8,string)", {pt::abi::uintComponent(1), pt::abi::stringComponent("ClearableTransform")}));
    ASSERT_TRUE(reverted(stranger_clear));
    EXPECT_EQ(stranger_clear.error().result_bytes, chain::constructSelector("NotEntityOwner()"));

    const auto still_present = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall(
            "resolve(uint8,string)", {pt::abi::uintComponent(1), pt::abi::stringComponent("ClearableTransform")}));
    ASSERT_TRUE(still_present.has_value());
    ASSERT_GE(still_present->size(), 32u);
    EXPECT_NE(chain::readAddressWord(*still_present).value_or(chain::Address{}), chain::Address{});

    const auto owner_clear = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall(
            "clear(uint8,string)", {pt::abi::uintComponent(1), pt::abi::stringComponent("ClearableTransform")}));
    ASSERT_TRUE(owner_clear.has_value());

    const auto after_clear = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall(
            "resolve(uint8,string)", {pt::abi::uintComponent(1), pt::abi::stringComponent("ClearableTransform")}));
    ASSERT_TRUE(after_clear.has_value());
    EXPECT_EQ(chain::readUint64Word(*after_clear), 0u);
}

// Entity ownership moves through the registry, is owner-only, and rejects the zero address.
TEST_F(UnitTest, PT_Publication_ChangeEntityOwner_IsOwnerOnlyAndRejectsZero)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("change_entity_owner");
    ASSERT_TRUE(fixture.publishTransformation("OwnedTransform", fixture.owner).has_value());

    const chain::Address stranger = makeAddressFromByte(0x63);
    const chain::Address new_owner = makeAddressFromByte(0x64);

    const auto kind_arg =
        pt::abi::uintComponent(static_cast<std::uint64_t>(pt::EntityKind::TRANSFORMATION));

    const auto stranger_change = fixture.callRegistry(
        stranger,
        fixture.encodeRegistryCall(
            "changeEntityOwner(uint8,string,address)",
            {kind_arg, pt::abi::stringComponent("OwnedTransform"), pt::abi::addressComponent(new_owner)}));
    ASSERT_TRUE(reverted(stranger_change));
    EXPECT_EQ(stranger_change.error().result_bytes, chain::constructSelector("NotEntityOwner()"));

    const auto zero_change = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall(
            "changeEntityOwner(uint8,string,address)",
            {kind_arg, pt::abi::stringComponent("OwnedTransform"), pt::abi::addressComponent(chain::Address{})}));
    ASSERT_TRUE(reverted(zero_change));
    EXPECT_EQ(zero_change.error().result_bytes, chain::constructSelector("ZeroOwner()"));

    const auto owner_change = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall(
            "changeEntityOwner(uint8,string,address)",
            {kind_arg, pt::abi::stringComponent("OwnedTransform"), pt::abi::addressComponent(new_owner)}));
    ASSERT_TRUE(owner_change.has_value());

    const auto entity_owner = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall(
            "ownerOf(uint8,string)", {kind_arg, pt::abi::stringComponent("OwnedTransform")}));
    ASSERT_TRUE(entity_owner.has_value());
    const auto owner_address = chain::readAddressWord(*entity_owner);
    ASSERT_TRUE(owner_address.has_value());
    EXPECT_EQ(*owner_address, new_owner);
}

// The registry refuses an empty name or a zero content or metadata hash before anything is
// deployed: creation code is arbitrary, so these are the registry's own invariants.
TEST_F(UnitTest, PT_Publication_RefusesEmptyNameAndZeroHashes)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("publication_fields");

    pt::Publication valid;
    valid.kind = pt::EntityKind::TRANSFORMATION;
    valid.name = "CheckedFields";
    valid.content_hash = chain::keccakString("content");
    valid.metadata_hash = chain::keccakString("metadata");
    const std::vector<std::uint8_t> creation_code{0x60, 0x00, 0x60, 0x00, 0xF3};

    const auto refusal = [&](const pt::Publication & publication)
    {
        const auto result = fixture.callRegistry(fixture.owner, pt::encodePublishCall(creation_code, publication));
        return reverted(result) ? result.error().result_bytes : std::vector<std::uint8_t>{};
    };

    pt::Publication unnamed = valid;
    unnamed.name.clear();
    EXPECT_EQ(refusal(unnamed), chain::constructSelector("EmptyEntityName()"));
    pt::Publication no_content = valid;
    no_content.content_hash = evmc::bytes32{};
    EXPECT_EQ(refusal(no_content), chain::constructSelector("ZeroContentHash()"));
    pt::Publication no_metadata = valid;
    no_metadata.metadata_hash = evmc::bytes32{};
    EXPECT_EQ(refusal(no_metadata), chain::constructSelector("ZeroMetadataHash()"));
    // Past the field checks, code that leaves no runtime behind is refused next.
    EXPECT_EQ(refusal(valid), chain::constructSelector("EmptyRuntimeCode()"));
}

// Whoever sends a publication owns what it registers: there is no way to publish on
// someone else's behalf, so another sender of the same publication owns its own copy.
TEST_F(UnitTest, PT_Publication_SenderBecomesTheOwner)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("sender_owner");

    TransformationRecord record;
    record.set_owner(chain::addressToHex(fixture.owner));
    record.mutable_transformation()->set_name("SentTransform");
    record.mutable_transformation()->set_sol_src("return x;");
    const auto prepared = runAwaitable(
        fixture.io_context,
        loader::prepareTransformationPublication(*fixture.evm_instance, record, fixture.storage_path));
    ASSERT_TRUE(prepared.has_value());

    const chain::Address sender = makeAddressFromByte(0x65);
    const auto published = fixture.callRegistry(sender, pt::encodePublishCall(prepared->creation_code, prepared->publication));
    ASSERT_TRUE(published.has_value());
    const auto address = chain::readAddressWord(*published);
    ASSERT_TRUE(address.has_value());
    EXPECT_EQ(*address, pt::predictEntityAddress(
        fixture.evm_instance->getRegistryAddress(), prepared->publication, sender, prepared->creation_code));

    const auto recorded_owner = fixture.callRegistry(sender, fixture.encodeRegistryCall("ownerOf(uint8,string)",
        {pt::abi::uintComponent(static_cast<std::uint64_t>(pt::EntityKind::TRANSFORMATION)),
         pt::abi::stringComponent("SentTransform")}));
    ASSERT_TRUE(recorded_owner.has_value());
    EXPECT_EQ(chain::readAddressWord(*recorded_owner), sender);
}

// Upgrade ownership cannot be handed to the zero address, which would strand the proxy.
TEST_F(UnitTest, PT_Ownable_ChangeOwnerToZero_RevertsAndKeepsOwner)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("ownable_zero");

    chain::Address deployer{};
    std::memcpy(deployer.bytes + (20 - 7), "genesis", 7);

    const auto unauthorized = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall("changeOwner(address)", {pt::abi::addressComponent(fixture.owner)}));
    ASSERT_TRUE(reverted(unauthorized));
    EXPECT_EQ(unauthorized.error().result_bytes, chain::constructSelector("NotOwner()"));

    const auto result = fixture.callRegistry(
        deployer,
        fixture.encodeRegistryCall("changeOwner(address)", {pt::abi::addressComponent(chain::Address{})}));
    ASSERT_TRUE(reverted(result));
    EXPECT_EQ(result.error().result_bytes, chain::constructSelector("ZeroOwner()"));

    const auto owner_after = fixture.callRegistry(
        deployer, fixture.encodeRegistryCall("getOwner()", {}));
    ASSERT_TRUE(owner_after.has_value());
    const auto owner_address = chain::readAddressWord(*owner_after);
    ASSERT_TRUE(owner_address.has_value());
    EXPECT_EQ(*owner_address, deployer);
}

namespace
{
    std::expected<std::vector<std::uint8_t>, chain::ExecuteError> callContract(
        PublicationFixture & fixture,
        const chain::Address & caller,
        const chain::Address & contract,
        std::vector<std::uint8_t> call)
    {
        (void)runAwaitable(fixture.io_context, fixture.evm_instance->addAccount(caller, evm::DEFAULT_GAS_LIMIT));
        (void)runAwaitable(fixture.io_context, fixture.evm_instance->setGas(caller, evm::DEFAULT_GAS_LIMIT));
        return runAwaitable(fixture.io_context,
            fixture.evm_instance->execute(caller, contract, std::move(call), evm::DEFAULT_GAS_LIMIT, 0));
    }

    // A registry proxy of its own, deployed by `deployer`, its owner, with publishing closed.
    chain::Address deployFreshRegistry(PublicationFixture & fixture, const chain::Address & deployer)
    {
        (void)runAwaitable(fixture.io_context, fixture.evm_instance->addAccount(deployer, evm::DEFAULT_GAS_LIMIT));
        const std::filesystem::path out = fixture.evm_instance->getPTOutPath();
        const auto implementation = runAwaitable(fixture.io_context, fixture.evm_instance->deploy(
            out / "registry" / "RegistryBase.bin", deployer, {}, evm::DEFAULT_GAS_LIMIT, 0));
        if(!implementation) throw std::runtime_error("deploying a registry implementation failed");
        const auto proxy = runAwaitable(fixture.io_context, fixture.evm_instance->deploy(
            out / "proxy" / "PTContractProxy.bin", deployer, evm::encodeAsArg(*implementation), evm::DEFAULT_GAS_LIMIT, 0));
        if(!proxy) throw std::runtime_error("deploying a registry proxy failed");
        return *proxy;
    }

    // IRegistry.ImportedEntity, field for field.
    pt::abi::Component importedEntity(
        const pt::EntityKind kind,
        const std::string & name,
        const chain::Address & entity,
        const chain::Address & owner,
        const chain::Address & origin)
    {
        return pt::abi::Component{.dynamic = true, .data = pt::abi::encodeTuple({
            pt::abi::uintComponent(static_cast<std::uint64_t>(kind)),
            pt::abi::stringComponent(name),
            pt::abi::addressComponent(entity),
            pt::abi::addressComponent(owner),
            pt::abi::addressComponent(origin)})};
    }

    std::vector<std::uint8_t> importEntitiesCall(const std::vector<pt::abi::Component> & entities)
    {
        std::vector<std::uint8_t> call = chain::constructSelector("importEntities((uint8,string,address,address,address)[])");
        const std::vector<std::uint8_t> arguments = pt::abi::encodeTuple({pt::abi::arrayComponent(entities)});
        call.insert(call.end(), arguments.begin(), arguments.end());
        return call;
    }

    std::vector<std::uint8_t> entityKeyCall(const std::string & signature, const pt::EntityKind kind, const std::string & name)
    {
        std::vector<std::uint8_t> call = chain::constructSelector(signature);
        const std::vector<std::uint8_t> arguments = pt::abi::encodeTuple({
            pt::abi::uintComponent(static_cast<std::uint64_t>(kind)), pt::abi::stringComponent(name)});
        call.insert(call.end(), arguments.begin(), arguments.end());
        return call;
    }
}

// A registry publishes nothing until its owner opens it, so imports can claim their names
// first; opening is the owner's alone.
TEST_F(UnitTest, PT_Registry_PublishingIsClosedUntilItsOwnerOpensIt)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("publishing_gate");
    const chain::Address deployer = makeAddressFromByte(0x70);
    const chain::Address registry = deployFreshRegistry(fixture, deployer);

    pt::Publication publication;
    publication.kind = pt::EntityKind::TRANSFORMATION;
    publication.name = "GatedTransform";
    publication.content_hash = chain::keccakString("content");
    publication.metadata_hash = chain::keccakString("metadata");
    const std::vector<std::uint8_t> creation_code{0x60, 0x00, 0x60, 0x00, 0xF3};

    const auto open = callContract(fixture, fixture.owner, registry, chain::constructSelector("publishingOpen()"));
    ASSERT_TRUE(open.has_value());
    EXPECT_EQ(chain::readUint64Word(*open), 0u);

    const auto closed = callContract(fixture, fixture.owner, registry, pt::encodePublishCall(creation_code, publication));
    ASSERT_TRUE(reverted(closed));
    EXPECT_EQ(closed.error().result_bytes, chain::constructSelector("PublishingClosed()"));

    const auto stranger = callContract(fixture, fixture.owner, registry, chain::constructSelector("openPublishing()"));
    ASSERT_TRUE(reverted(stranger));
    EXPECT_EQ(stranger.error().result_bytes, chain::constructSelector("NotOwner()"));

    ASSERT_TRUE(callContract(fixture, deployer, registry, chain::constructSelector("openPublishing()")).has_value());
    const auto opened = callContract(fixture, fixture.owner, registry, chain::constructSelector("publishingOpen()"));
    ASSERT_TRUE(opened.has_value());
    EXPECT_EQ(chain::readUint64Word(*opened), 1u);

    // Past the gate, the publication meets the registry's other checks.
    const auto past_gate = callContract(fixture, fixture.owner, registry, pt::encodePublishCall(creation_code, publication));
    ASSERT_TRUE(reverted(past_gate));
    EXPECT_EQ(past_gate.error().result_bytes, chain::constructSelector("EmptyRuntimeCode()"));
}

// The registry's owner imports entities deployed elsewhere under their own kind and name,
// before or after publishing opens; each must report that identity, and a taken name is
// never overwritten.
TEST_F(UnitTest, PT_Registry_ImportsEntitiesUnderTheirOwnNames)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("import_entities");
    const auto entity = fixture.publishTransformation("ImportedTransform", fixture.owner);
    ASSERT_TRUE(entity.has_value());
    const chain::Address origin = fixture.evm_instance->getRegistryAddress();

    const chain::Address deployer = makeAddressFromByte(0x70);
    const chain::Address registry = deployFreshRegistry(fixture, deployer);
    const chain::Address imported_owner = makeAddressFromByte(0x71);

    const auto refusal = [&](const chain::Address & caller, const pt::abi::Component & imported) -> std::optional<std::vector<std::uint8_t>>
    {
        const auto result = callContract(fixture, caller, registry, importEntitiesCall({imported}));
        if(!reverted(result)) return std::nullopt;
        return result.error().result_bytes;
    };
    const auto transformation = pt::EntityKind::TRANSFORMATION;
    EXPECT_EQ(refusal(fixture.owner, importedEntity(transformation, "ImportedTransform", *entity, imported_owner, origin)),
        chain::constructSelector("NotOwner()"));
    EXPECT_EQ(refusal(deployer, importedEntity(transformation, "ImportedTransform", *entity, chain::Address{}, origin)),
        chain::constructSelector("ZeroOwner()"));
    EXPECT_EQ(refusal(deployer, importedEntity(pt::EntityKind::CONDITION, "ImportedTransform", *entity, imported_owner, origin)),
        chain::constructSelector("EntityKindMismatch()"));
    EXPECT_EQ(refusal(deployer, importedEntity(transformation, "OtherName", *entity, imported_owner, origin)),
        chain::constructSelector("EntityNameMismatch()"));
    EXPECT_TRUE(refusal(deployer, importedEntity(transformation, "Codeless", makeAddressFromByte(0x99), imported_owner, origin)));

    ASSERT_TRUE(callContract(fixture, deployer, registry,
        importEntitiesCall({importedEntity(transformation, "ImportedTransform", *entity, imported_owner, origin)})).has_value());

    const auto resolved = callContract(fixture, deployer, registry, entityKeyCall("resolve(uint8,string)", transformation, "ImportedTransform"));
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(chain::readAddressWord(*resolved), *entity);
    const auto owner = callContract(fixture, deployer, registry, entityKeyCall("ownerOf(uint8,string)", transformation, "ImportedTransform"));
    ASSERT_TRUE(owner.has_value());
    EXPECT_EQ(chain::readAddressWord(*owner), imported_owner);

    // The import is announced with its origin.
    const auto logs = runAwaitable(fixture.io_context, fixture.evm_instance->getLogsSince(0, 100'000));
    const auto announced = std::ranges::find_if(logs, [&](const evm::EVM::EmittedLogRecord & log)
    {
        return chain::normalizeHex(log.address) == chain::addressToHex(registry) && !log.topics.empty()
            && chain::normalizeHex(log.topics.front()) == pt::eventTopic(pt::ENTITY_IMPORTED_SIGNATURE);
    });
    ASSERT_NE(announced, logs.end());
    const auto data = evmc::from_hex(announced->data_hex);
    ASSERT_TRUE(data.has_value());
    EXPECT_EQ(chain::readAddressWord(data->data(), data->size(), 64), *entity);
    EXPECT_EQ(chain::readAddressWord(data->data(), data->size(), 96), imported_owner);
    EXPECT_EQ(chain::readAddressWord(data->data(), data->size(), 128), origin);

    // A taken name is refused, whoever holds it.
    const auto taken = refusal(deployer, importedEntity(transformation, "ImportedTransform", *entity, imported_owner, origin));
    ASSERT_TRUE(taken.has_value());
    const auto already = chain::constructSelector("TransformationAlreadyRegistered(bytes32)");
    EXPECT_TRUE(taken->size() >= 4 && std::equal(already.begin(), already.end(), taken->begin()));

    // Imports go on once publishing is open.
    const auto second = fixture.publishTransformation("SecondImported", fixture.owner);
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(callContract(fixture, deployer, registry, chain::constructSelector("openPublishing()")).has_value());
    ASSERT_TRUE(callContract(fixture, deployer, registry,
        importEntitiesCall({importedEntity(transformation, "SecondImported", *second, imported_owner, origin)})).has_value());

    // An imported entry is owned like a published one.
    const chain::Address next_owner = makeAddressFromByte(0x72);
    std::vector<std::uint8_t> change = chain::constructSelector("changeEntityOwner(uint8,string,address)");
    const auto change_arguments = pt::abi::encodeTuple({pt::abi::uintComponent(1), pt::abi::stringComponent("ImportedTransform"),
        pt::abi::addressComponent(next_owner)});
    change.insert(change.end(), change_arguments.begin(), change_arguments.end());
    EXPECT_TRUE(reverted(callContract(fixture, deployer, registry, change)));
    ASSERT_TRUE(callContract(fixture, imported_owner, registry, change).has_value());
    ASSERT_TRUE(callContract(fixture, next_owner, registry, entityKeyCall("clear(uint8,string)", transformation, "ImportedTransform")).has_value());
    const auto cleared = callContract(fixture, deployer, registry, entityKeyCall("resolve(uint8,string)", transformation, "ImportedTransform"));
    ASSERT_TRUE(cleared.has_value());
    EXPECT_EQ(chain::readAddressWord(*cleared), chain::Address{});
}

// A connector of this protocol version is identified by its definition and implementation;
// any other entity, a connector reporting another protocol version included, by its runtime
// code. Connectors check their dependencies through the registry, so both agree.
TEST_F(UnitTest, PT_Registry_ExecutionHashOfAnotherProtocolVersionIsItsCodeHash)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("execution_hash");

    const auto stub = runAwaitable(fixture.io_context, fixture.evm_instance->compileSource(
        "OtherVersionConnector.sol",
        "// SPDX-License-Identifier: GPL-3.0\n"
        "pragma solidity >=0.8.2 <0.9.0;\n"
        "contract OtherVersionConnector {\n"
        "    function ptKind() external pure returns (uint8) { return 0; }\n"
        "    function ptVersion() external pure returns (uint64) { return " + std::to_string(rpc::PT_PROTOCOL_VERSION + 1) + "; }\n"
        "    function getName() external pure returns (string memory) { return \"OtherVersionConnector\"; }\n"
        "    function contentHash() external pure returns (bytes32) { return keccak256(\"content\"); }\n"
        "    function metadataHash() external pure returns (bytes32) { return keccak256(\"metadata\"); }\n"
        "}\n",
        "OtherVersionConnector",
        fixture.storage_path / "stub"));
    ASSERT_TRUE(stub.has_value());
    const chain::Address genesis = fixture.evm_instance->getGenesisAddress();
    std::istringstream code(evmc::hex(evmc::bytes_view{stub->creation_code.data(), stub->creation_code.size()}));
    const auto stub_address = runAwaitable(fixture.io_context, fixture.evm_instance->deploy(code, genesis, {}, evm::DEFAULT_GAS_LIMIT, 0));
    ASSERT_TRUE(stub_address.has_value());

    const chain::Address registry = fixture.evm_instance->getRegistryAddress();
    ASSERT_TRUE(callContract(fixture, genesis, registry, importEntitiesCall({importedEntity(
        pt::EntityKind::CONNECTOR, "OtherVersionConnector", *stub_address, fixture.owner, makeAddressFromByte(0x90))})).has_value());

    const auto execution = callContract(fixture, fixture.owner, registry,
        entityKeyCall("executionHash(uint8,string)", pt::EntityKind::CONNECTOR, "OtherVersionConnector"));
    ASSERT_TRUE(execution.has_value());
    const evmc::bytes32 code_hash = runAwaitable(fixture.io_context, fixture.evm_instance->getCodeHash(*stub_address));
    EXPECT_EQ(*execution, std::vector<std::uint8_t>(code_hash.bytes, code_hash.bytes + 32));

    // A connector of this protocol version answers with its own execution hash.
    ConnectorRecord record;
    record.set_owner(chain::addressToHex(fixture.owner));
    record.mutable_connector()->set_name("CurrentConnector");
    record.mutable_connector()->add_dimensions();
    const auto connector = runAwaitable(fixture.io_context,
        loader::deployConnector(*fixture.evm_instance, fixture.registry, record, fixture.storage_path));
    ASSERT_TRUE(connector.has_value());
    const auto own = callContract(fixture, fixture.owner, *connector, chain::constructSelector("executionHash()"));
    const auto through_registry = callContract(fixture, fixture.owner, registry,
        entityKeyCall("executionHash(uint8,string)", pt::EntityKind::CONNECTOR, "CurrentConnector"));
    ASSERT_TRUE(own.has_value());
    ASSERT_TRUE(through_registry.has_value());
    EXPECT_EQ(*own, *through_registry);
}

// A cleared name can be published again with the same content: the next salt lands it at
// a fresh address instead of colliding with the code still deployed at the old one.
TEST_F(UnitTest, PT_Publication_ClearedNameRepublishesWithTheSameContent)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("republish_cleared");

    const auto first = fixture.publishTransformation("RepublishedTransform", fixture.owner);
    ASSERT_TRUE(first.has_value());

    const auto cleared = fixture.callRegistry(
        fixture.owner,
        fixture.encodeRegistryCall("clear(uint8,string)", {pt::abi::uintComponent(1), pt::abi::stringComponent("RepublishedTransform")}));
    ASSERT_TRUE(cleared.has_value());

    const auto second = fixture.publishTransformation("RepublishedTransform", fixture.owner);
    ASSERT_TRUE(second.has_value())
        << std::format("republish failed: kind={}", static_cast<int>(second.error().kind));
    EXPECT_NE(*second, *first);
}

// solc rejecting a source is an input error; a compilation that cannot be set up is not.
TEST_F(UnitTest, PT_Publication_CompileErrors_SeparateRejectedSourceFromLocalFailure)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("compile_error_kinds");

    const auto rejected = runAwaitable(fixture.io_context, fixture.evm_instance->compileSource(
        "Broken.sol", "contract Broken { this is not solidity }", "Broken", fixture.storage_path / "build"));
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().kind, evm::CompileError::Kind::REJECTED);

    EXPECT_TRUE(std::filesystem::is_empty(fixture.storage_path / "build"));

    const std::string valid = "// SPDX-License-Identifier: MIT\npragma solidity ^0.8.0;\ncontract Fine { function f() external pure returns (uint256) { return 1; } }\n";
    const auto compiled = runAwaitable(fixture.io_context, fixture.evm_instance->compileSource(
        "Fine.sol", valid, "Fine", fixture.storage_path / "fine"));
    ASSERT_TRUE(compiled.has_value()) << compiled.error().message;
    EXPECT_FALSE(compiled->runtime_code.empty());
    EXPECT_TRUE(std::filesystem::is_empty(fixture.storage_path / "fine"));

    const auto blocked = fixture.storage_path / "blocked";
    {
        std::ofstream blocker(blocked);
        blocker << "not a directory";
        ASSERT_TRUE(blocker.good());
    }
    const auto failed = runAwaitable(fixture.io_context, fixture.evm_instance->compileSource(
        "Fine.sol", valid, "Fine", blocked / "build"));
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().kind, evm::CompileError::Kind::FAILED);

    // A request whose source solc rejects is refused as invalid input.
    TransformationRecord record;
    record.set_owner(chain::addressToHex(makeAddressFromByte(0x42)));
    record.mutable_transformation()->set_name("BrokenAdd");
    record.mutable_transformation()->set_sol_src("this is not solidity");
    const auto prepared = runAwaitable(
        fixture.io_context,
        loader::prepareTransformationPublication(*fixture.evm_instance, record, fixture.storage_path));
    ASSERT_FALSE(prepared.has_value());
    EXPECT_EQ(prepared.error().kind, pt::PTDeployError::Kind::INVALID_INPUT);
}

TEST_F(UnitTest, PT_ConnectorFactory_RejectsSubstituteCodeAndNonCanonicalArguments)
{
    PublicationFixture fixture("canonical_connector_factory");
    ConnectorRecord record;
    record.set_owner(chain::addressToHex(fixture.owner));
    record.mutable_connector()->set_name("CanonicalConnector");
    record.mutable_connector()->add_dimensions();
    const auto prepared = runAwaitable(fixture.io_context, loader::prepareConnectorPublication(
        *fixture.evm_instance, record, fixture.storage_path, fixture.evm_instance->getRegistryAddress()));
    ASSERT_TRUE(prepared);
    EXPECT_LT(prepared->runtime_code.size(), 512u);

    const auto reject = [&](std::vector<std::uint8_t> code, const std::string & error)
    {
        auto publication = prepared->publication;
        const auto result = fixture.callRegistry(fixture.owner, pt::encodePublishCall(code, publication));
        ASSERT_TRUE(reverted(result));
        EXPECT_EQ(result.error().result_bytes, chain::constructSelector(error));
    };
    reject({0x60, 0x00, 0x60, 0x00, 0xf3}, "ConnectorCreationCodeMismatch()");
    auto trailing = prepared->creation_code;
    trailing.push_back(0);
    reject(std::move(trailing), "ConnectorDefinitionMismatch()");

    const auto definition = encodeConnectorDefinition(record.connector(), prepared->dependencies);
    ASSERT_TRUE(definition);
    const auto arguments = pt::abi::encodeTuple({pt::abi::addressComponent(fixture.evm_instance->getRegistryAddress()),
        pt::abi::bytes32Component(prepared->publication.content_hash),
        pt::abi::bytes32Component(prepared->publication.metadata_hash), *definition});
    auto wrong_registry = prepared->creation_code;
    std::fill_n(wrong_registry.end() - arguments.size(), 32, 0);
    reject(std::move(wrong_registry), "ConnectorRegistryMismatch()");

    const auto empty = pt::abi::arrayComponent({});
    std::vector<pt::abi::Component> fields{
        pt::abi::stringComponent(record.connector().name()), pt::abi::arrayComponent({empty}),
        empty, empty, empty, empty, empty,
        pt::abi::uint32ArrayComponent({1, 1}), pt::abi::uint32ArrayComponent({0, 0}), pt::abi::uint32ArrayComponent({0, 0}),
        pt::abi::stringComponent(""), empty, empty};
    const auto reject_definition = [&](const std::vector<pt::abi::Component> & values)
    {
        auto code = prepared->creation_code;
        code.resize(code.size() - arguments.size());
        const auto constructor = pt::abi::encodeTuple({pt::abi::addressComponent(fixture.evm_instance->getRegistryAddress()),
            pt::abi::bytes32Component(prepared->publication.content_hash), pt::abi::bytes32Component(prepared->publication.metadata_hash),
            pt::abi::Component{.dynamic = true, .data = pt::abi::encodeTuple(values)}});
        code.insert(code.end(), constructor.begin(), constructor.end());
        reject(std::move(code), "EntityDeploymentFailed()");
    };
    reject_definition(fields);
    fields[7] = fields[8] = fields[9] = empty;
    fields[10] = pt::abi::stringComponent("MissingCondition");
    reject_definition(fields);
    fields[10] = pt::abi::stringComponent("");
    fields[1] = empty;
    reject_definition(fields);

    const auto published = fixture.callRegistry(fixture.owner,
        pt::encodePublishCall(prepared->creation_code, prepared->publication));
    ASSERT_TRUE(published);
    const auto address = chain::readAddressWord(*published);
    ASSERT_TRUE(address);
    const auto actual_hash = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
        fixture.owner, *address, chain::constructSelector("definitionHash()"), evm::DEFAULT_GAS_LIMIT, 0));
    ASSERT_TRUE(actual_hash);
    const auto expected_hash = chain::keccakBytes(pt::abi::encodeTuple({*definition}));
    EXPECT_EQ(*actual_hash, (std::vector<std::uint8_t>(expected_hash.bytes, expected_hash.bytes + 32)));

    const std::string initialize_signature =
        "initialize(address,bytes32,bytes32,(string,(string,uint32[])[][],uint32[],string[],uint32[],uint32[],string[],uint32[],uint32[],uint32[],string,int32[],(uint8,string,bytes32,bytes32)[]))";
    auto initialize = chain::constructSelector(initialize_signature);
    initialize.insert(initialize.end(), arguments.begin(), arguments.end());
    const auto again = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
        fixture.owner, *address, initialize, evm::DEFAULT_GAS_LIMIT, 0));
    ASSERT_TRUE(reverted(again));
    EXPECT_EQ(again.error().result_bytes, chain::constructSelector("ConnectorAlreadyFinalized()"));

    const auto implementation = fixture.callRegistry(fixture.owner, chain::constructSelector("connectorImplementation()"));
    ASSERT_TRUE(implementation);
    const auto implementation_address = chain::readAddressWord(*implementation);
    ASSERT_TRUE(implementation_address);
    const auto initialize_implementation = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
        fixture.owner, *implementation_address, initialize, evm::DEFAULT_GAS_LIMIT, 0));
    ASSERT_TRUE(reverted(initialize_implementation));
    EXPECT_EQ(initialize_implementation.error().result_bytes, chain::constructSelector("ConnectorAlreadyFinalized()"));

    const auto upgrade = fixture.encodeRegistryCall("upgradeToAndCall(address,bytes)",
        {pt::abi::addressComponent(*implementation_address), pt::abi::bytesComponent(std::vector<std::uint8_t>{})});
    EXPECT_TRUE(reverted(runAwaitable(fixture.io_context, fixture.evm_instance->execute(
        fixture.owner, *address, upgrade, evm::DEFAULT_GAS_LIMIT, 0))));
}

TEST_F(UnitTest, PT_ConnectorFactory_RejectsDependencyReplacementAndRetainsCapturedExecution)
{
    PublicationFixture fixture("connector_dependency_identity");
    ASSERT_TRUE(fixture.publishTransformation("CapturedTransform", fixture.owner));
    ConnectorRecord record;
    record.set_owner(chain::addressToHex(fixture.owner));
    record.mutable_connector()->set_name("CapturedConnector");
    record.mutable_connector()->add_dimensions()->add_transformations()->set_name("CapturedTransform");
    auto prepared = runAwaitable(fixture.io_context, loader::prepareConnectorPublication(
        *fixture.evm_instance, record, fixture.storage_path, fixture.evm_instance->getRegistryAddress()));
    ASSERT_TRUE(prepared);
    const auto definition = encodeConnectorDefinition(record.connector(), prepared->dependencies);
    ASSERT_TRUE(definition);
    const auto args = pt::abi::encodeTuple({pt::abi::addressComponent(fixture.evm_instance->getRegistryAddress()),
        pt::abi::bytes32Component(prepared->publication.content_hash),
        pt::abi::bytes32Component(prepared->publication.metadata_hash), *definition});

    for(const bool execution_changed : {false, true})
    {
        auto changed_dependencies = prepared->dependencies;
        const auto other_hash = chain::bytes32ToHex(chain::keccakString("another dependency version"));
        if(execution_changed) changed_dependencies.front().execution_hash = other_hash;
        else changed_dependencies.front().content_hash = other_hash;
        const auto changed_definition = encodeConnectorDefinition(record.connector(), changed_dependencies);
        ASSERT_TRUE(changed_definition);
        auto wrong = prepared->creation_code;
        wrong.resize(wrong.size() - args.size());
        const auto wrong_args = pt::abi::encodeTuple({pt::abi::addressComponent(fixture.evm_instance->getRegistryAddress()),
            pt::abi::bytes32Component(prepared->publication.content_hash),
            pt::abi::bytes32Component(prepared->publication.metadata_hash), *changed_definition});
        wrong.insert(wrong.end(), wrong_args.begin(), wrong_args.end());
        auto publication = prepared->publication;
        const auto rejected = fixture.callRegistry(fixture.owner, pt::encodePublishCall(wrong, publication));
        ASSERT_TRUE(reverted(rejected));
        EXPECT_EQ(rejected.error().result_bytes, chain::constructSelector("EntityDeploymentFailed()"));
    }
    const auto published = fixture.callRegistry(fixture.owner,
        pt::encodePublishCall(prepared->creation_code, prepared->publication));
    ASSERT_TRUE(published);
    ASSERT_TRUE(fixture.callRegistry(fixture.owner, fixture.encodeRegistryCall("clear(uint8,string)",
        {pt::abi::uintComponent(1), pt::abi::stringComponent("CapturedTransform")})));
    const auto generation = fixture.encodeRegistryCall("gen(address,string,uint32,(uint32,uint32,uint32)[])",
        {pt::abi::addressComponent(fixture.evm_instance->getRegistryAddress()), pt::abi::stringComponent("CapturedConnector"),
            pt::abi::uintComponent(3), pt::abi::arrayComponent({})});
    const auto output = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
        fixture.owner, fixture.evm_instance->getRunnerAddress(), generation, evm::DEFAULT_GAS_LIMIT, 0));
    ASSERT_TRUE(output);
    const auto particles = parse::decodeBytes<std::vector<Particles>>(*output);
    ASSERT_TRUE(particles);
    ASSERT_EQ(particles->size(), 1u);
    EXPECT_EQ(particles->front().data_size(), 3);
    for(const auto value : particles->front().data()) EXPECT_EQ(value, 0u);
}

TEST_F(UnitTest, PT_ConnectorFactory_ExecutesConditionsArgumentsAndPrimitiveCallerOnChain)
{
    PublicationFixture fixture("connector_semantic_execution");
    TransformationRecord transformation;
    transformation.set_owner(chain::addressToHex(fixture.owner));
    transformation.mutable_transformation()->set_name("ConnectorCaller");
    transformation.mutable_transformation()->set_args_count(1);
    transformation.mutable_transformation()->set_sol_src("return uint32(uint160(msg.sender)) ^ args[0];");
    ASSERT_TRUE(runAwaitable(fixture.io_context, loader::deployTransformation(
        *fixture.evm_instance, fixture.registry, transformation, fixture.storage_path)));
    ConditionRecord condition;
    condition.set_owner(chain::addressToHex(fixture.owner));
    condition.mutable_condition()->set_name("PositiveArgument");
    condition.mutable_condition()->set_args_count(1);
    condition.mutable_condition()->set_sol_src("return args[0] > 0;");
    ASSERT_TRUE(runAwaitable(fixture.io_context, loader::deployCondition(
        *fixture.evm_instance, fixture.registry, condition, fixture.storage_path)));

    ConnectorRecord record;
    record.set_owner(chain::addressToHex(fixture.owner));
    record.mutable_connector()->set_name("CheckedCaller");
    auto * operation = record.mutable_connector()->add_dimensions()->add_transformations();
    operation->set_name("ConnectorCaller");
    operation->add_args(7);
    record.mutable_connector()->set_condition_name("PositiveArgument");
    record.mutable_connector()->add_condition_args(1);
    const auto connector = runAwaitable(fixture.io_context, loader::deployConnector(
        *fixture.evm_instance, fixture.registry, record, fixture.storage_path));
    ASSERT_TRUE(connector);
    const auto generate = [&](const std::string & name)
    {
        return runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.owner, fixture.evm_instance->getRunnerAddress(), fixture.encodeRegistryCall(
                "gen(address,string,uint32,(uint32,uint32,uint32)[])",
                {pt::abi::addressComponent(fixture.evm_instance->getRegistryAddress()), pt::abi::stringComponent(name),
                    pt::abi::uintComponent(2), pt::abi::arrayComponent({})}), evm::DEFAULT_GAS_LIMIT, 0));
    };
    const auto output = generate("CheckedCaller");
    ASSERT_TRUE(output);
    const auto particles = parse::decodeBytes<std::vector<Particles>>(*output);
    ASSERT_TRUE(particles);
    ASSERT_EQ(particles->size(), 1u);
    ASSERT_EQ(particles->front().data_size(), 2);
    std::uint32_t caller = 0;
    for(std::size_t i = 16; i < 20; ++i) caller = (caller << 8) | connector->bytes[i];
    EXPECT_EQ(particles->front().data(1), caller ^ 7u);

    record.mutable_connector()->set_name("BlockedCaller");
    record.mutable_connector()->set_condition_args(0, -1);
    ASSERT_TRUE(runAwaitable(fixture.io_context, loader::deployConnector(
        *fixture.evm_instance, fixture.registry, record, fixture.storage_path)));
    const auto blocked = generate("BlockedCaller");
    ASSERT_TRUE(reverted(blocked));
    const auto decoded = parse::decodeBytes<pt::PTExecuteError>(blocked.error().result_bytes);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->kind, pt::PTExecuteError::Kind::CONDITION_NOT_MET);
}

TEST_F(UnitTest, PT_Transformation_SparseOffsets_PreserveDuplicatesBoundsAndOverflow)
{
    PublicationFixture fixture("sparse_offset_evaluation");
    TransformationRecord record;
    record.set_owner(chain::addressToHex(fixture.owner));
    record.mutable_transformation()->set_name("SparseAdd");
    record.mutable_transformation()->set_args_count(1);
    record.mutable_transformation()->set_sol_src("return x + args[0];");
    const auto transformation = runAwaitable(fixture.io_context, loader::deployTransformation(
        *fixture.evm_instance, fixture.registry, record, fixture.storage_path));
    ASSERT_TRUE(transformation);
    const auto evaluate = [&](const std::uint32_t start, const std::vector<std::uint32_t> & offsets, const std::uint32_t increment)
    {
        return runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.owner, *transformation, fixture.encodeRegistryCall("runAt(uint32,uint32,uint32[],uint32[])",
                {pt::abi::uintComponent(start), pt::abi::uintComponent(0), pt::abi::uint32ArrayComponent(offsets),
                    pt::abi::uint32ArrayComponent({increment})}), evm::DEFAULT_GAS_LIMIT, 0));
    };
    const std::vector<std::pair<std::vector<std::uint32_t>, std::vector<std::uint32_t>>> cases{
        {{}, {}}, {{0, 0, 2, 2, 5}, {7, 7, 13, 13, 22}}, {{1, 1000}, {10, 3007}},
        {{2, 1, 5}, {13, 0, 0}}, {{5, 1}, {0, 0}}, {{0, 0, 1, 0}, {7, 7, 0, 0}}};
    for(const auto & [offsets, expected] : cases)
    {
        const auto result = evaluate(7, offsets, 3);
        ASSERT_TRUE(result);
        const auto values = chain::decodeAbiUint32Array(result->data(), result->size(), 32);
        ASSERT_TRUE(values);
        EXPECT_EQ(*values, expected);
    }
    const auto overflow = evaluate(std::numeric_limits<std::uint32_t>::max() - 1, {3, 1, 2}, 1);
    ASSERT_TRUE(reverted(overflow));
    EXPECT_EQ(chain::bytesToHex(overflow.error().result_bytes),
        "0x4e487b710000000000000000000000000000000000000000000000000000000000000011");
}

namespace
{
    // The origin protocol whose registry the replay test imports from.
    const pt::OriginProtocol & originProtocol()
    {
        const pt::OriginProtocol * protocol =
            pt::findOriginProtocol(chain::bytes32ToHex(chain::keccakString("hypermusic.pt")), 1);
        if(!protocol) throw std::runtime_error("the hypermusic.pt 1 origin protocol is not listed");
        return *protocol;
    }

    std::string functionName(const std::string_view signature)
    {
        return std::string(signature.substr(0, signature.find('(')));
    }

    // Stand-ins for entities a registry of the origin protocol deployed: plain contracts
    // reporting another protocol version, whose state the constructor writes. The connector
    // resolves its transformation by name in its constructor, through its registry argument
    // and with the origin protocol's lookups. Its constructor takes (registry, contentHash,
    // metadataHash), the registry argument where the origin protocol puts it.
    std::string originStandIns()
    {
        const pt::OriginProtocol & protocol = originProtocol();
        const auto transformation = static_cast<std::size_t>(pt::EntityKind::TRANSFORMATION);
        const std::string contains = functionName(protocol.contains_signatures.at(transformation));
        const std::string lookup = functionName(protocol.address_signatures.at(transformation));
        const std::string version = std::to_string(rpc::PT_PROTOCOL_VERSION + 1);
        return
            "// SPDX-License-Identifier: GPL-3.0\n"
            "pragma solidity >=0.8.2 <0.9.0;\n"
            "interface IOriginLookup {\n"
            "    function " + contains + "(string calldata name) external view returns (bool);\n"
            "    function " + lookup + "(string calldata name) external view returns (address);\n"
            "}\n"
            "contract OriginTf {\n"
            "    bytes32 private _content; bytes32 private _metadata;\n"
            "    constructor(bytes32 content, bytes32 metadata) { _content = content; _metadata = metadata; }\n"
            "    function ptKind() external pure returns (uint8) { return 1; }\n"
            "    function ptVersion() external pure returns (uint64) { return " + version + "; }\n"
            "    function getName() external pure returns (string memory) { return \"OriginTf\"; }\n"
            "    function contentHash() external view returns (bytes32) { return _content; }\n"
            "    function metadataHash() external view returns (bytes32) { return _metadata; }\n"
            "    function getArgsCount() external pure returns (uint32) { return 0; }\n"
            "}\n"
            "contract OriginConnector {\n"
            "    address public pinned; bytes32 private _content; bytes32 private _metadata;\n"
            "    constructor(address registryAddr, bytes32 content, bytes32 metadata) {\n"
            "        require(IOriginLookup(registryAddr)." + contains + "(\"OriginTf\"));\n"
            "        pinned = IOriginLookup(registryAddr)." + lookup + "(\"OriginTf\");\n"
            "        _content = content; _metadata = metadata;\n"
            "    }\n"
            "    function ptKind() external pure returns (uint8) { return 0; }\n"
            "    function ptVersion() external pure returns (uint64) { return " + version + "; }\n"
            "    function getName() external pure returns (string memory) { return \"OriginConnector\"; }\n"
            "    function contentHash() external view returns (bytes32) { return _content; }\n"
            "    function metadataHash() external view returns (bytes32) { return _metadata; }\n"
            "}\n";
    }

    std::vector<std::uint8_t> withWords(std::vector<std::uint8_t> code, const std::vector<pt::abi::Component> & words)
    {
        const std::vector<std::uint8_t> encoded = pt::abi::encodeTuple(words);
        code.insert(code.end(), encoded.begin(), encoded.end());
        return code;
    }
}

// A connector imported from a registry of another protocol is replayed on the local EVM from the
// creation code the chain ran, against replicas of the dependencies it pinned, whatever their
// names resolve to; each replica runs the chain's runtime code, and the connector is then
// resolvable by name in the local registry.
TEST_F(UnitTest, PT_Loader_ReplaysAnOriginConnectorWithTheDependenciesItPinned)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("origin_replay");
    const pt::OriginProtocol & protocol = originProtocol();
    ASSERT_EQ(protocol.connector_registry_argument_from_end, 3 * 32u);
    const auto transformation_code = runAwaitable(fixture.io_context, fixture.evm_instance->compileSource(
        "OriginStandIns.sol", originStandIns(), "OriginTf", fixture.storage_path / "origin"));
    const auto connector_code = runAwaitable(fixture.io_context, fixture.evm_instance->compileSource(
        "OriginStandIns.sol", originStandIns(), "OriginConnector", fixture.storage_path / "origin"));
    ASSERT_TRUE(transformation_code.has_value());
    ASSERT_TRUE(connector_code.has_value());

    const std::string source_id = "eip155:1:0x00000000000000000000000000000000000000ab";
    const chain::Address origin = makeAddressFromByte(0xB0);
    const chain::Address chain_transformation = makeAddressFromByte(0x71);
    const chain::Address chain_connector = makeAddressFromByte(0x72);
    const evmc::bytes32 content = chain::keccakString("content");
    const evmc::bytes32 metadata = chain::keccakString("metadata");

    // What the projector records for an imported origin connector and the transformation
    // it pinned, which no longer has a name of its own.
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.putChainCreationCode(source_id, chain_transformation,
        withWords(transformation_code->creation_code, {pt::abi::bytes32Component(content), pt::abi::bytes32Component(metadata)}))));
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.putOriginEntity(source_id, registry::OriginEntity{
        .kind = pt::EntityKind::TRANSFORMATION, .name = "OriginTf", .address = chain_transformation, .origin = origin,
        .protocol_id = protocol.protocolId(), .protocol_version = protocol.protocol_version,
        .runtime_code_hash = chain::bytes32ToHex(chain::keccakBytes(transformation_code->runtime_code))})));
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.putChainCreationCode(source_id, chain_connector,
        withWords(connector_code->creation_code, {pt::abi::addressComponent(origin),
            pt::abi::bytes32Component(content), pt::abi::bytes32Component(metadata)}))));
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.putDependencyPins(source_id, chain_connector,
        {pt::DependencyPin{.kind = pt::EntityKind::TRANSFORMATION, .name = "OriginTf", .address = chain_transformation}})));
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.putOriginEntity(source_id, registry::OriginEntity{
        .kind = pt::EntityKind::CONNECTOR, .name = "OriginConnector", .address = chain_connector, .origin = origin,
        .protocol_id = protocol.protocolId(), .protocol_version = protocol.protocol_version,
        .runtime_code_hash = chain::bytes32ToHex(chain::keccakBytes(connector_code->runtime_code))})));

    ConnectorRecord record;
    record.set_owner(chain::addressToHex(fixture.owner));
    record.mutable_connector()->set_name("OriginConnector");
    record.mutable_connector()->add_dimensions()->add_transformations()->set_name("OriginTf");
    const registry::EntitySource source{
        .source_id = source_id,
        .chain_namespace = "eip155:1",
        .chain_id = 1,
        .registry_address = "0x00000000000000000000000000000000000000ab",
        .content_hash = chain::bytes32ToHex(content),
        .metadata_hash = chain::bytes32ToHex(metadata),
        .runtime_code_hash = chain::bytes32ToHex(chain::keccakBytes(connector_code->runtime_code)),
        .block_hash = chain::bytes32ToHex(chain::keccakString("block")),
        .log_index = 1};
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.addConnectorVersion(
        source, chain_connector, record, std::nullopt, absl::flat_hash_map<std::string, Connector>{})));

    std::string failure;
    ASSERT_TRUE(runAwaitable(fixture.io_context, loader::ensureConnectorDeployed(
        *fixture.evm_instance, fixture.registry, "OriginConnector", fixture.storage_path, &failure))) << failure;

    // The local registry resolves the connector's replica by name ...
    const auto replica = fixture.callRegistry(fixture.owner, fixture.encodeRegistryCall("resolve(uint8,string)",
        {pt::abi::uintComponent(0), pt::abi::stringComponent("OriginConnector")}));
    ASSERT_TRUE(replica.has_value());
    const auto replica_address = chain::readAddressWord(*replica);
    ASSERT_TRUE(replica_address && *replica_address != chain::Address{});

    // ... which calls the replica of the transformation it pinned.
    const chain::Address view = fixture.evm_instance->getOriginRegistryViewAddress();
    const auto replicaOf = [&](const chain::Address & chain_address)
    {
        auto call = chain::constructSelector("replicaOf(address)");
        const auto argument = pt::abi::encodeTuple({pt::abi::addressComponent(chain_address)});
        call.insert(call.end(), argument.begin(), argument.end());
        const auto answer = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.owner, view, std::move(call), evm::DEFAULT_GAS_LIMIT, 0));
        return answer ? chain::readAddressWord(*answer) : std::nullopt;
    };
    EXPECT_EQ(replicaOf(chain_connector), replica_address);
    const auto pinned = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
        fixture.owner, *replica_address, chain::constructSelector("pinned()"), evm::DEFAULT_GAS_LIMIT, 0));
    ASSERT_TRUE(pinned.has_value());
    const auto pinned_replica = replicaOf(chain_transformation);
    ASSERT_TRUE(pinned_replica && *pinned_replica != chain::Address{});
    EXPECT_EQ(chain::readAddressWord(*pinned), pinned_replica);

    // A replica that would not run the chain's runtime code is refused.
    const chain::Address diverging = makeAddressFromByte(0x73);
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.putChainCreationCode(source_id, diverging,
        withWords(transformation_code->creation_code, {pt::abi::bytes32Component(content), pt::abi::bytes32Component(metadata)}))));
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.putOriginEntity(source_id, registry::OriginEntity{
        .kind = pt::EntityKind::TRANSFORMATION, .name = "OriginTf", .address = diverging, .origin = origin,
        .protocol_id = protocol.protocolId(), .protocol_version = protocol.protocol_version,
        .runtime_code_hash = chain::bytes32ToHex(chain::keccakString("other runtime"))})));
    TransformationRecord diverging_record;
    diverging_record.set_owner(chain::addressToHex(fixture.owner));
    diverging_record.mutable_transformation()->set_name("OriginTf");
    registry::EntitySource diverging_source = source;
    diverging_source.runtime_code_hash = chain::bytes32ToHex(chain::keccakString("other runtime"));
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.registry.addTransformationVersion(diverging_source, diverging, diverging_record)));
    std::string diverging_failure;
    EXPECT_FALSE(runAwaitable(fixture.io_context, loader::ensureTransformationDeployed(
        *fixture.evm_instance, fixture.registry, "OriginTf", fixture.storage_path, &diverging_failure)));
    EXPECT_NE(diverging_failure.find("runtime code"), std::string::npos) << diverging_failure;
}
