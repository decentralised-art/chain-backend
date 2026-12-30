#include "unit-tests.hpp"
#include "runner_calls.hpp"
#include "storage_admission.hpp"

#include <array>
#include <chrono>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <future>
#include <mutex>
#include <ranges>

#ifndef DECENTRALISED_ART_TEST_BINARY_DIR
    #error "DECENTRALISED_ART_TEST_BINARY_DIR is not defined"
#endif

#ifndef DECENTRALISED_ART_TEST_SOLC_PATH
    #error "DECENTRALISED_ART_TEST_SOLC_PATH is not defined"
#endif

#ifndef DECENTRALISED_ART_TEST_PT_PATH
    #error "DECENTRALISED_ART_TEST_PT_PATH is not defined"
#endif

using namespace dcn;
using namespace dcn::tests;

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

    std::filesystem::path buildPath()
    {
        return std::filesystem::path(DECENTRALISED_ART_TEST_BINARY_DIR);
    }

    std::filesystem::path solcPath()
    {
        return std::filesystem::path(DECENTRALISED_ART_TEST_SOLC_PATH);
    }

    std::filesystem::path ptPath()
    {
        return std::filesystem::path(DECENTRALISED_ART_TEST_PT_PATH);
    }

    chain::Address makeAddressFromSuffix(const char* suffix)
    {
        chain::Address address{};
        const std::size_t suffix_len = std::strlen(suffix);
        if(suffix_len <= 20)
        {
            std::memcpy(address.bytes + (20 - suffix_len), suffix, suffix_len);
        }
        return address;
    }

    bool isZeroAddress(const chain::Address & address)
    {
        return std::ranges::all_of(address.bytes, [](std::uint8_t b) { return b == 0; });
    }

    std::filesystem::path makeDeployStoragePath()
    {
        return buildPath() / "tests" / "pt_deploy_storage" /
            std::format("{}_{}", currentTestName(), std::chrono::steady_clock::now().time_since_epoch().count());
    }

    bool prepareDeployStorageDirectories(const std::filesystem::path & storage_path)
    {
        std::error_code ec;
        std::filesystem::remove_all(storage_path, ec);
        if(ec)
        {
            spdlog::error("Failed to cleanup deployment storage '{}': {}", storage_path.string(), ec.message());
            return false;
        }

        static const std::array<std::filesystem::path, 3> build_dirs{
            std::filesystem::path("connectors") / "build",
            std::filesystem::path("transformations") / "build",
            std::filesystem::path("conditions") / "build",
        };

        for(const auto & build_dir : build_dirs)
        {
            ec.clear();
            std::filesystem::create_directories(storage_path / build_dir, ec);
            if(ec)
            {
                spdlog::error("Failed to create storage directory '{}': {}", (storage_path / build_dir).string(), ec.message());
                return false;
            }
        }

        return true;
    }

    // Published entities carry no author of their own: the registry is the authority,
    // so authorship is read back through getEntityAuthor(kind, name).
    std::expected<chain::Address, std::string> fetchEntityAuthor(
        asio::io_context & io_context,
        evm::EVM & evm_instance,
        const pt::EntityKind kind,
        const std::string & name)
    {
        std::vector<std::uint8_t> call = chain::constructSelector("authorOf(uint8,string)");
        const std::vector<pt::abi::Component> args{
            pt::abi::uintComponent(static_cast<std::uint64_t>(kind)),
            pt::abi::stringComponent(name)};
        const std::vector<std::uint8_t> body = pt::abi::encodeTuple(args);
        call.insert(call.end(), body.begin(), body.end());

        const auto author_result = runAwaitable(io_context, evm_instance.execute(
            evm_instance.getRegistryAddress(),
            evm_instance.getRegistryAddress(),
            std::move(call),
            evm::DEFAULT_GAS_LIMIT,
            0));
        if(!author_result)
        {
            return std::unexpected(std::format("getEntityAuthor failed: {}", author_result.error().kind));
        }

        const auto author_address_res = chain::readAddressWord(author_result.value());
        if(!author_address_res)
        {
            return std::unexpected("readAddressWord failed for author result");
        }

        return author_address_res.value();
    }

    struct PTDeployEntitiesSnapshot
    {
        bool success = false;
        std::string error_message;

        chain::Address author{};

        chain::Address transformation_address{};
        chain::Address condition_address{};
        chain::Address connector_address{};

        chain::Address transformation_author{};
        chain::Address condition_author{};
        chain::Address connector_author{};

        events::DecodedEvent transformation_event{}, condition_event{}, connector_event{};
        TransformationRecord transformation_record;
        ConditionRecord condition_record;
        ConnectorRecord connector_record;
    };

    PTDeployEntitiesSnapshot deployEntities()
    {
        PTDeployEntitiesSnapshot snapshot;

        const auto solc_path = solcPath();
        const auto pt_path = ptPath();
        if(!std::filesystem::exists(solc_path))
        {
            snapshot.error_message = std::format("Missing Solidity compiler at '{}'", solc_path.string());
            return snapshot;
        }

        if(!std::filesystem::exists(pt_path / "contracts"))
        {
            snapshot.error_message = std::format("Missing PT contracts directory at '{}'", (pt_path / "contracts").string());
            return snapshot;
        }

        const auto storage_path = makeDeployStoragePath();
        if(!prepareDeployStorageDirectories(storage_path))
        {
            snapshot.error_message = std::format("Failed to prepare deploy storage at '{}'", storage_path.string());
            return snapshot;
        }

        try
        {
            asio::io_context io_context;
            evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solc_path, pt_path);
            io_context.run();

            registry::Registry registry(io_context);

            snapshot.author = makeAddressFromSuffix("pt_deploy_author");
            runAwaitable(io_context, evm_instance.addAccount(snapshot.author, evm::DEFAULT_GAS_LIMIT));
            runAwaitable(io_context, evm_instance.setGas(snapshot.author, evm::DEFAULT_GAS_LIMIT));

            const std::string author_hex = evmc::hex(snapshot.author);

            TransformationRecord transformation_record;
            transformation_record.mutable_transformation()->set_name("DeployTransformation");
            transformation_record.mutable_transformation()->set_sol_src("return x + uint32(args[0]);");
            transformation_record.mutable_transformation()->set_args_count(1);
            transformation_record.set_author(author_hex);

            ConditionRecord condition_record;
            condition_record.mutable_condition()->set_name("DeployCondition");
            condition_record.mutable_condition()->set_sol_src("return true;");
            condition_record.set_author(author_hex);

            ConnectorRecord connector_record;
            connector_record.mutable_connector()->set_name("DeployConnector");
            auto * connector_dimension = connector_record.mutable_connector()->add_dimensions();
            auto * connector_transformation = connector_dimension->add_transformations();
            connector_transformation->set_name("DeployTransformation");
            connector_transformation->add_args(7);
            connector_record.mutable_connector()->set_condition_name("DeployCondition");
            connector_record.set_author(author_hex);

            const auto transformation_deploy_result = runAwaitable(
                io_context,
                loader::deployTransformation(evm_instance, registry, transformation_record, storage_path));
            if(!transformation_deploy_result)
            {
                snapshot.error_message = std::format("deployTransformation failed: {}", transformation_deploy_result.error().kind);
                return snapshot;
            }
            snapshot.transformation_address = transformation_deploy_result.value();

            const auto condition_deploy_result = runAwaitable(
                io_context,
                loader::deployCondition(evm_instance, registry, condition_record, storage_path));
            if(!condition_deploy_result)
            {
                snapshot.error_message = std::format("deployCondition failed: {}", condition_deploy_result.error().kind);
                return snapshot;
            }
            snapshot.condition_address = condition_deploy_result.value();

            const auto connector_deploy_result = runAwaitable(
                io_context,
                loader::deployConnector(evm_instance, registry, connector_record, storage_path));
            if(!connector_deploy_result)
            {
                snapshot.error_message = std::format("deployConnector failed: {}", connector_deploy_result.error().kind);
                return snapshot;
            }
            snapshot.connector_address = connector_deploy_result.value();

            const auto logs = runAwaitable(io_context, evm_instance.getLogsSince(0, 1024));
            events::PTEventDecoder decoder;
            for(const auto & log : logs)
            {
                events::RawChainLog raw;
                raw.data_hex=log.data_hex;
                raw.address=log.address;
                for(std::size_t i=0;i<log.topics.size() && i<raw.topics.size();++i) raw.topics[i]=log.topics[i];
                const auto decoded=decoder.decode(raw);
                if(!decoded || !decoded->content_hash) continue;
                const auto bytes=runAwaitable(io_context,registry.getArtifact(*decoded->content_hash));
                if(!bytes) continue;
                const auto bundle=pt::decodeArtifactBundle(*bytes);
                if(!bundle) continue;
                if(decoded->name == "DeployTransformation")
                {
                    const auto record=parse::parseFromJson<TransformationRecord>(bundle->definition.dump(),parse::use_protobuf);
                    if(record) { snapshot.transformation_event=*decoded; snapshot.transformation_record=*record; }
                }
                if(decoded->name == "DeployCondition")
                {
                    const auto record=parse::parseFromJson<ConditionRecord>(bundle->definition.dump(),parse::use_protobuf);
                    if(record) { snapshot.condition_event=*decoded; snapshot.condition_record=*record; }
                }
                if(decoded->name == "DeployConnector")
                {
                    const auto record=parse::parseFromJson<ConnectorRecord>(bundle->definition.dump(),parse::use_protobuf);
                    if(record) { snapshot.connector_event=*decoded; snapshot.connector_record=*record; }
                }
            }

            if(snapshot.transformation_event.name.empty())
            {
                snapshot.error_message = "TransformationAdded event for 'DeployTransformation' not found in EVM logs";
                return snapshot;
            }
            if(snapshot.condition_event.name.empty())
            {
                snapshot.error_message = "ConditionAdded event for 'DeployCondition' not found in EVM logs";
                return snapshot;
            }
            if(snapshot.connector_event.name.empty())
            {
                snapshot.error_message = "ConnectorAdded event for 'DeployConnector' not found in EVM logs";
                return snapshot;
            }

            const auto transformation_author_res = fetchEntityAuthor(io_context, evm_instance, pt::EntityKind::TRANSFORMATION, "DeployTransformation");
            if(!transformation_author_res)
            {
                snapshot.error_message = std::format("Transformation author lookup failed: {}", transformation_author_res.error());
                return snapshot;
            }
            snapshot.transformation_author = transformation_author_res.value();

            const auto condition_author_res = fetchEntityAuthor(io_context, evm_instance, pt::EntityKind::CONDITION, "DeployCondition");
            if(!condition_author_res)
            {
                snapshot.error_message = std::format("Condition author lookup failed: {}", condition_author_res.error());
                return snapshot;
            }
            snapshot.condition_author = condition_author_res.value();

            const auto connector_author_res = fetchEntityAuthor(io_context, evm_instance, pt::EntityKind::CONNECTOR, "DeployConnector");
            if(!connector_author_res)
            {
                snapshot.error_message = std::format("Connector author lookup failed: {}", connector_author_res.error());
                return snapshot;
            }
            snapshot.connector_author = connector_author_res.value();

            snapshot.success = true;
        }
        catch(const std::exception & e)
        {
            snapshot.error_message = std::format("Deploy entities flow failed: {}", e.what());
        }
        catch(...)
        {
            snapshot.error_message = "Deploy entities flow failed with unknown exception";
        }

        return snapshot;
    }

    const PTDeployEntitiesSnapshot & getPTDeployEntitiesSnapshot()
    {
        static PTDeployEntitiesSnapshot snapshot;
        static std::once_flag once_flag;
        std::call_once(once_flag, []() { snapshot = deployEntities(); });
        return snapshot;
    }
}

