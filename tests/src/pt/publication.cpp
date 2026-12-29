#include "unit-tests.hpp"
#include "pt_reads.hpp"
#include "runner_calls.hpp"

#include <algorithm>
#include <array>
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
#include <tuple>
#include <vector>

#ifndef DECENTRALISED_ART_TEST_SOLC_PATH
    #error "DECENTRALISED_ART_TEST_SOLC_PATH is not defined"
#endif

#ifndef DECENTRALISED_ART_TEST_PT_PATH
    #error "DECENTRALISED_ART_TEST_PT_PATH is not defined"
#endif

using namespace dcn;
using namespace dcn::tests;

// Authorization and event invariants of the registry publication path.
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
        chain::Address author{};

        explicit PublicationFixture(const std::string & suffix)
            : registry(io_context)
            , storage_path(makeStoragePath(suffix))
            , author(makeAddressFromByte(0x61))
        {
            evm_instance = std::make_unique<evm::EVM>(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
            io_context.run();

            (void)runAwaitable(io_context, evm_instance->addAccount(author, evm::DEFAULT_GAS_LIMIT));
            (void)runAwaitable(io_context, evm_instance->setGas(author, evm::DEFAULT_GAS_LIMIT));
        }

        std::expected<chain::Address, pt::PTDeployError> publishTransformation(
            const std::string & name,
            const chain::Address & record_author)
        {
            TransformationRecord record;
            record.set_author(chain::addressToHex(record_author));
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

TEST_F(UnitTest, PT_CustomErrors_EntityCallsPreserveValidation)
{
    PublicationFixture fixture("entity_custom_errors");

    TransformationRecord transformation;
    transformation.set_author(chain::addressToHex(fixture.author));
    transformation.mutable_transformation()->set_name("CheckedTransform");
    transformation.mutable_transformation()->set_args_count(1);
    transformation.mutable_transformation()->set_sol_src("return x + args[0];");
    const auto transformation_address = runAwaitable(fixture.io_context,
        loader::deployTransformation(*fixture.evm_instance, fixture.registry, transformation, fixture.storage_path));
    ASSERT_TRUE(transformation_address);

    ConditionRecord condition;
    condition.set_author(chain::addressToHex(fixture.author));
    condition.mutable_condition()->set_name("CheckedCondition");
    condition.mutable_condition()->set_args_count(1);
    condition.mutable_condition()->set_sol_src("return args[0] > 0;");
    const auto condition_address = runAwaitable(fixture.io_context,
        loader::deployCondition(*fixture.evm_instance, fixture.registry, condition, fixture.storage_path));
    ASSERT_TRUE(condition_address);

    ConnectorRecord connector;
    connector.set_author(chain::addressToHex(fixture.author));
    connector.mutable_connector()->set_name("CheckedConnector");
    connector.mutable_connector()->add_dimensions();
    const auto connector_address = runAwaitable(fixture.io_context,
        loader::deployConnector(*fixture.evm_instance, fixture.registry, connector, fixture.storage_path));
    ASSERT_TRUE(connector_address);

    const auto expect_error = [&](const chain::Address & address, const std::string & signature,
        const std::vector<pt::abi::Component> & arguments, const std::string & error)
    {
        SCOPED_TRACE(signature);
        runAwaitable(fixture.io_context, fixture.evm_instance->setGas(fixture.author, evm::DEFAULT_GAS_LIMIT));
        const auto result = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.author, address, fixture.encodeRegistryCall(signature, arguments), evm::DEFAULT_GAS_LIMIT, 0));
        ASSERT_TRUE(reverted(result));
        EXPECT_EQ(result.error().result_bytes, chain::constructSelector(error));
    };
    const auto empty_array = pt::abi::Component{.dynamic = true, .data = std::vector<std::uint8_t>(32, 0)};
    const auto zero = pt::abi::uintComponent(0);
    const auto one = pt::abi::uintComponent(1);
    expect_error(*transformation_address, "run(uint32,uint32[])", {zero, empty_array}, "ArgumentCountMismatch()");
    expect_error(*transformation_address, "runAt(uint32,uint32,uint32[],uint32[])",
        {zero, zero, empty_array, empty_array}, "ArgumentCountMismatch()");
    expect_error(*condition_address, "check(int32[])", {empty_array}, "ArgumentCountMismatch()");
    expect_error(*connector_address, "getScalarHash(uint32)", {one}, "ScalarIdOutOfRange()");
    const auto runner = fixture.evm_instance->getRunnerAddress();
    const auto registry_address = pt::abi::addressComponent(fixture.evm_instance->getRegistryAddress());
    const auto missing = pt::abi::stringComponent("MissingConnector");
    expect_error(runner, "gen(address,string,uint32,(uint32,uint32,uint32)[])",
        {registry_address, missing, zero, empty_array}, "InvalidParticlesCount()");
    expect_error(runner, "gen(address,string,uint32,(uint32,uint32,uint32)[])",
        {registry_address, missing, one, empty_array}, "RunnerConnectorMissing()");
}

// A successful publication registers the entity under its sender, who becomes its author.
TEST_F(UnitTest, PT_Publication_RegistersEntityAuthoredByItsSender)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("register_author");

    const auto published = fixture.publishTransformation("PublishedTransform", fixture.author);
    ASSERT_TRUE(published.has_value())
        << std::format("publish failed: kind={}", static_cast<int>(published.error().kind));
    EXPECT_NE(*published, chain::Address{});

    const auto entity_author = fixture.callRegistry(
        fixture.author,
        fixture.encodeRegistryCall(
            "authorOf(uint8,string)",
            {pt::abi::uintComponent(static_cast<std::uint64_t>(pt::EntityKind::TRANSFORMATION)),
             pt::abi::stringComponent("PublishedTransform")}));
    ASSERT_TRUE(entity_author.has_value());
    EXPECT_EQ(chain::readAddressWord(*entity_author), fixture.author);

    // The published entity itself has no upgrade owner.
    const auto entity_get_author = runAwaitable(
        fixture.io_context, evm::fetchOwner(*fixture.evm_instance, *published));
    EXPECT_FALSE(entity_get_author.has_value());
}

// Publishing the same name twice is refused, so a name is claimed exactly once.
TEST_F(UnitTest, PT_Publication_DuplicateName_IsRefused)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("duplicate_name");

    ASSERT_TRUE(fixture.publishTransformation("DuplicateTransform", fixture.author).has_value());

    const auto second = fixture.publishTransformation("DuplicateTransform", fixture.author);
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error().kind, pt::PTDeployError::Kind::TRANSFORMATION_ALREADY_REGISTERED);
}