TEST_F(UnitTest, PT_Deploy_Transformation_DeploysAndRegisters)
{
    const auto & snapshot = getPTDeployEntitiesSnapshot();
    ASSERT_TRUE(snapshot.success) << snapshot.error_message;

    EXPECT_FALSE(isZeroAddress(snapshot.transformation_address));
    EXPECT_EQ(snapshot.transformation_author, snapshot.author);

    // EVM-presence check: verify the TransformationAdded event was emitted on chain
    EXPECT_EQ(snapshot.transformation_event.name, "DeployTransformation");
    EXPECT_EQ(snapshot.transformation_record.transformation().args_count(), 1u);
}

TEST_F(UnitTest, PT_Deploy_Condition_DeploysAndRegisters)
{
    const auto & snapshot = getPTDeployEntitiesSnapshot();
    ASSERT_TRUE(snapshot.success) << snapshot.error_message;

    EXPECT_FALSE(isZeroAddress(snapshot.condition_address));
    EXPECT_EQ(snapshot.condition_author, snapshot.author);

    // EVM-presence check: verify the ConditionAdded event was emitted on chain
    EXPECT_EQ(snapshot.condition_event.name, "DeployCondition");
    EXPECT_EQ(snapshot.condition_record.condition().args_count(), 0u);
}

TEST_F(UnitTest, PT_Deploy_Connector_DeploysAndRegisters)
{
    const auto & snapshot = getPTDeployEntitiesSnapshot();
    ASSERT_TRUE(snapshot.success) << snapshot.error_message;

    EXPECT_FALSE(isZeroAddress(snapshot.connector_address));
    EXPECT_EQ(snapshot.connector_author, snapshot.author);

    // EVM-presence check: verify the ConnectorAdded event was emitted on chain
    EXPECT_EQ(snapshot.connector_event.name, "DeployConnector");
    const auto & connector=snapshot.connector_record.connector();
    ASSERT_EQ(connector.dimensions_size(),1);
    ASSERT_EQ(connector.dimensions(0).transformations_size(),1);
    EXPECT_EQ(connector.dimensions(0).transformations(0).name(),"DeployTransformation");
    ASSERT_EQ(connector.dimensions(0).transformations(0).args_size(),1);
    EXPECT_EQ(connector.dimensions(0).transformations(0).args(0),7);
    EXPECT_TRUE(connector.dimensions(0).composite().empty());
    EXPECT_EQ(connector.condition_name(),"DeployCondition");
    EXPECT_EQ(connector.condition_args_size(),0);
}

TEST_F(UnitTest, PT_Deploy_Connector_DuplicateName_ReturnsConnectorAlreadyRegistered)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts directory at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    registry::Registry registry(io_context);
    const chain::Address author = makeAddressFromSuffix("pt_dup_author");
    runAwaitable(io_context, evm_instance.addAccount(author, evm::DEFAULT_GAS_LIMIT));
    runAwaitable(io_context, evm_instance.setGas(author, evm::DEFAULT_GAS_LIMIT));
    const std::string author_hex = evmc::hex(author);

    TransformationRecord transformation_record;
    transformation_record.mutable_transformation()->set_name("DupDeployTransformation");
    transformation_record.mutable_transformation()->set_sol_src("return x;");
    transformation_record.set_author(author_hex);

    ConditionRecord condition_record;
    condition_record.mutable_condition()->set_name("DupDeployCondition");
    condition_record.mutable_condition()->set_sol_src("return true;");
    condition_record.set_author(author_hex);

    ConnectorRecord connector_record;
    connector_record.mutable_connector()->set_name("DupDeployConnector");
    auto * connector_dimension = connector_record.mutable_connector()->add_dimensions();
    auto * connector_transformation = connector_dimension->add_transformations();
    connector_transformation->set_name("DupDeployTransformation");
    connector_record.mutable_connector()->set_condition_name("DupDeployCondition");
    connector_record.set_author(author_hex);

    const auto transformation_deploy_result = runAwaitable(
        io_context,
        loader::deployTransformation(evm_instance, registry, transformation_record, storage_path));
    ASSERT_TRUE(transformation_deploy_result) << std::format("deployTransformation failed: {}", transformation_deploy_result.error().kind);

    const auto condition_deploy_result = runAwaitable(
        io_context,
        loader::deployCondition(evm_instance, registry, condition_record, storage_path));
    ASSERT_TRUE(condition_deploy_result) << std::format("deployCondition failed: {}", condition_deploy_result.error().kind);

    const auto first_connector_deploy_result = runAwaitable(
        io_context,
        loader::deployConnector(evm_instance, registry, connector_record, storage_path));
    ASSERT_TRUE(first_connector_deploy_result) << std::format("first deployConnector failed: {}", first_connector_deploy_result.error().kind);

    const auto second_connector_deploy_result = runAwaitable(
        io_context,
        loader::deployConnector(evm_instance, registry, connector_record, storage_path));
    ASSERT_FALSE(second_connector_deploy_result);
    EXPECT_EQ(second_connector_deploy_result.error().kind, pt::PTDeployError::Kind::CONNECTOR_ALREADY_REGISTERED);
}