// The registry refuses an empty name or a zero content hash before anything is deployed:
// creation code is arbitrary, so these are the registry's own invariants.
TEST_F(UnitTest, PT_Publication_RefusesEmptyNameAndZeroHashes)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("publication_fields");

    pt::Publication valid;
    valid.kind = pt::EntityKind::TRANSFORMATION;
    valid.name = "CheckedFields";
    valid.content_hash = chain::keccakString("content");
    const std::vector<std::uint8_t> creation_code{0x60, 0x00, 0x60, 0x00, 0xF3};

    const auto refusal = [&](const pt::Publication & publication)
    {
        const auto result = fixture.callRegistry(fixture.author, pt::encodePublishCall(creation_code, publication));
        return reverted(result) ? result.error().result_bytes : std::vector<std::uint8_t>{};
    };

    pt::Publication unnamed = valid;
    unnamed.name.clear();
    EXPECT_EQ(refusal(unnamed), chain::constructSelector("EmptyEntityName()"));
    pt::Publication no_content = valid;
    no_content.content_hash = evmc::bytes32{};
    EXPECT_EQ(refusal(no_content), chain::constructSelector("ZeroContentHash()"));
    // Past the field checks, code that leaves no runtime behind is refused next.
    EXPECT_EQ(refusal(valid), chain::constructSelector("EmptyRuntimeCode()"));
}

// Whoever sends a publication is the author of what it registers: there is no way to publish
// on someone else's behalf. A connector's author is read from its clone, any other's from the
// registry entry; an unregistered name has none.
TEST_F(UnitTest, PT_Publication_SenderBecomesTheAuthor)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    PublicationFixture fixture("sender_author");

    TransformationRecord record;
    record.set_author(chain::addressToHex(fixture.author));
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
    EXPECT_EQ(*address, pt::predictEntityAddress(fixture.evm_instance->getRegistryAddress(),
        pt::EntityKind::TRANSFORMATION, "SentTransform", prepared->creation_code));

    ConnectorRecord connector;
    connector.set_author(chain::addressToHex(fixture.author));
    connector.mutable_connector()->set_name("SentConnector");
    connector.mutable_connector()->add_dimensions();
    ASSERT_TRUE(runAwaitable(fixture.io_context,
        loader::deployConnector(*fixture.evm_instance, fixture.registry, connector, fixture.storage_path)));

    const auto authorOf = [&](const pt::EntityKind kind, const std::string & name)
    {
        const auto word = fixture.callRegistry(sender, fixture.encodeRegistryCall("authorOf(uint8,string)",
            {pt::abi::uintComponent(static_cast<std::uint64_t>(kind)), pt::abi::stringComponent(name)}));
        return word ? chain::readAddressWord(*word) : std::nullopt;
    };
    EXPECT_EQ(authorOf(pt::EntityKind::TRANSFORMATION, "SentTransform"), sender);
    EXPECT_EQ(authorOf(pt::EntityKind::CONNECTOR, "SentConnector"), fixture.author);
    EXPECT_EQ(authorOf(pt::EntityKind::CONDITION, "SentTransform"), chain::Address{});
    EXPECT_EQ(authorOf(pt::EntityKind::CONNECTOR, "Unregistered"), chain::Address{});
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
        fixture.author,
        fixture.encodeRegistryCall("changeOwner(address)", {pt::abi::addressComponent(fixture.author)}));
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
    record.set_author(chain::addressToHex(makeAddressFromByte(0x42)));
    record.mutable_transformation()->set_name("BrokenAdd");
    record.mutable_transformation()->set_sol_src("this is not solidity");
    const auto prepared = runAwaitable(
        fixture.io_context,
        loader::prepareTransformationPublication(*fixture.evm_instance, record, fixture.storage_path));
    ASSERT_FALSE(prepared.has_value());
    EXPECT_EQ(prepared.error().kind, pt::PTDeployError::Kind::INVALID_INPUT);
}

namespace
{
    std::optional<chain::Address> resolveLocal(PublicationFixture & fixture, const pt::EntityKind kind, const std::string & name)
    {
        const auto output = fixture.callRegistry(fixture.author, fixture.encodeRegistryCall("resolve(uint8,string)",
            {pt::abi::uintComponent(static_cast<std::uint64_t>(kind)), pt::abi::stringComponent(name)}));
        return output ? chain::readAddressWord(*output) : std::nullopt;
    }

    std::optional<evmc::bytes32> registryWord(PublicationFixture & fixture, const std::string & signature, const std::string & name)
    {
        const auto output = fixture.callRegistry(fixture.author, fixture.encodeRegistryCall(signature,
            {pt::abi::uintComponent(static_cast<std::uint64_t>(pt::EntityKind::CONNECTOR)), pt::abi::stringComponent(name)}));
        if(!output || output->size() != 32) return std::nullopt;
        evmc::bytes32 word{};
        std::copy_n(output->data(), 32, word.bytes);
        return word;
    }

    // The 4-byte selector a revert starts with.
    std::vector<std::uint8_t> revertSelector(const auto & result)
    {
        if(result || result.error().result_bytes.size() < 4) return {};
        return std::vector<std::uint8_t>(result.error().result_bytes.begin(), result.error().result_bytes.begin() + 4);
    }
}