// The definition is staged before publication: a refused publication leaves no file of
// its own and never replaces the definition of an entity that already has the name.
TEST_F(UnitTest, PT_Deploy_Transformation_RefusedPublicationKeepsDefinitionsConsistent)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts directory at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    registry::Registry registry(io_context);
    const chain::Address author = makeAddressFromSuffix("pt_save_order_author");
    runAwaitable(io_context, evm_instance.addAccount(author, evm::DEFAULT_GAS_LIMIT));
    runAwaitable(io_context, evm_instance.setGas(author, evm::DEFAULT_GAS_LIMIT));

    TransformationRecord unsaved;
    unsaved.mutable_transformation()->set_name("UnsavedTransformation");
    unsaved.mutable_transformation()->set_sol_src("return x;");
    unsaved.set_author(evmc::hex(author));
    ASSERT_TRUE(runAwaitable(io_context, loader::deployTransformation(evm_instance, registry, unsaved, storage_path, std::nullopt)));

    const auto unsaved_path = storage_path / "transformations" / "UnsavedTransformation.json";
    const auto refused = runAwaitable(io_context, loader::deployTransformation(evm_instance, registry, unsaved, storage_path));
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().kind, pt::PTDeployError::Kind::TRANSFORMATION_ALREADY_REGISTERED);
    EXPECT_FALSE(std::filesystem::exists(unsaved_path));

    TransformationRecord saved = unsaved;
    saved.mutable_transformation()->set_name("SavedTransformation");
    ASSERT_TRUE(runAwaitable(io_context, loader::deployTransformation(evm_instance, registry, saved, storage_path)));
    const auto saved_path = storage_path / "transformations" / "SavedTransformation.json";
    const auto original = file::loadTextFile(saved_path);
    ASSERT_TRUE(original);

    saved.mutable_transformation()->set_sol_src("return x + 1;");
    const auto duplicate = runAwaitable(io_context, loader::deployTransformation(evm_instance, registry, saved, storage_path));
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().kind, pt::PTDeployError::Kind::TRANSFORMATION_ALREADY_REGISTERED);
    EXPECT_EQ(file::loadTextFile(saved_path), original);
    for(const auto & entry : std::filesystem::directory_iterator(storage_path / "transformations"))
    {
        EXPECT_NE(entry.path().extension(), ".tmp") << entry.path().string();
    }
}