// Every definition the registry deploys must describe a connector the implementation can run:
// a malformed one reverts with the error naming the defect, before anything is deployed.
TEST_F(UnitTest, PT_ConnectorFactory_RejectsMalformedDefinitions)
{
    PublicationFixture fixture("connector_definition_checks");
    ASSERT_TRUE(fixture.publishTransformation("FactoryTx", fixture.author));
    ASSERT_TRUE(fixture.publishTransformation("SpareTx", fixture.author));
    const auto factory_tx = resolveLocal(fixture, pt::EntityKind::TRANSFORMATION, "FactoryTx");
    const auto spare_tx = resolveLocal(fixture, pt::EntityKind::TRANSFORMATION, "SpareTx");
    ASSERT_TRUE(factory_tx && spare_tx);

    pt::Publication publication{.kind = pt::EntityKind::CONNECTOR, .name = "FactoryConnector",
        .content_hash = chain::keccakString("content")};
    using Bytes = std::vector<std::uint8_t>;
    const auto dependency = [](const std::uint8_t kind, const chain::Address & address)
    {
        Bytes entry{kind};
        entry.insert(entry.end(), address.bytes, address.bytes + 20);
        return entry;
    };
    const auto definition = [](const std::vector<Bytes> & dependencies, const Bytes & body)
    {
        Bytes out{static_cast<std::uint8_t>(dependencies.size())};
        for(const Bytes & entry : dependencies) out.insert(out.end(), entry.begin(), entry.end());
        out.insert(out.end(), body.begin(), body.end());
        return out;
    };
    // No condition | one dimension: no composite, one operation of dependency 0 without arguments,
    // no binding | no static running instance.
    const Bytes body{0xFF, 0x00, 0x01, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const Bytes valid = definition({dependency(1, *factory_tx)}, body);
    const std::vector<std::string> names{"FactoryTx"};
    const auto publish = [&](const Bytes & bytes, const std::vector<std::string> & dependency_names)
    {
        return fixture.callRegistry(fixture.author, pt::encodePublishConnectorCall(publication, bytes, dependency_names));
    };
    const auto rejects = [&](const Bytes & bytes, const std::vector<std::string> & dependency_names, const std::string & error)
    {
        SCOPED_TRACE(error);
        const auto result = publish(bytes, dependency_names);
        ASSERT_TRUE(reverted(result));
        EXPECT_EQ(revertSelector(result), chain::constructSelector(error));
    };

    Bytes trailing = valid;
    trailing.push_back(0);
    rejects(trailing, names, "ConnectorDefinitionMalformed()");
    rejects(Bytes(valid.begin(), valid.end() - 1), names, "ConnectorDefinitionMalformed()");
    rejects(definition({dependency(1, *factory_tx)}, {0xFF, 0x00, 0x00, 0x00, 0x00, 0x00}), names, "ZeroDimensions()");
    rejects(definition({dependency(1, *factory_tx)}, {0xFF, 0x00, 0x01, 0xFF, 0x01, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00}), names,
        "ConnectorDependencyMismatch()");
    rejects(definition({dependency(0, *factory_tx)}, body), names, "ConnectorDependencyMismatch()");
    rejects(definition({dependency(1, makeAddressFromByte(0x5A))}, body), names, "ConnectorDependencyMismatch()");
    rejects(definition({dependency(1, *factory_tx), dependency(1, *spare_tx)}, body), {"FactoryTx", "SpareTx"},
        "ConnectorDependencyMismatch()");
    rejects(definition({dependency(1, *factory_tx), dependency(1, *factory_tx)}, body), {"FactoryTx", "FactoryTx"},
        "ConnectorDependencyMismatch()");
    rejects(valid, {}, "ConnectorDependencyMismatch()");
    rejects(definition({dependency(1, *factory_tx)}, {0xFF, 0x00, 0x01, 0xFF, 0x01, 0x00, 0x01, 0, 0, 0, 7, 0x00, 0x00, 0x00, 0x00}),
        names, "TransformationArgumentsMismatch(bytes32)");
    rejects(definition({dependency(1, *factory_tx)}, {0xFF, 0x00, 0x01, 0xFF, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}),
        names, "ConnectorDimensionsMismatch(bytes32)");
    rejects(definition({dependency(1, *factory_tx)}, {0xFF, 0x01, 0, 0, 0, 1, 0x01, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}),
        names, "ConditionArgumentsMismatch(bytes32)");
    rejects(definition({dependency(1, *factory_tx)}, {0xFF, 0x00, 0x01, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40}),
        names, "ConnectorDefinitionMalformed()");
    rejects(definition({dependency(1, *factory_tx)}, {0xFF, 0x00, 0x01, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 2, 1, 1, 1, 1, 1}),
        names, "ConnectorDimensionsMismatch(bytes32)");
    // 7000 four-byte static running instances: past the most args a clone can carry, refused
    // before any label is computed.
    Bytes oversized{0xFF, 0x00, 0x01, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x1B, 0x58, 0x01};
    for(std::uint16_t position = 0; position < 7000; ++position)
        oversized.insert(oversized.end(), {static_cast<std::uint8_t>(position >> 8), static_cast<std::uint8_t>(position), 0, 0});
    rejects(definition({dependency(1, *factory_tx)}, oversized), names, "ConnectorTooLarge()");

    // A connector is never deployed from creation code the caller supplies.
    const auto creation_code = fixture.callRegistry(fixture.author, pt::encodePublishCall(Bytes{0x60, 0x00, 0x60, 0x00, 0xf3}, publication));
    ASSERT_TRUE(reverted(creation_code));
    EXPECT_EQ(revertSelector(creation_code), chain::constructSelector("EntityKindMismatch()"));

    const auto published = publish(valid, names);
    ASSERT_TRUE(published);
    const auto address = chain::readAddressWord(*published);
    ASSERT_TRUE(address);
    EXPECT_EQ(resolveLocal(fixture, pt::EntityKind::CONNECTOR, "FactoryConnector"), address);

    // The clone runs only the implementation's getters: there is nothing to initialize or upgrade.
    for(const std::string & signature : {std::string("upgradeToAndCall(address,bytes)"), std::string("initialize()")})
    {
        auto call = signature == "initialize()" ? chain::constructSelector(signature)
            : fixture.encodeRegistryCall(signature, {pt::abi::addressComponent(*address), pt::abi::bytesComponent(Bytes{})});
        EXPECT_TRUE(reverted(runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.author, *address, std::move(call), evm::DEFAULT_GAS_LIMIT, 0)))) << signature;
    }
}

// A connector names its dependencies by address, and each pinned address must be the entity
// its name resolves to when the connector is published.
TEST_F(UnitTest, PT_ConnectorFactory_DependenciesArePinnedByAddress)
{
    PublicationFixture fixture("connector_dependency_identity");
    ASSERT_TRUE(fixture.publishTransformation("CapturedTransform", fixture.author));
    ASSERT_TRUE(fixture.publishTransformation("OtherTransform", fixture.author));
    ConnectorRecord record;
    record.set_author(chain::addressToHex(fixture.author));
    record.mutable_connector()->set_name("CapturedConnector");
    record.mutable_connector()->add_dimensions()->add_transformations()->set_name("CapturedTransform");
    const auto prepared = runAwaitable(fixture.io_context,
        loader::prepareConnectorPublication(*fixture.evm_instance, record, fixture.storage_path));
    ASSERT_TRUE(prepared);
    EXPECT_TRUE(prepared->creation_code.empty());
    ASSERT_TRUE(prepared->connector);

    ASSERT_TRUE(runAwaitable(fixture.io_context, loader::deployConnector(
        *fixture.evm_instance, fixture.registry, record, fixture.storage_path)));

    // The publisher is the connector's author.
    const auto author_word = registryWord(fixture, "authorOf(uint8,string)", "CapturedConnector");
    ASSERT_TRUE(author_word);
    EXPECT_TRUE(std::equal(fixture.author.bytes, fixture.author.bytes + 20, author_word->bytes + 12));

    // The connector runs the transformation it pins.
    const auto particles = generateParticles(fixture.io_context, *fixture.evm_instance, fixture.author,
        fixture.evm_instance->getRunnerAddress(), fixture.evm_instance->getRegistryAddress(), "CapturedConnector", 3);
    ASSERT_TRUE(particles) << particles.error();
    ASSERT_EQ(particles->size(), 1u);
    EXPECT_EQ(particles->front().data_size(), 3);

    // Another entity pinned under the dependency's name does not publish.
    const auto other = resolveLocal(fixture, pt::EntityKind::TRANSFORMATION, "OtherTransform");
    ASSERT_TRUE(other);
    const auto mispinned = encodeConnectorDefinition(record.connector(),
        pt::DependencyAddresses{{{pt::EntityKind::TRANSFORMATION, "CapturedTransform"}, *other}});
    ASSERT_TRUE(mispinned);
    pt::Publication publication = prepared->publication;
    publication.name = "MispinnedConnector";
    const auto stale = fixture.callRegistry(fixture.author,
        pt::encodePublishConnectorCall(publication, mispinned->bytes, mispinned->dependency_names));
    ASSERT_TRUE(reverted(stale));
    EXPECT_EQ(revertSelector(stale), chain::constructSelector("ConnectorDependencyMismatch()"));
}

TEST_F(UnitTest, PT_ConnectorFactory_ExecutesConditionsArgumentsAndPrimitiveCallerOnChain)
{
    PublicationFixture fixture("connector_semantic_execution");
    TransformationRecord transformation;
    transformation.set_author(chain::addressToHex(fixture.author));
    transformation.mutable_transformation()->set_name("ConnectorCaller");
    transformation.mutable_transformation()->set_args_count(1);
    transformation.mutable_transformation()->set_sol_src("return uint32(uint160(msg.sender)) ^ args[0];");
    ASSERT_TRUE(runAwaitable(fixture.io_context, loader::deployTransformation(
        *fixture.evm_instance, fixture.registry, transformation, fixture.storage_path)));
    ConditionRecord condition;
    condition.set_author(chain::addressToHex(fixture.author));
    condition.mutable_condition()->set_name("PositiveArgument");
    condition.mutable_condition()->set_args_count(1);
    condition.mutable_condition()->set_sol_src("return args[0] > 0;");
    ASSERT_TRUE(runAwaitable(fixture.io_context, loader::deployCondition(
        *fixture.evm_instance, fixture.registry, condition, fixture.storage_path)));

    ConnectorRecord record;
    record.set_author(chain::addressToHex(fixture.author));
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
            fixture.author, fixture.evm_instance->getRunnerAddress(),
            runnerGenCall(fixture.evm_instance->getRegistryAddress(), name, 2), evm::DEFAULT_GAS_LIMIT, 0));
    };
    const auto particles = generateParticles(fixture.io_context, *fixture.evm_instance, fixture.author,
        fixture.evm_instance->getRunnerAddress(), fixture.evm_instance->getRegistryAddress(), "CheckedCaller", 2);
    ASSERT_TRUE(particles) << particles.error();
    ASSERT_EQ(particles->size(), 1u);
    ASSERT_EQ(particles->front().data_size(), 2);
    // The runner calls the transformation itself: its caller is the runner.
    const chain::Address runner = fixture.evm_instance->getRunnerAddress();
    std::uint32_t caller = 0;
    for(std::size_t i = 16; i < 20; ++i) caller = (caller << 8) | runner.bytes[i];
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

// A generated entity's identity is its kind, the protocol version, its name and its content hash,
// for a name of one word or several: the registry refuses a publication whose identity differs.
// The loader keeps the runtime the registry deployed, which carries the content hash.
TEST_F(UnitTest, PT_Entity_IdentityCarriesKindVersionNameAndContentHash)
{
    PublicationFixture fixture("entity_identity");
    for(const std::string & name : {std::string("Id"), "Two_words_" + std::string(30, 'w'), "Four_words_" + std::string(89, 'f')})
    {
        SCOPED_TRACE(name);
        const auto address = fixture.publishTransformation(name, fixture.author);
        ASSERT_TRUE(address);
        const auto identity = runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.author, *address, chain::constructSelector("identity()"), evm::DEFAULT_GAS_LIMIT, 0));
        ASSERT_TRUE(identity);
        ASSERT_EQ(identity->size(), 5 * 32 + 32 * ((name.size() + 31) / 32));
        EXPECT_EQ(chain::readWordAsSizeT(identity->data(), identity->size(), 0), std::optional<std::size_t>(1));
        EXPECT_EQ(chain::readWordAsSizeT(identity->data(), identity->size(), 32), std::optional<std::size_t>(rpc::PT_PROTOCOL_VERSION));
        const auto name_offset = chain::readWordAsSizeT(identity->data(), identity->size(), 64);
        ASSERT_TRUE(name_offset);
        EXPECT_EQ(chain::decodeAbiString(identity->data(), identity->size(), *name_offset), std::optional(name));

        const auto content_hash = pt::decodeIdentityContentHash(*identity, pt::EntityKind::TRANSFORMATION, name);
        ASSERT_TRUE(content_hash);
        // An identity of another kind, name or version names another entity.
        EXPECT_FALSE(pt::decodeIdentityContentHash(*identity, pt::EntityKind::CONDITION, name));
        EXPECT_FALSE(pt::decodeIdentityContentHash(*identity, pt::EntityKind::TRANSFORMATION, name + "x"));
        auto other_version = *identity;
        other_version[63] ^= 0x01;
        EXPECT_FALSE(pt::decodeIdentityContentHash(other_version, pt::EntityKind::TRANSFORMATION, name));
        EXPECT_FALSE(pt::decodeIdentityContentHash(
            std::span<const std::uint8_t>(*identity).first(4 * 32), pt::EntityKind::TRANSFORMATION, name));
        const auto runtime = runAwaitable(fixture.io_context, fixture.evm_instance->getCode(*address));
        EXPECT_NE(std::search(runtime.begin(), runtime.end(), content_hash->bytes, content_hash->bytes + 32), runtime.end());
        EXPECT_EQ(runAwaitable(fixture.io_context, fixture.registry.getRuntimeCode(chain::bytes32ToHex(*content_hash))),
            std::optional(runtime));
    }
}