// Admission runs before anything is compiled or staged. A saved definition counts toward
// its author at once, without waiting for the storage root to be walked again.
TEST_F(UnitTest, PT_Deploy_Transformation_StorageAdmissionGatesPersistedCreation)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts directory at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    auto & limits = loader::localStorageAdmission().limits;
    struct RestoreLimits
    {
        loader::StorageLimits & limits;
        loader::StorageLimits saved;
        ~RestoreLimits() { limits = saved; }
    } restore{limits, limits};

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    registry::Registry registry(io_context);
    const chain::Address author = makeAddressFromSuffix("pt_quota_author");
    runAwaitable(io_context, evm_instance.addAccount(author, evm::DEFAULT_GAS_LIMIT));
    runAwaitable(io_context, evm_instance.setGas(author, evm::DEFAULT_GAS_LIMIT));

    const auto record = [&](const std::string & name)
    {
        TransformationRecord transformation;
        transformation.mutable_transformation()->set_name(name);
        transformation.mutable_transformation()->set_sol_src("return x;");
        transformation.set_author(evmc::hex(author));
        return transformation;
    };
    const auto deploy = [&](const std::string & name)
    {
        return runAwaitable(io_context, loader::deployTransformation(evm_instance, registry, record(name), storage_path));
    };

    limits.author_entities = 1;
    ASSERT_TRUE(deploy("QuotaFirst"));

    const auto over_quota = deploy("QuotaSecond");
    ASSERT_FALSE(over_quota);
    EXPECT_EQ(over_quota.error().kind, pt::PTDeployError::Kind::STORAGE_AUTHOR_QUOTA);

    limits.author_entities = 2;
    limits.interval = std::chrono::hours(1);
    const auto too_soon = deploy("QuotaSecond");
    ASSERT_FALSE(too_soon);
    EXPECT_EQ(too_soon.error().kind, pt::PTDeployError::Kind::STORAGE_RATE_LIMITED);

    // Runtime replays are not creations and are never gated.
    ASSERT_TRUE(runAwaitable(io_context,
        loader::deployTransformation(evm_instance, registry, record("QuotaReplay"), storage_path, std::nullopt)));

    limits.interval = {};
    ASSERT_TRUE(deploy("QuotaSecond"));
    EXPECT_TRUE(std::filesystem::exists(storage_path / "transformations" / "QuotaSecond.json"));
    EXPECT_FALSE(std::filesystem::exists(storage_path / "transformations" / "QuotaReplay.json"));
}

// A static running instance at the root sets where generation starts, and the connector's
// artifact keeps it.
TEST_F(UnitTest, PT_Connector_StaticRunningInstances_SetWhereGenerationStarts)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts directory at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    registry::Registry registry(io_context);
    const chain::Address author = makeAddressFromSuffix("static_ri_author");
    runAwaitable(io_context, evm_instance.addAccount(author, evm::DEFAULT_GAS_LIMIT));
    runAwaitable(io_context, evm_instance.setGas(author, evm::DEFAULT_GAS_LIMIT));
    const std::string author_hex = evmc::hex(author);

    TransformationRecord transformation_record;
    transformation_record.mutable_transformation()->set_name("StaticRiTransform");
    transformation_record.mutable_transformation()->set_sol_src("return x + 1;");
    transformation_record.set_author(author_hex);

    ConnectorRecord connector_record;
    auto * connector = connector_record.mutable_connector();
    connector->set_name("StaticRiConnector");
    connector->add_dimensions()->add_transformations()->set_name("StaticRiTransform");
    (*connector->mutable_static_ri())[0].set_start_point(11);
    (*connector->mutable_static_ri())[0].set_transformation_shift(22);
    connector_record.set_author(author_hex);

    const auto transformation_deploy_result = runAwaitable(
        io_context,
        loader::deployTransformation(evm_instance, registry, transformation_record, storage_path));
    ASSERT_TRUE(transformation_deploy_result) << std::format("deployTransformation failed: {}", transformation_deploy_result.error().kind);

    const auto connector_deploy_result = runAwaitable(
        io_context,
        loader::deployConnector(evm_instance, registry, connector_record, storage_path));
    ASSERT_TRUE(connector_deploy_result) << std::format("deployConnector failed: {}", connector_deploy_result.error().kind);

    // The root's instance starts its particles at index 11: the dimension, which adds one per
    // step from 0, is read at steps 11 and 12.
    const auto particles = generateParticles(io_context, evm_instance, author, evm_instance.getRunnerAddress(),
        evm_instance.getRegistryAddress(), "StaticRiConnector", 2);
    ASSERT_TRUE(particles) << particles.error();
    ASSERT_EQ(particles->size(), 1u);
    EXPECT_EQ(std::vector<std::uint32_t>(particles->front().data().begin(), particles->front().data().end()),
        (std::vector<std::uint32_t>{11, 12}));

    const auto prepared = runAwaitable(io_context,loader::prepareConnectorPublication(
        evm_instance,connector_record,storage_path));
    ASSERT_TRUE(prepared);
    const auto retained = runAwaitable(io_context,registry.getArtifact(prepared->content_hash));
    ASSERT_TRUE(retained);
    EXPECT_EQ(*retained,prepared->artifact_bytes);
    const auto bundle = pt::decodeArtifactBundle(*retained);
    ASSERT_TRUE(bundle);
    const auto restored = parse::parseFromJson<ConnectorRecord>(bundle->definition.dump(),parse::use_protobuf);
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->connector().static_ri_size(),1);
    EXPECT_EQ(restored->connector().static_ri().at(0).start_point(),11u);
    EXPECT_EQ(restored->connector().static_ri().at(0).transformation_shift(),22u);

}