// The Runner evaluates a connector's condition with the signed arguments in its code, once per
// generation however often the connector is visited, and refuses the generation when it does not
// hold. A condition that reverts reverts the generation with its own error.
TEST_F(UnitTest, PT_Runner_EvaluatesConditionsWithSignedArgumentsOncePerConnector)
{
    PublicationFixture fixture("runner_conditions");
    TransformationRecord step;
    step.set_author(chain::addressToHex(fixture.author));
    step.mutable_transformation()->set_name("ConditionStep");
    step.mutable_transformation()->set_sol_src("return x + 1;");
    ASSERT_TRUE(runAwaitable(fixture.io_context, loader::deployTransformation(
        *fixture.evm_instance, fixture.registry, step, fixture.storage_path)));
    const auto deployCondition = [&](const std::string & name, const std::uint32_t args_count, const std::string & body)
    {
        ConditionRecord condition;
        condition.set_author(chain::addressToHex(fixture.author));
        condition.mutable_condition()->set_name(name);
        condition.mutable_condition()->set_args_count(args_count);
        condition.mutable_condition()->set_sol_src(body);
        return runAwaitable(fixture.io_context, loader::deployCondition(
            *fixture.evm_instance, fixture.registry, condition, fixture.storage_path)).has_value();
    };
    ASSERT_TRUE(deployCondition("SignedPair", 2, "return args[0] < 0 && args[1] == 5;"));
    ASSERT_TRUE(deployCondition("SevenDivides", 1, "return 7 / args[0] > 0;"));

    // A leaf gated by `condition`, and a root whose three dimensions are that leaf.
    const auto deployPair = [&](const std::string & leaf, const std::string & condition, const std::vector<std::int32_t> & args)
    {
        ConnectorRecord record;
        record.set_author(chain::addressToHex(fixture.author));
        record.mutable_connector()->set_name(leaf);
        record.mutable_connector()->add_dimensions()->add_transformations()->set_name("ConditionStep");
        record.mutable_connector()->set_condition_name(condition);
        for(const std::int32_t arg : args) record.mutable_connector()->add_condition_args(arg);
        if(!runAwaitable(fixture.io_context, loader::deployConnector(
            *fixture.evm_instance, fixture.registry, record, fixture.storage_path))) return false;
        ConnectorRecord root;
        root.set_author(chain::addressToHex(fixture.author));
        root.mutable_connector()->set_name(leaf + "Root");
        for(int i = 0; i < 3; ++i)
        {
            auto * dimension = root.mutable_connector()->add_dimensions();
            dimension->set_composite(leaf);
            dimension->add_transformations()->set_name("ConditionStep");
        }
        return runAwaitable(fixture.io_context, loader::deployConnector(
            *fixture.evm_instance, fixture.registry, root, fixture.storage_path)).has_value();
    };
    ASSERT_TRUE(deployPair("HeldLeaf", "SignedPair", {-3, 5}));
    ASSERT_TRUE(deployPair("BlockedLeaf", "SignedPair", {3, 5}));
    ASSERT_TRUE(deployPair("PanickingLeaf", "SevenDivides", {0}));

    const auto generate = [&](const std::string & name)
    {
        return runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.author, fixture.evm_instance->getRunnerAddress(),
            runnerGenCall(fixture.evm_instance->getRegistryAddress(), name, 2), evm::DEFAULT_GAS_LIMIT, 0));
    };
    const auto particles = generateParticles(fixture.io_context, *fixture.evm_instance, fixture.author,
        fixture.evm_instance->getRunnerAddress(), fixture.evm_instance->getRegistryAddress(), "HeldLeafRoot", 2);
    ASSERT_TRUE(particles) << particles.error();
    ASSERT_EQ(particles->size(), 3u);
    for(const auto & scalar : *particles)
    {
        ASSERT_EQ(scalar.data_size(), 2);
        EXPECT_EQ(scalar.data(1), scalar.data(0) + 1);
    }

    const auto blocked = generate("BlockedLeafRoot");
    ASSERT_TRUE(reverted(blocked));
    std::vector<std::uint8_t> not_met = chain::constructSelector("ConditionNotMet(bytes32)");
    const evmc::bytes32 leaf_name = chain::keccakString("BlockedLeaf");
    not_met.insert(not_met.end(), leaf_name.bytes, leaf_name.bytes + 32);
    EXPECT_EQ(blocked.error().result_bytes, not_met);

    const auto panicking = generate("PanickingLeafRoot");
    ASSERT_TRUE(reverted(panicking));
    std::vector<std::uint8_t> division_by_zero = chain::constructSelector("Panic(uint256)");
    const std::vector<std::uint8_t> code = pt::abi::encodeTuple({pt::abi::uintComponent(0x12)});
    division_by_zero.insert(division_by_zero.end(), code.begin(), code.end());
    EXPECT_EQ(panicking.error().result_bytes, division_by_zero);
}