TEST_F(UnitTest, PT_Deploy_Connector_InvalidInput_CleansTemporarySoliditySourceFile)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts directory at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    registry::Registry registry(io_context);

    ConnectorRecord connector_record;
    connector_record.mutable_connector()->set_name("CleanupInvalidConnector");
    connector_record.set_author(evmc::hex(makeAddressFromSuffix("pt_cleanup_author")));

    const auto deploy_result = runAwaitable(
        io_context,
        loader::deployConnector(evm_instance, registry, connector_record, storage_path));
    ASSERT_FALSE(deploy_result);
    EXPECT_EQ(deploy_result.error().kind, pt::PTDeployError::Kind::INVALID_INPUT);

    const auto source_path = storage_path / "connectors" / "build" / "CleanupInvalidConnector.sol";
    EXPECT_FALSE(std::filesystem::exists(source_path)) << std::format("Temporary Solidity source still exists: {}", source_path.string());
}

TEST_F(UnitTest, PT_Deploy_Transformation_InvalidInput_CleansTemporarySoliditySourceFile)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts directory at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    registry::Registry registry(io_context);

    TransformationRecord transformation_record;
    transformation_record.mutable_transformation()->set_name("bad-name");
    transformation_record.mutable_transformation()->set_sol_src("return x;");
    transformation_record.set_author(evmc::hex(makeAddressFromSuffix("pt_cleanup_author")));

    const auto deploy_result = runAwaitable(
        io_context,
        loader::deployTransformation(evm_instance, registry, transformation_record, storage_path));
    ASSERT_FALSE(deploy_result);
    EXPECT_EQ(deploy_result.error().kind, pt::PTDeployError::Kind::INVALID_INPUT);

    const auto source_path = storage_path / "transformations" / "build" / "bad-name.sol";
    EXPECT_FALSE(std::filesystem::exists(source_path)) << std::format("Temporary Solidity source still exists: {}", source_path.string());
}

TEST_F(UnitTest, PT_Deploy_TransformationAndCondition_StoreTheirRuntimeCodeInTheRegistry)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();
    registry::Registry registry(io_context);
    const std::string author_hex = evmc::hex(makeAddressFromSuffix("pt_code_author"));

    TransformationRecord transformation;
    transformation.mutable_transformation()->set_name("StoredCodeAdd");
    transformation.mutable_transformation()->set_sol_src("return x + args[0];");
    transformation.mutable_transformation()->set_args_count(1);
    transformation.set_author(author_hex);

    ConditionRecord condition;
    condition.mutable_condition()->set_name("StoredCodeCheck");
    condition.mutable_condition()->set_sol_src("return args[0] > 0;");
    condition.mutable_condition()->set_args_count(1);
    condition.set_author(author_hex);

    const auto transformation_address = runAwaitable(
        io_context, loader::deployTransformation(evm_instance, registry, transformation, storage_path));
    const auto condition_address = runAwaitable(
        io_context, loader::deployCondition(evm_instance, registry, condition, storage_path));
    ASSERT_TRUE(transformation_address);
    ASSERT_TRUE(condition_address);

    // The registry keeps the runtime each entity was deployed with, by its content hash.
    const std::tuple<chain::Address, pt::EntityKind, std::string> entities[] = {
        {*transformation_address, pt::EntityKind::TRANSFORMATION, "StoredCodeAdd"},
        {*condition_address, pt::EntityKind::CONDITION, "StoredCodeCheck"}};
    for(const auto & [address, kind, name] : entities)
    {
        const auto deployed = runAwaitable(io_context, evm_instance.getCode(address));
        ASSERT_FALSE(deployed.empty());
        const auto identity = runAwaitable(io_context, evm_instance.execute(
            evm_instance.getGenesisAddress(), address, chain::constructSelector("identity()"), evm::DEFAULT_GAS_LIMIT, 0));
        ASSERT_TRUE(identity);
        const auto content_hash = pt::decodeIdentityContentHash(*identity, kind, name);
        ASSERT_TRUE(content_hash);
        EXPECT_EQ(runAwaitable(io_context, registry.getRuntimeCode(chain::bytes32ToHex(*content_hash))), std::optional(deployed));
    }
}