// runAt returns `count` values from the start without offsets; with offsets, the value at each
// offset, keeping duplicates, and evaluation stops at the last offset.
TEST_F(UnitTest, PT_Transformation_RunAt_EvaluatesRangesAndSparseOffsets)
{
    PublicationFixture fixture("sparse_offset_evaluation");
    TransformationRecord record;
    record.set_author(chain::addressToHex(fixture.author));
    record.mutable_transformation()->set_name("SparseAdd");
    record.mutable_transformation()->set_args_count(1);
    record.mutable_transformation()->set_sol_src("return x + args[0];");
    const auto transformation = runAwaitable(fixture.io_context, loader::deployTransformation(
        *fixture.evm_instance, fixture.registry, record, fixture.storage_path));
    ASSERT_TRUE(transformation);
    const auto evaluate = [&](const std::uint32_t start, const std::uint32_t count,
        const std::vector<std::uint32_t> & offsets, const std::uint32_t increment)
    {
        return runAwaitable(fixture.io_context, fixture.evm_instance->execute(
            fixture.author, *transformation, fixture.encodeRegistryCall("runAt(uint32,uint32,uint32[],uint32[])",
                {pt::abi::uintComponent(start), pt::abi::uintComponent(count), pt::abi::uint32ArrayComponent(offsets),
                    pt::abi::uint32ArrayComponent({increment})}), evm::DEFAULT_GAS_LIMIT, 0));
    };
    struct Case
    {
        std::uint32_t count;
        std::vector<std::uint32_t> offsets;
        std::vector<std::uint32_t> expected;
    };
    const std::vector<Case> cases{
        {0, {}, {}}, {1, {}, {7}}, {4, {}, {7, 10, 13, 16}},
        {9, {0, 0, 2, 2, 5}, {7, 7, 13, 13, 22}}, {0, {1, 1000}, {10, 3007}},
        {0, {2, 1, 5}, {13, 0, 0}}, {0, {5, 1}, {0, 0}}, {0, {0, 0, 1, 0}, {7, 7, 0, 0}}};
    for(const auto & [count, offsets, expected] : cases)
    {
        const auto result = evaluate(7, count, offsets, 3);
        ASSERT_TRUE(result);
        const auto values = chain::decodeAbiUint32Array(result->data(), result->size(), 32);
        ASSERT_TRUE(values);
        EXPECT_EQ(*values, expected);
    }
    // A transformation of this protocol has no other batch entry point.
    EXPECT_TRUE(reverted(runAwaitable(fixture.io_context, fixture.evm_instance->execute(
        fixture.author, *transformation, fixture.encodeRegistryCall("runRange(uint32,uint32,uint32,uint32[])",
            {pt::abi::uintComponent(7), pt::abi::uintComponent(0), pt::abi::uintComponent(4), pt::abi::uint32ArrayComponent({3})}),
        evm::DEFAULT_GAS_LIMIT, 0))));
    const auto overflow = evaluate(std::numeric_limits<std::uint32_t>::max() - 1, 0, {3, 1, 2}, 1);
    ASSERT_TRUE(reverted(overflow));
    EXPECT_EQ(chain::bytesToHex(overflow.error().result_bytes),
        "0x4e487b710000000000000000000000000000000000000000000000000000000000000011");
}

// The runner reads each connector from its code and evaluates its transformations itself: one
// transformation over a whole range in one call (runAt), a cycle of transformations a step at a
// time (run), at the contiguous indexes of a root, at the sorted indexes a composite yields and
// at unsorted ones. scalarPaths names the scalars gen returns, in the same order.
TEST_F(UnitTest, PT_Runner_EvaluatesSingleAndCyclingTransformationsAtAnyIndexes)
{
    PublicationFixture fixture("runner_evaluation_paths");
    const std::string author = chain::addressToHex(fixture.author);
    const auto deployTransformation = [&](const std::string & name, const std::string & body)
    {
        TransformationRecord record;
        record.set_author(author);
        record.mutable_transformation()->set_name(name);
        record.mutable_transformation()->set_args_count(1);
        record.mutable_transformation()->set_sol_src(body);
        return runAwaitable(fixture.io_context, loader::deployTransformation(
            *fixture.evm_instance, fixture.registry, record, fixture.storage_path)).has_value();
    };
    ASSERT_TRUE(deployTransformation("AddArg", "return x + args[0];"));
    ASSERT_TRUE(deployTransformation("MirrorArg", "return args[0] - x;"));

    const auto addOperation = [](Dimension * dimension, const std::string & name, const std::uint32_t argument)
    {
        auto * operation = dimension->add_transformations();
        operation->set_name(name);
        operation->add_args(argument);
    };
    const auto deployConnector = [&](ConnectorRecord record)
    {
        record.set_author(author);
        return runAwaitable(fixture.io_context, loader::deployConnector(
            *fixture.evm_instance, fixture.registry, record, fixture.storage_path)).has_value();
    };

    // Steps: dimension 0 adds 1 per step; dimension 1 adds 1 and 10 in turn.
    ConnectorRecord steps;
    steps.mutable_connector()->set_name("Steps");
    addOperation(steps.mutable_connector()->add_dimensions(), "AddArg", 1);
    Dimension * cycling = steps.mutable_connector()->add_dimensions();
    addOperation(cycling, "AddArg", 1);
    addOperation(cycling, "AddArg", 10);
    ASSERT_TRUE(deployConnector(steps));

    // Spread decomposes Steps at 0, 2, 4, 6; Mirrored at 0, 6, 0, 6.
    ConnectorRecord spread;
    spread.mutable_connector()->set_name("Spread");
    Dimension * spread_dimension = spread.mutable_connector()->add_dimensions();
    spread_dimension->set_composite("Steps");
    addOperation(spread_dimension, "AddArg", 2);
    ASSERT_TRUE(deployConnector(spread));
    ConnectorRecord mirrored;
    mirrored.mutable_connector()->set_name("Mirrored");
    Dimension * mirrored_dimension = mirrored.mutable_connector()->add_dimensions();
    mirrored_dimension->set_composite("Steps");
    addOperation(mirrored_dimension, "MirrorArg", 6);
    ASSERT_TRUE(deployConnector(mirrored));

    // Repeated sorted indexes select the same step without advancing the cycle.
    ConnectorRecord repeated;
    repeated.mutable_connector()->set_name("Repeated");
    Dimension * repeated_dimension = repeated.mutable_connector()->add_dimensions();
    repeated_dimension->set_composite("Steps");
    addOperation(repeated_dimension, "AddArg", 0);
    addOperation(repeated_dimension, "AddArg", 2);
    ASSERT_TRUE(deployConnector(repeated));

    const auto generate = [&](const std::string & name)
    {
        return generateParticles(fixture.io_context, *fixture.evm_instance, fixture.author,
            fixture.evm_instance->getRunnerAddress(), fixture.evm_instance->getRegistryAddress(), name, 4);
    };
    const auto expect = [&](const std::string & name, const std::vector<std::pair<std::string, std::vector<std::uint32_t>>> & expected)
    {
        SCOPED_TRACE(name);
        const auto particles = generate(name);
        ASSERT_TRUE(particles) << particles.error();
        ASSERT_EQ(particles->size(), expected.size());
        for(std::size_t i = 0; i < expected.size(); ++i)
        {
            EXPECT_EQ(particles->at(i).path(), expected[i].first);
            EXPECT_EQ(std::vector<std::uint32_t>(particles->at(i).data().begin(), particles->at(i).data().end()), expected[i].second);
        }
    };
    expect("Steps", {{"/Steps:0", {0, 1, 2, 3}}, {"/Steps:1", {0, 1, 11, 12}}});
    expect("Spread", {{"/Spread:0/Steps:0", {0, 2, 4, 6}}, {"/Spread:0/Steps:1", {0, 11, 22, 33}}});
    expect("Mirrored", {{"/Mirrored:0/Steps:0", {0, 6, 0, 6}}, {"/Mirrored:0/Steps:1", {0, 33, 0, 33}}});
    expect("Repeated", {{"/Repeated:0/Steps:0", {0, 0, 2, 2}}, {"/Repeated:0/Steps:1", {0, 0, 11, 11}}});
}