// A transformation or condition is only the body of its view function. Each escape below
// compiles, so it is the syntax tree check that refuses it, before anything is deployed.
TEST_F(UnitTest, PT_Deploy_EntityCode_IsConfinedToTheFunctionBody)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();
    const std::string author_hex = evmc::hex(makeAddressFromSuffix("pt_body_author"));

    const auto prepare = [&](const pt::EntityKind kind, const std::string & name, const std::string & body)
    {
        if(kind == pt::EntityKind::TRANSFORMATION)
        {
            TransformationRecord record;
            record.mutable_transformation()->set_name(name);
            record.mutable_transformation()->set_sol_src(body);
            record.mutable_transformation()->set_args_count(1);
            record.set_author(author_hex);
            return runAwaitable(io_context, loader::prepareTransformationPublication(evm_instance, record, storage_path));
        }
        ConditionRecord record;
        record.mutable_condition()->set_name(name);
        record.mutable_condition()->set_sol_src(body);
        record.mutable_condition()->set_args_count(1);
        record.set_author(author_hex);
        return runAwaitable(io_context, loader::prepareConditionPublication(evm_instance, record, storage_path));
    };

    struct Case
    {
        pt::EntityKind kind;
        std::string name;
        std::string body;
    };
    const std::array<Case, 9> escapes{{
        // A state variable whose initializer runs in the constructor.
        {pt::EntityKind::TRANSFORMATION, "EscapeInitializer",
            "return x; } uint256 private _a = _f(); function _f() internal pure returns (uint256) { return 1;"},
        {pt::EntityKind::TRANSFORMATION, "EscapeReceive",
            "return x; } receive() external payable {} function _g() internal pure returns (uint32) { return 0;"},
        {pt::EntityKind::TRANSFORMATION, "EscapeFallback",
            "return x; } fallback() external {} function _g() internal pure returns (uint32) { return 0;"},
        {pt::EntityKind::TRANSFORMATION, "EscapeMutator",
            "return x; } uint256 private _s; function poke() external { _s = 1; } function _g() internal pure returns (uint32) { return 0;"},
        {pt::EntityKind::TRANSFORMATION, "EscapeOverride",
            "return x; } function runAt(uint32, uint32, uint32[] calldata, uint32[] calldata) external pure override "
            "returns (uint32[] memory out) { out = new uint32[](0);"},
        // An overload of a generated constant sits next to it, as one more member.
        {pt::EntityKind::TRANSFORMATION, "EscapeArgsCountOverload",
            "return x; } function getArgsCount(uint256) public pure returns (uint32) { return 0;"},
        {pt::EntityKind::TRANSFORMATION, "EscapeContract",
            "return x; } } contract Extra { function f() external {} } contract Extra2 { function g() internal pure returns (uint32) { return 0;"},
        {pt::EntityKind::TRANSFORMATION, "EscapeFreeFunction",
            "return x; } } function freeF() pure returns (uint32) { return 0; } contract Extra3 { function g() internal pure returns (uint32) { return 0;"},
        {pt::EntityKind::CONDITION, "EscapeCondition",
            "return true; } function poke() external {} function _h() internal pure returns (bool) { return true;"},
    }};
    for(const auto & [kind, name, body] : escapes)
    {
        const auto prepared = prepare(kind, name, body);
        ASSERT_FALSE(prepared) << name;
        EXPECT_EQ(prepared.error().kind, pt::PTDeployError::Kind::CODE_OUTSIDE_BODY) << name;
        EXPECT_NE(prepared.error().message.find("at line 1, column "), std::string::npos) << name << ": " << prepared.error().message;
    }

    // Anything a view function allows stays permitted: loops, oracle reads through staticcall,
    // block values, assembly that ends the call, braces inside strings and comments.
    EXPECT_TRUE(prepare(pt::EntityKind::TRANSFORMATION, "AcceptedBody",
        "uint32 y = x;\n"
        "for (uint32 i = 0; i < 3; i++) { y += 1; }\n"
        "string memory braces = \"}}{\"; /* } */\n"
        "(bool ok, bytes memory data) = address(0x1234).staticcall(abi.encodeWithSignature(\"value()\"));\n"
        "if (ok && data.length == 32) { y += uint32(abi.decode(data, (uint256))); }\n"
        "if (block.timestamp == 0) { assembly { mstore(0, 7) return(0, 32) } }\n"
        "return y + uint32(bytes(braces).length) - 6 + args[0] - args[0];\n"
        "// } trailing comment"));
    EXPECT_TRUE(prepare(pt::EntityKind::CONDITION, "AcceptedCondition", "return args[0] > 0 && block.number > 0;"));
    // An index the compiler cannot know stays the body's own concern.
    EXPECT_TRUE(prepare(pt::EntityKind::TRANSFORMATION, "AcceptedDynamicIndex", "uint32 i = x; return args[i];"));
    // The file name of an imported PT source unit: its own syntax tree is still the one checked.
    EXPECT_TRUE(prepare(pt::EntityKind::TRANSFORMATION, "PTEntity", "return x;"));

    // The base contract takes exactly args_count arguments, so a literal index at or past it
    // always reverts: refused, with where it is read.
    for(const auto & [kind, name, body] : std::array<Case, 3>{{
        {pt::EntityKind::TRANSFORMATION, "ArgsPastCount", "return x + args[1];"},
        {pt::EntityKind::TRANSFORMATION, "ArgsPastCountHex", "return x + args[0x01];"},
        {pt::EntityKind::CONDITION, "ArgsPastCountCondition", "return args[2] > 0;"}}})
    {
        const auto prepared = prepare(kind, name, body);
        ASSERT_FALSE(prepared) << name;
        EXPECT_EQ(prepared.error().kind, pt::PTDeployError::Kind::INVALID_INPUT) << name;
        EXPECT_NE(prepared.error().message.find("reads past args_count 1"), std::string::npos) << prepared.error().message;
    }
    const auto past = prepare(pt::EntityKind::TRANSFORMATION, "ArgsPastCountAt", "return x + args[1];");
    ASSERT_FALSE(past);
    EXPECT_EQ(past.error().message, "args[1] at line 1, column 12 reads past args_count 1");

    // State changes inside the body never compile: the function is view.
    for(const auto & [name, body] : std::array<std::pair<std::string, std::string>, 3>{{
        {"RejectedSstore", "assembly { sstore(0, 1) } return x;"},
        {"RejectedCall", "(bool ok, ) = address(0x1234).call(\"\"); return ok ? x : 0;"},
        {"RejectedSelfdestruct", "selfdestruct(payable(address(0))); return x;"}}})
    {
        const auto prepared = prepare(pt::EntityKind::TRANSFORMATION, name, body);
        ASSERT_FALSE(prepared) << name;
        EXPECT_EQ(prepared.error().kind, pt::PTDeployError::Kind::INVALID_INPUT) << name;
    }
}

// The check compares the whole syntax tree with the template, including where the body block
// ends, so a tree solc could produce for an escape it accepted is refused too.
TEST_F(UnitTest, PT_EntityContract_RefusesAnyTreeThatDiffersFromTheTemplate)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath()));
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts"));

    const auto storage_path = makeDeployStoragePath();
    ASSERT_TRUE(prepareDeployStorageDirectories(storage_path));

    asio::io_context io_context;
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    Transformation transformation;
    transformation.set_name("TreeProbe");
    transformation.set_sol_src("return x;");
    const auto generated = constructTransformationSolidityCode(transformation);
    ASSERT_TRUE(generated.has_value());
    const auto compiled = runAwaitable(io_context, evm_instance.compileSource(
        "TreeProbe.sol", generated->code, "TreeProbe", storage_path / "transformations" / "build", true));
    ASSERT_TRUE(compiled.has_value()) << compiled.error().message;
    ASSERT_TRUE(compiled->ast.is_object());

    const auto check = [&](const json & ast)
    {
        return pt::checkEntityContract(pt::EntityKind::TRANSFORMATION, "TreeProbe", *generated, ast);
    };
    const json & ast = compiled->ast;
    ASSERT_TRUE(check(ast).has_value());
    EXPECT_FALSE(pt::checkEntityContract(pt::EntityKind::CONDITION, "TreeProbe", *generated, compiled->ast).has_value());
    EXPECT_FALSE(pt::checkEntityContract(pt::EntityKind::TRANSFORMATION, "OtherName", *generated, compiled->ast).has_value());
    EXPECT_FALSE(pt::checkEntityContract(pt::EntityKind::TRANSFORMATION, "TreeProbe", *generated, json::parse("not json", nullptr, false)).has_value());

    // The body block ends one byte early, as at a user's closing brace.
    json early = ast;
    json & block = early["nodes"][2]["nodes"][3]["body"];
    const std::string src = block["src"].get<std::string>();
    const auto first = src.find(':');
    const auto second = src.find(':', first + 1);
    const std::size_t length = std::stoul(src.substr(first + 1, second - first - 1));
    block["src"] = src.substr(0, first + 1) + std::to_string(length - 1) + src.substr(second);
    const auto ended = check(early);
    ASSERT_FALSE(ended.has_value());
    EXPECT_EQ(ended.error().kind, pt::PTDeployError::Kind::CODE_OUTSIDE_BODY);
    EXPECT_NE(ended.error().message.find("code outside the function body"), std::string::npos);

    json extra_member = ast;
    extra_member["nodes"][2]["nodes"].push_back(extra_member["nodes"][2]["nodes"][3]);
    EXPECT_FALSE(check(extra_member).has_value());

    json missing_constant = ast;
    missing_constant["nodes"][2]["nodes"].erase(std::size_t{2});
    EXPECT_FALSE(check(missing_constant).has_value());

    json renamed_constant = ast;
    renamed_constant["nodes"][2]["nodes"][2]["name"] = "_otherCount";
    EXPECT_FALSE(check(renamed_constant).has_value());

    // Each template member keeps the state mutability the template gives it.
    json view_constant = ast;
    view_constant["nodes"][2]["nodes"][2]["stateMutability"] = "view";
    EXPECT_FALSE(check(view_constant).has_value());
    json pure_identity = ast;
    pure_identity["nodes"][2]["nodes"][1]["stateMutability"] = "pure";
    EXPECT_FALSE(check(pure_identity).has_value());

    json extra_unit = ast;
    extra_unit["nodes"].push_back(extra_unit["nodes"][2]);
    EXPECT_FALSE(check(extra_unit).has_value());

    json nonpayable = ast;
    nonpayable["nodes"][2]["nodes"][3]["stateMutability"] = "nonpayable";
    EXPECT_FALSE(check(nonpayable).has_value());

    json second_base = ast;
    second_base["nodes"][2]["baseContracts"].push_back(second_base["nodes"][2]["baseContracts"][0]);
    EXPECT_FALSE(check(second_base).has_value());
}