TEST_F(UnitTest, PT_LocalReplicaRegistration_IsOwnerOnlyAndDeploymentIsCached)
{
    PublicationFixture fixture("local_replica_registration");
    const auto original = fixture.publishTransformation("Archived", fixture.author);
    ASSERT_TRUE(original);
    TransformationRecord record;
    record.set_author(chain::addressToHex(fixture.author));
    record.mutable_transformation()->set_name("Archived");
    record.mutable_transformation()->set_sol_src("return x;");
    const auto prepared = runAwaitable(fixture.io_context, loader::prepareTransformationPublication(
        *fixture.evm_instance, record, fixture.storage_path));
    ASSERT_TRUE(prepared);
    const auto replica = runAwaitable(fixture.io_context, fixture.evm_instance->deployReplica(prepared->creation_code));
    ASSERT_TRUE(replica);
    EXPECT_EQ(runAwaitable(fixture.io_context, fixture.evm_instance->deployReplica(prepared->creation_code)), replica);
    EXPECT_FALSE(runAwaitable(fixture.io_context, fixture.evm_instance->deployReplica({})));

    const auto call = fixture.encodeRegistryCall("registerReplica(uint8,string,address,address)",
        {pt::abi::uintComponent(1), pt::abi::stringComponent("Archived"),
            pt::abi::addressComponent(*replica), pt::abi::addressComponent(fixture.author)});
    EXPECT_TRUE(reverted(fixture.callRegistry(fixture.author, call)));
    EXPECT_TRUE(runAwaitable(fixture.io_context, fixture.evm_instance->registerReplica(1, "Archived", *replica, fixture.author)));
    const auto resolve = fixture.encodeRegistryCall("resolve(uint8,string)",
        {pt::abi::uintComponent(1), pt::abi::stringComponent("Archived")});
    const auto result = fixture.callRegistry(fixture.author, resolve);
    ASSERT_TRUE(result);
    EXPECT_EQ(chain::readAddressWord(*result), replica);
    EXPECT_FALSE(runAwaitable(fixture.io_context, fixture.evm_instance->registerReplica(1, "Archived", {}, fixture.author)));

    const auto select = fixture.encodeRegistryCall("selectLocal(uint8,string)",
        {pt::abi::uintComponent(1), pt::abi::stringComponent("Archived")});
    EXPECT_TRUE(reverted(fixture.callRegistry(fixture.author, select)));
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.evm_instance->registerReplica(1, "Archived", *replica, fixture.author)));
    const auto restored = fixture.callRegistry(fixture.evm_instance->getGenesisAddress(), select);
    ASSERT_TRUE(restored);
    EXPECT_EQ(chain::readAddressWord(*restored), std::optional{*original});
    const auto selected = fixture.callRegistry(fixture.author, resolve);
    ASSERT_TRUE(selected);
    EXPECT_EQ(chain::readAddressWord(*selected), std::optional{*original});

    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.evm_instance->registerReplica(1, "ReplicaOnly", *replica, fixture.author)));
    const auto empty = fixture.callRegistry(fixture.evm_instance->getGenesisAddress(),
        fixture.encodeRegistryCall("selectLocal(uint8,string)",
            {pt::abi::uintComponent(1), pt::abi::stringComponent("ReplicaOnly")}));
    ASSERT_TRUE(empty);
    EXPECT_EQ(chain::readAddressWord(*empty), chain::Address{});
    ASSERT_TRUE(runAwaitable(fixture.io_context, fixture.evm_instance->registerReplica(1, "PublishAfterReplica", *replica, fixture.author)));
    EXPECT_TRUE(fixture.publishTransformation("PublishAfterReplica", fixture.author));
}

namespace
{
    // Publishes `connector` from the fixture's author, naming each dependency by its address in
    // `addresses`.
    std::expected<std::vector<std::uint8_t>, chain::ExecuteError> publishConnectorDefinition(
        PublicationFixture & fixture,
        const Connector & connector,
        const pt::DependencyAddresses & addresses)
    {
        const auto definition = encodeConnectorDefinition(connector, addresses);
        if(!definition) return std::unexpected(chain::ExecuteError{});
        const pt::Publication publication{.kind = pt::EntityKind::CONNECTOR, .name = connector.name(),
            .content_hash = chain::keccakString(connector.name())};
        return fixture.callRegistry(fixture.author,
            pt::encodePublishConnectorCall(publication, definition->bytes, definition->dependency_names));
    }
}

// Connectors nest at most 256 levels: each clone records its depth, a 257th level is refused, and
// the deepest connector is still generated and named, since the runner walks it iteratively.
TEST_F(UnitTest, PT_Connector_NestsAtMost256Levels)
{
    PublicationFixture fixture("max_depth");
    std::string previous;
    chain::Address previous_address{};
    const auto level = [&](const std::string & name)
    {
        Connector connector;
        connector.set_name(name);
        pt::DependencyAddresses addresses;
        auto * dimension = connector.add_dimensions();
        if(!previous.empty())
        {
            dimension->set_composite(previous);
            addresses.emplace(pt::DependencyKey{pt::EntityKind::CONNECTOR, previous}, previous_address);
        }
        return publishConnectorDefinition(fixture, connector, addresses);
    };
    for(unsigned depth = 0; depth <= pt::MAX_CONNECTOR_DEPTH; ++depth)
    {
        const std::string name = std::format("Level{}", depth);
        const auto published = level(name);
        ASSERT_TRUE(published) << name;
        const auto address = chain::readAddressWord(*published);
        ASSERT_TRUE(address) << name;
        const auto code = runAwaitable(fixture.io_context, fixture.evm_instance->getCode(*address));
        ASSERT_GT(code.size(), pt::CLONE_PREFIX + pt::CLONE_HEADER);
        // The depth byte ends the args header.
        EXPECT_EQ(static_cast<unsigned>(code[pt::CLONE_PREFIX + pt::CLONE_HEADER - 1]), depth) << name;
        previous = name;
        previous_address = *address;
    }
    const auto too_deep = level("LevelTooDeep");
    ASSERT_TRUE(reverted(too_deep));
    EXPECT_EQ(revertSelector(too_deep), chain::constructSelector("ConnectorTooDeep()"));

    // generateParticles also checks that gen, scalarPaths and genWithPaths agree.
    const auto particles = generateParticles(fixture.io_context, *fixture.evm_instance, fixture.author,
        fixture.evm_instance->getRunnerAddress(), fixture.evm_instance->getRegistryAddress(), previous, 2);
    ASSERT_TRUE(particles) << particles.error();
    ASSERT_EQ(particles->size(), 1u);
    std::string expected_path;
    for(unsigned depth = pt::MAX_CONNECTOR_DEPTH + 1; depth-- > 0;) expected_path += std::format("/Level{}:0", depth);
    EXPECT_EQ(particles->front().path(), expected_path);
    EXPECT_EQ(particles->front().data_size(), 2);
}

// A binding places its connector below the bound slot, so a walk can go deeper than the connector
// graph: binding a composite's only slot to that same composite doubles the walk's depth per level.
// Four levels need 31 frames, past the runner's initial 16.
TEST_F(UnitTest, PT_Runner_WalksBindingsDeeperThanTheConnectorGraph)
{
    PublicationFixture fixture("binding_depth");
    Connector base;
    base.set_name("Doubling0");
    base.add_dimensions();
    const auto published_base = publishConnectorDefinition(fixture, base, {});
    ASSERT_TRUE(published_base);
    std::string previous = base.name();
    auto previous_address = chain::readAddressWord(*published_base);
    ASSERT_TRUE(previous_address);
    for(int doubling = 1; doubling <= 4; ++doubling)
    {
        Connector connector;
        connector.set_name(std::format("Doubling{}", doubling));
        auto * dimension = connector.add_dimensions();
        dimension->set_composite(previous);
        (*dimension->mutable_bindings())["0"] = previous;
        const auto published = publishConnectorDefinition(fixture, connector,
            {{pt::DependencyKey{pt::EntityKind::CONNECTOR, previous}, *previous_address}});
        ASSERT_TRUE(published) << connector.name();
        previous = connector.name();
        previous_address = chain::readAddressWord(*published);
        ASSERT_TRUE(previous_address);
    }

    const auto particles = generateParticles(fixture.io_context, *fixture.evm_instance, fixture.author,
        fixture.evm_instance->getRunnerAddress(), fixture.evm_instance->getRegistryAddress(), previous, 3);
    ASSERT_TRUE(particles) << particles.error();
    ASSERT_EQ(particles->size(), 1u);
    const std::string & path = particles->front().path();
    EXPECT_EQ(std::ranges::count(path, '/'), 31) << path;
    EXPECT_TRUE(path.starts_with("/Doubling4:0/Doubling3:0/Doubling2:0/Doubling1:0/Doubling0:0/Doubling0:0/")) << path;
    EXPECT_EQ(particles->front().data_size(), 3);
}

// A transformation that evaluates a whole range must return one value per step: the runner
// refuses any other count instead of reading past the values returned. Particle indexes stay in
// the uint32 range: a root starting too close to its end is refused with a typed error.
TEST_F(UnitTest, PT_Runner_RefusesOutputsOfTheWrongLengthAndIndexesPastUint32)
{
    PublicationFixture fixture("runner_output_length");
    const auto compiled = runAwaitable(fixture.io_context, fixture.evm_instance->compileSource(
        "ShortTx.sol",
        "//SPDX-License-Identifier: MIT\n"
        "pragma solidity ^0.8.0;\n"
        "import \"transformation/TransformationBase.sol\";\n"
        "contract ShortTx is TransformationBase{\n"
        "constructor(bytes32 contentHash_) TransformationBase(contentHash_){}\n"
        + pt::entityIdentityFunction(pt::EntityKind::TRANSFORMATION, "ShortTx") +
        "function getArgsCount() public pure override returns (uint32){return 0;}\n"
        "function _runImpl(uint32 x, uint32[] memory) internal pure override returns (uint32){ return x + 1; }\n"
        "function runAt(uint32, uint32, uint32[] calldata, uint32[] calldata) external pure override returns (uint32[] memory)"
        "{ return new uint32[](1); }\n"
        "}",
        "ShortTx",
        fixture.storage_path / "build"));
    ASSERT_TRUE(compiled) << compiled.error().message;
    const pt::Publication short_tx{.kind = pt::EntityKind::TRANSFORMATION, .name = "ShortTx",
        .content_hash = chain::keccakString("ShortTx")};
    auto creation_code = compiled->creation_code;
    creation_code.insert(creation_code.end(), short_tx.content_hash.bytes, short_tx.content_hash.bytes + 32);
    const auto published_tx = fixture.callRegistry(fixture.author, pt::encodePublishCall(creation_code, short_tx));
    ASSERT_TRUE(published_tx);
    const auto short_address = chain::readAddressWord(*published_tx);
    ASSERT_TRUE(short_address);

    ASSERT_TRUE(fixture.publishTransformation("PlainTx", fixture.author));
    const auto plain_address = resolveLocal(fixture, pt::EntityKind::TRANSFORMATION, "PlainTx");
    ASSERT_TRUE(plain_address);

    const auto connector = [&](const std::string & name, const std::string & transformation, const chain::Address & address)
    {
        Connector definition;
        definition.set_name(name);
        definition.add_dimensions()->add_transformations()->set_name(transformation);
        return publishConnectorDefinition(fixture, definition,
            {{pt::DependencyKey{pt::EntityKind::TRANSFORMATION, transformation}, address}});
    };
    ASSERT_TRUE(connector("ShortConnector", "ShortTx", *short_address));
    ASSERT_TRUE(connector("PlainConnector", "PlainTx", *plain_address));

    const auto generate = [&](const std::string & name, const std::uint32_t count,
                              const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> & dynamic_ri)
    {
        return runAwaitable(fixture.io_context, fixture.evm_instance->execute(fixture.author,
            fixture.evm_instance->getRunnerAddress(),
            runnerGenCall(fixture.evm_instance->getRegistryAddress(), name, count, dynamic_ri), evm::DEFAULT_GAS_LIMIT, 0));
    };

    const auto mismatch = generate("ShortConnector", 2, {});
    ASSERT_TRUE(reverted(mismatch));
    EXPECT_EQ(revertSelector(mismatch), chain::constructSelector("TransformationOutputMismatch()"));
    EXPECT_TRUE(generate("PlainConnector", 2, {}));

    constexpr std::uint32_t LAST_INDEX = std::numeric_limits<std::uint32_t>::max();
    const auto past_end = generate("PlainConnector", 2, {{0, LAST_INDEX, 0}});
    ASSERT_TRUE(reverted(past_end));
    EXPECT_EQ(revertSelector(past_end), chain::constructSelector("ParticleIndexOutOfRange()"));
}
