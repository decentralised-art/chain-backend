#include "unit-tests.hpp"
#include "storage_admission.hpp"
#include "test_connector_helpers.hpp"
#include "events_test_harness.hpp"
#include "runner_calls.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <limits>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "entity_source.hpp"
#include "hex.hpp"
#include "sqlite_registry_store.hpp"
#include "registry_projector.hpp"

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
    using dcn::tests::helpers::makeAddressFromByte;
    using dcn::tests::helpers::runAwaitable;
    using json = nlohmann::json;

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

    std::filesystem::path makeTestPath(const std::string & test_name)
    {
        const auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        return buildPath() / "tests" / "db_first_runtime" / (test_name + "_" + suffix);
    }

    struct PathScope
    {
        explicit PathScope(std::filesystem::path path_)
            : path(std::move(path_))
        {
        }

        ~PathScope()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }

        std::filesystem::path path;
    };

    bool prepareStorageLayout(const std::filesystem::path & storage_path)
    {
        static const std::array<std::string, 3> entity_dirs{
            "connectors",
            "transformations",
            "conditions"
        };

        std::error_code ec;
        for(const auto & entity_dir : entity_dirs)
        {
            ec.clear();
            std::filesystem::create_directories(storage_path / entity_dir / "build", ec);
            if(ec)
            {
                return false;
            }
        }

        return true;
    }

    std::optional<std::string> readTextFile(const std::filesystem::path & file_path)
    {
        std::ifstream input(file_path, std::ios::in);
        if(!input.is_open())
        {
            return std::nullopt;
        }

        return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    }

    template<class RecordT>
    bool writeJsonRecord(const std::filesystem::path & file_path, const RecordT & record)
    {
        const auto json_result = parse::parseToJson(record, parse::use_protobuf);
        if(!json_result)
        {
            return false;
        }

        std::ofstream output(file_path, std::ios::out | std::ios::trunc);
        if(!output.is_open())
        {
            return false;
        }

        output << *json_result;
        return output.good();
    }

    bool executeSqlScript(const std::filesystem::path & db_path, const std::string & script)
    {
        sqlite3 * db = nullptr;
        const int open_rc = sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
        if(open_rc != SQLITE_OK)
        {
            if(db != nullptr)
            {
                sqlite3_close(db);
            }
            return false;
        }

        char * error_message = nullptr;
        const int exec_rc = sqlite3_exec(db, script.c_str(), nullptr, nullptr, &error_message);
        if(error_message != nullptr)
        {
            sqlite3_free(error_message);
        }

        sqlite3_close(db);
        return exec_rc == SQLITE_OK;
    }

    server::RouteArg makeStringRouteArg(const std::string & value)
    {
        return server::RouteArg(
            server::RouteArgDef(server::RouteArgType::string, server::RouteArgRequirement::required),
            value);
    }

    // Runs an awaitable coroutine while the full event pipeline is active, so that registry
    // state is populated downstream by the RegistryProjector.  Creates a transient EventRuntime
    // with a LocalEvmSource + RegistryProjector, starts it, runs the awaitable, then stops the
    // runtime so that io_context.run() can complete.
    //
    // The inner awaitable's result is returned.  If the inner awaitable throws, the runtime
    // is stopped first (to satisfy the EventRuntime destructor assertion) and then the
    // exception is re-thrown.
    template<class AwaitableT>
    auto runWithPipeline(
        asio::io_context & io_context,
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & test_name,
        AwaitableT awaitable)
    {
        using RetType = typename AwaitableT::value_type;

        const auto events_paths =
            dcn::tests::events_harness::makeTempEventsPaths(test_name);

        events::EventRuntime event_runtime(
            io_context,
            events::EventRuntimeConfig{
                .hot_db_path       = events_paths.hot_db,
                .chain_id          = 1,
                .ingestion_enabled = true,
                .sources           = {std::make_shared<events::LocalEvmSource>(evm, 1)},
                .poll_interval_ms  = 50,
                .projector_interval_ms = 50
            });

        event_runtime.addProjector(std::make_unique<registry::RegistryProjector>(
            event_runtime.projectionStore(),
            registry,
            event_runtime.writeStrand()));

        event_runtime.start();

        std::optional<RetType> result;

        auto future = asio::co_spawn(
            io_context,
            [&event_runtime, &result, aw = std::move(awaitable)]() mutable
                -> asio::awaitable<void>
            {
                // Always stop the runtime, even if the inner awaitable throws.
                std::exception_ptr eptr;
                try
                {
                    result.emplace(co_await std::move(aw));
                }
                catch(...)
                {
                    eptr = std::current_exception();
                }
                co_await event_runtime.stop();
                if(eptr) std::rethrow_exception(eptr);
            },
            asio::use_future);

        io_context.restart();
        io_context.run();
        future.get();  // propagates exception if the inner awaitable threw
        return std::move(*result);
    }

    TransformationRecord makeTransformationRecord(
        const std::string & name,
        const std::string & author_hex,
        const std::string & sol_src = "return x;")
    {
        TransformationRecord record;
        record.set_author(author_hex);
        record.mutable_transformation()->set_name(name);
        record.mutable_transformation()->set_sol_src(sol_src);
        return record;
    }

    ConditionRecord makeConditionRecord(
        const std::string & name,
        const std::string & author_hex,
        const std::string & sol_src = "return true;")
    {
        ConditionRecord record;
        record.set_author(author_hex);
        record.mutable_condition()->set_name(name);
        record.mutable_condition()->set_sol_src(sol_src);
        return record;
    }

    ConnectorRecord makeConnectorRecord(const std::string & name, const std::string & author_hex)
    {
        ConnectorRecord record;
        record.set_author(author_hex);
        record.mutable_connector()->set_name(name);
        return record;
    }

    void addConnectorDimension(
        ConnectorRecord & record,
        const std::string & composite_name,
        const std::string & transformation_name,
        std::initializer_list<std::pair<std::string, std::string>> bindings = {})
    {
        auto * dimension = record.mutable_connector()->add_dimensions();
        dimension->set_composite(composite_name);

        if(!transformation_name.empty())
        {
            auto * transformation = dimension->add_transformations();
            transformation->set_name(transformation_name);
        }

        for(const auto & [slot, target] : bindings)
        {
            (*dimension->mutable_bindings())[slot] = target;
        }
    }

    std::optional<bool> containsRegistryEntry(
        asio::io_context & io_context,
        evm::EVM & evm_instance,
        const pt::EntityKind kind,
        const std::string & name)
    {
        auto input_data=chain::constructSelector("resolve(uint8,string)");
        const auto key=pt::abi::encodeTuple({pt::abi::uintComponent(static_cast<unsigned>(kind)),pt::abi::stringComponent(name)});
        input_data.insert(input_data.end(),key.begin(),key.end());
        runAwaitable(io_context, evm_instance.setGas(evm_instance.getRegistryAddress(), evm::DEFAULT_GAS_LIMIT));

        const auto exec_result = runAwaitable(
            io_context,
            evm_instance.execute(
                evm_instance.getRegistryAddress(),
                evm_instance.getRegistryAddress(),
                std::move(input_data),
                evm::DEFAULT_GAS_LIMIT,
                0));

        if(!exec_result)
        {
            return std::nullopt;
        }

        const auto & output = exec_result.value();
        if(output.size() < 32)
        {
            return std::nullopt;
        }

        return chain::readAddressWord(output).value_or(chain::Address{}) != chain::Address{};
    }

    std::optional<bool> containsConnector(
        asio::io_context & io_context,
        evm::EVM & evm_instance,
        const std::string & name)
    {
        return containsRegistryEntry(io_context, evm_instance, pt::EntityKind::CONNECTOR, name);
    }

    std::optional<bool> containsTransformation(
        asio::io_context & io_context,
        evm::EVM & evm_instance,
        const std::string & name)
    {
        return containsRegistryEntry(io_context, evm_instance, pt::EntityKind::TRANSFORMATION, name);
    }

    std::optional<bool> containsCondition(
        asio::io_context & io_context,
        evm::EVM & evm_instance,
        const std::string & name)
    {
        return containsRegistryEntry(io_context, evm_instance, pt::EntityKind::CONDITION, name);
    }

    http::Request makeExecuteRequest(const std::string & connector_name)
    {
        json request_json = {
            {"connector_name", connector_name},
            {"particles_count", 8},
            {"dynamic_ri", json::object({
                {"0", json{
                    {"start_point", 0},
                    {"transformation_shift", 0}
                }}
            })}
        };

        http::Request request;
        request.setMethod(http::Method::POST)
               .setPath(http::URL("/simulate"))
               .setVersion("HTTP/1.1")
               .setBody(request_json.dump());

        return request;
    }
}

TEST_F(UnitTest, Registry_SQLite_PersistsRecordsAcrossReopen)
{
    const auto storage_path = makeTestPath("registry_persistence");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(std::filesystem::create_directories(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xA1));
    const auto transformation_record = makeTransformationRecord("PersistTx", author_hex);
    const auto condition_record = makeConditionRecord("PersistCond", author_hex);

    ConnectorRecord connector_record = makeConnectorRecord("PersistConnector", author_hex);
    addConnectorDimension(connector_record, "", "PersistTx");
    connector_record.mutable_connector()->set_condition_name("PersistCond");

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());

        ASSERT_TRUE(runAwaitable(io_context, registry.addTransformation(makeAddressFromByte(0x11), transformation_record)));
        ASSERT_TRUE(runAwaitable(io_context, registry.addCondition(makeAddressFromByte(0x12), condition_record)));
        ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(makeAddressFromByte(0x13), connector_record)));
    }

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());

        const auto transformation_handle = runAwaitable(io_context, registry.getTransformationRecordHandle("PersistTx"));
        ASSERT_TRUE(transformation_handle.has_value());
        ASSERT_TRUE(*transformation_handle);
        EXPECT_EQ((*transformation_handle)->author(), author_hex);
        EXPECT_EQ((*transformation_handle)->transformation().name(), "PersistTx");

        const auto condition_handle = runAwaitable(io_context, registry.getConditionRecordHandle("PersistCond"));
        ASSERT_TRUE(condition_handle.has_value());
        ASSERT_TRUE(*condition_handle);
        EXPECT_EQ((*condition_handle)->author(), author_hex);
        EXPECT_EQ((*condition_handle)->condition().name(), "PersistCond");

        const auto connector_handle = runAwaitable(io_context, registry.getConnectorRecordHandle("PersistConnector"));
        ASSERT_TRUE(connector_handle.has_value());
        ASSERT_TRUE(*connector_handle);
        EXPECT_EQ((*connector_handle)->author(), author_hex);
        EXPECT_EQ((*connector_handle)->connector().name(), "PersistConnector");

        const auto format_hash = runAwaitable(io_context, registry.getFormatHash("PersistConnector"));
        EXPECT_TRUE(format_hash.has_value());
    }
}

TEST_F(UnitTest, SQLiteRegistryStore_CheckpointWal_TruncatePersistsAndShrinksWal)
{
    const auto storage_path = makeTestPath("registry_checkpoint_truncate");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(std::filesystem::create_directories(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xC1));
    {
        registry::SQLiteRegistryStore store(db_path.string());
        for(int i = 0; i < 96; ++i)
        {
            const auto name = std::format("WalTx{}", i);
            auto record = makeTransformationRecord(name, author_hex, "return x + 1;");
            ASSERT_TRUE(store.addTransformation(makeAddressFromByte(static_cast<std::uint8_t>(0x10 + (i % 20))), record));
        }

        const auto wal_path = std::filesystem::path(db_path.string() + "-wal");
        ASSERT_TRUE(std::filesystem::exists(wal_path));

        std::error_code before_ec;
        const auto wal_size_before = std::filesystem::file_size(wal_path, before_ec);
        ASSERT_FALSE(before_ec);
        EXPECT_GT(wal_size_before, 0u);

        EXPECT_TRUE(store.checkpointWal(storage::sqlite::WalCheckpointMode::TRUNCATE));

        std::error_code after_ec;
        const auto wal_size_after = std::filesystem::file_size(wal_path, after_ec);
        ASSERT_FALSE(after_ec);
        EXPECT_LE(wal_size_after, wal_size_before);
        EXPECT_LE(wal_size_after, static_cast<std::uintmax_t>(4096));
    }

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());
        const auto handle = runAwaitable(io_context, registry.getTransformationRecordHandle("WalTx95"));
        ASSERT_TRUE(handle.has_value());
        ASSERT_TRUE(*handle);
        EXPECT_EQ((*handle)->author(), author_hex);
    }
}

TEST_F(UnitTest, Registry_CheckpointWal_PassiveReturnsTrue)
{
    const auto storage_path = makeTestPath("registry_checkpoint_passive");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(std::filesystem::create_directories(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xC2));
    const auto record = makeTransformationRecord("PassiveCheckpointTx", author_hex, "return x;");
    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformation(makeAddressFromByte(0x55), record)));

    EXPECT_TRUE(runAwaitable(io_context, registry.checkpointWal(storage::sqlite::WalCheckpointMode::PASSIVE)).ok);
}

TEST_F(UnitTest, API_ReadEndpoints_ReturnFromDbWithoutEvmDeployment)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xB1));

    const auto transformation_record = makeTransformationRecord("DbOnlyTx", author_hex, "return x + 1;");
    const auto condition_record = makeConditionRecord("DbOnlyCond", author_hex, "return args[0] > 0;");

    ConnectorRecord connector_record = makeConnectorRecord("DbOnlyConnector", author_hex);
    addConnectorDimension(connector_record, "", "DbOnlyTx");
    connector_record.mutable_connector()->set_condition_name("DbOnlyCond");

    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformation(makeAddressFromByte(0x21), transformation_record)));
    ASSERT_TRUE(runAwaitable(io_context, registry.addCondition(makeAddressFromByte(0x22), condition_record)));
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(makeAddressFromByte(0x23), connector_record)));

    {
        http::Request request;
        request.setMethod(http::Method::GET)
               .setPath(http::URL("/transformation/DbOnlyTx"))
               .setVersion("HTTP/1.1");

        std::vector<server::RouteArg> route_args{makeStringRouteArg("DbOnlyTx")};
        const auto response = runAwaitable(
            io_context,
            GET_transformation(request, std::move(route_args), server::QueryArgsList{}, registry));

        ASSERT_EQ(response.getCode(), http::Code::OK);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["name"], "DbOnlyTx");
        EXPECT_EQ(body["author"], author_hex);
        EXPECT_EQ(body["address"], "0x0");
    }

    {
        http::Request request;
        request.setMethod(http::Method::GET)
               .setPath(http::URL("/condition/DbOnlyCond"))
               .setVersion("HTTP/1.1");

        std::vector<server::RouteArg> route_args{makeStringRouteArg("DbOnlyCond")};
        const auto response = runAwaitable(
            io_context,
            GET_condition(request, std::move(route_args), server::QueryArgsList{}, registry));

        ASSERT_EQ(response.getCode(), http::Code::OK);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["name"], "DbOnlyCond");
        EXPECT_EQ(body["author"], author_hex);
        EXPECT_EQ(body["address"], "0x0");
    }

    {
        http::Request request;
        request.setMethod(http::Method::GET)
               .setPath(http::URL("/connector/DbOnlyConnector"))
               .setVersion("HTTP/1.1");

        std::vector<server::RouteArg> route_args{makeStringRouteArg("DbOnlyConnector")};
        const auto response = runAwaitable(
            io_context,
            GET_connector(request, std::move(route_args), server::QueryArgsList{}, registry));

        ASSERT_EQ(response.getCode(), http::Code::OK);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["name"], "DbOnlyConnector");
        EXPECT_EQ(body["author"], author_hex);
        EXPECT_EQ(body["address"], "0x0");
        ASSERT_TRUE(body.contains("format_hash"));
        EXPECT_TRUE(body["format_hash"].is_string());
        EXPECT_FALSE(body["format_hash"].get<std::string>().empty());
    }
}

TEST_F(UnitTest, API_ReadEndpoints_TransformationAndConditionCarryStoredRuntimeCode)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);
    const std::string author_hex = evmc::hex(makeAddressFromByte(0xB2));

    const std::vector<std::uint8_t> code{0x60, 0x01, 0x60, 0x02, 0x01};
    registry::EntitySource source;
    source.content_hash = chain::bytes32ToHex(chain::keccakString("coded content"));

    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformationVersion(
        source, makeAddressFromByte(0x31), makeTransformationRecord("CodedTx", author_hex, "return x + 1;"))));
    ASSERT_TRUE(runAwaitable(io_context, registry.addConditionVersion(
        source, makeAddressFromByte(0x32), makeConditionRecord("CodedCond", author_hex, "return args[0] > 0;"))));

    const auto get = [&](const std::string & kind, const std::string & name)
    {
        http::Request request;
        request.setMethod(http::Method::GET)
               .setPath(http::URL("/" + kind + "/" + name))
               .setVersion("HTTP/1.1");
        std::vector<server::RouteArg> route_args{makeStringRouteArg(name)};
        const auto response = runAwaitable(io_context, kind == "transformation"
            ? GET_transformation(request, std::move(route_args), server::QueryArgsList{}, registry)
            : GET_condition(request, std::move(route_args), server::QueryArgsList{}, registry));
        EXPECT_EQ(response.getCode(), http::Code::OK);
        return json::parse(response.getBody(), nullptr, false);
    };

    // The field is null until the registry holds the code.
    const auto uncoded_transformation = get("transformation", "CodedTx");
    const auto uncoded_condition = get("condition", "CodedCond");
    ASSERT_TRUE(uncoded_transformation.contains("runtime_code"));
    ASSERT_TRUE(uncoded_condition.contains("runtime_code"));
    EXPECT_TRUE(uncoded_transformation["runtime_code"].is_null());
    EXPECT_TRUE(uncoded_condition["runtime_code"].is_null());

    ASSERT_TRUE(runAwaitable(io_context, registry.putRuntimeCode(source.content_hash, code)));
    EXPECT_EQ(get("transformation", "CodedTx")["runtime_code"], "0x6001600201");
    EXPECT_EQ(get("condition", "CodedCond")["runtime_code"], "0x6001600201");
}

TEST_F(UnitTest, Registry_SourceSelectionRefreshesCachesAndNameAdmission)
{
    asio::io_context io;
    registry::Registry registry(io);
    const registry::EntitySource first{.source_id = "eip155:1:first"};
    const registry::EntitySource second{.source_id = "eip155:1:second"};
    const auto first_author = chain::addressToHex(makeAddressFromByte(0x41));
    const auto second_author = chain::addressToHex(makeAddressFromByte(0x42));
    const auto add = [&](const registry::EntitySource & source, const std::string & author, int dimensions)
    {
        ASSERT_TRUE(runAwaitable(io, registry.addTransformationVersion(
            source, {}, makeTransformationRecord("ScopedTx", author))));
        ASSERT_TRUE(runAwaitable(io, registry.addConditionVersion(
            source, {}, makeConditionRecord("ScopedCondition", author))));
        auto connector = makeConnectorRecord("ScopedConnector", author);
        for(int i = 0; i < dimensions; ++i) addConnectorDimension(connector, "", "");
        ASSERT_TRUE(runAwaitable(io, registry.addConnectorVersion(source, {}, connector)));
    };
    const auto expectAuthor = [&](const std::string & author)
    {
        const auto connector = runAwaitable(io, registry.getConnectorRecordHandle("ScopedConnector"));
        const auto transformation = runAwaitable(io, registry.getTransformationRecordHandle("ScopedTx"));
        const auto condition = runAwaitable(io, registry.getConditionRecordHandle("ScopedCondition"));
        ASSERT_TRUE(connector && transformation && condition);
        EXPECT_EQ(chain::normalizeHex((*connector)->author()), author);
        EXPECT_EQ(chain::normalizeHex((*transformation)->author()), author);
        EXPECT_EQ(chain::normalizeHex((*condition)->author()), author);
    };

    ASSERT_TRUE(runAwaitable(io, registry.selectRemoteSource(first.source_id)));
    add(first, first_author, 1);
    const auto first_format = runAwaitable(io, registry.getFormatHash("ScopedConnector"));
    ASSERT_TRUE(first_format);
    add(second, second_author, 2);
    expectAuthor(first_author);
    EXPECT_EQ(runAwaitable(io, registry.getFormatHash("ScopedConnector")), first_format);
    ASSERT_TRUE(runAwaitable(io, registry.addTransformationVersion(
        first, {}, makeTransformationRecord("RetainedTx", first_author))));
    ASSERT_TRUE(runAwaitable(io, admitLocalEntityName(registry, nullptr, pt::EntityKind::TRANSFORMATION, "RetainedTx")));

    ASSERT_TRUE(runAwaitable(io, registry.selectRemoteSource(second.source_id)));
    expectAuthor(second_author);
    const auto second_format = runAwaitable(io, registry.getFormatHash("ScopedConnector"));
    ASSERT_TRUE(second_format);
    EXPECT_NE(second_format, first_format);
    EXPECT_FALSE(runAwaitable(io, registry.getTransformationRecordHandle("RetainedTx")));
    EXPECT_FALSE(runAwaitable(io, admitLocalEntityName(registry, nullptr, pt::EntityKind::TRANSFORMATION, "RetainedTx")));

    // Projection can write another deployment without changing the selected records.
    add(first, first_author, 1);
    expectAuthor(second_author);
    EXPECT_EQ(runAwaitable(io, registry.getFormatHash("ScopedConnector")), second_format);

    ASSERT_TRUE(runAwaitable(io, registry.selectRemoteSource("")));
    EXPECT_FALSE(runAwaitable(io, registry.hasConnector("ScopedConnector")));
    EXPECT_FALSE(runAwaitable(io, registry.hasTransformation("ScopedTx")));
    EXPECT_FALSE(runAwaitable(io, registry.hasCondition("ScopedCondition")));
    EXPECT_FALSE(runAwaitable(io, registry.getFormatHash("ScopedConnector")));
    ASSERT_TRUE(runAwaitable(io, registry.selectRemoteSource(first.source_id)));
    expectAuthor(first_author);
    EXPECT_TRUE(runAwaitable(io, registry.getTransformationRecordHandle("RetainedTx")));
}

TEST_F(UnitTest, API_Simulate_MissingConnectorReturnsNotFound)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("execute_missing_connector");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    auto request = makeExecuteRequest("MissingConnector");
    const auto response = runAwaitable(
        io_context,
        POST_simulate(
            request,
            std::vector<server::RouteArg>{},
            server::QueryArgsList{},
            registry,
            evm_instance,
            cfg));

    ASSERT_EQ(response.getCode(), http::Code::NotFound);
    const auto body = json::parse(response.getBody(), nullptr, false);
    ASSERT_FALSE(body.is_discarded());
    EXPECT_EQ(body["message"], "Connector not found");
}

TEST_F(UnitTest, API_PostConnector_DeploysMissingTransformationDependencyFromDb)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("post_connector_dependency_deploy");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    auth::AuthManager auth_manager(io_context);
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const chain::Address caller = makeAddressFromByte(0x49);
    const std::string caller_hex = evmc::hex(caller);
    (void)runAwaitable(io_context, evm_instance.addAccount(caller, evm::DEFAULT_GAS_LIMIT));
    (void)runAwaitable(io_context, evm_instance.setGas(caller, evm::DEFAULT_GAS_LIMIT));
    const std::string access_token = auth_manager.generateAccessToken(caller);

    const auto transformation_record = makeTransformationRecord("mul", caller_hex, "return x * 2;");
    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformation(makeAddressFromByte(0x4A), transformation_record)));
    // sol_src is not mirrored in the registry; the local EVM redeploy sources it from JSON storage.
    ASSERT_TRUE(writeJsonRecord(storage_path / "transformations" / "mul.json", transformation_record));

    const auto contains_tx_before = containsTransformation(io_context, evm_instance, "mul");
    ASSERT_TRUE(contains_tx_before.has_value());
    EXPECT_FALSE(*contains_tx_before);

    Connector connector;
    connector.set_name("connector_with_mul");
    auto * dimension = connector.add_dimensions();
    auto * transformation = dimension->add_transformations();
    transformation->set_name("mul");

    const auto connector_json_res = parse::parseToJson(connector, parse::use_protobuf);
    ASSERT_TRUE(connector_json_res.has_value());

    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    http::Request request;
    request.setMethod(http::Method::POST)
           .setPath(http::URL("/connector"))
           .setVersion("HTTP/1.1")
           .setBody(*connector_json_res)
           .setHeader(http::Header::Authorization, std::format("Bearer {}", access_token));

    // Run with the full pipeline so the RegistryProjector materialises registry state downstream.
    const auto response = runWithPipeline(
        io_context,
        evm_instance,
        registry,
        "post_connector_dep_deploy",
        POST_connector(
            request,
            std::vector<server::RouteArg>{},
            server::QueryArgsList{},
            auth_manager,
            registry,
            evm_instance,
            cfg));

    ASSERT_EQ(response.getCode(), http::Code::Created);
    const auto body = json::parse(response.getBody(), nullptr, false);
    ASSERT_FALSE(body.is_discarded());
    EXPECT_EQ(body["name"], "connector_with_mul");
    EXPECT_EQ(body["author"], chain::normalizeHex(caller_hex));

    const auto contains_tx_after = containsTransformation(io_context, evm_instance, "mul");
    ASSERT_TRUE(contains_tx_after.has_value());
    EXPECT_TRUE(*contains_tx_after);

    // EVM-presence check: connector is on-chain (registry DB population is now downstream via
    // the event pipeline / RegistryProjector, not synchronous at deploy time).
    const auto contains_connector_after = containsConnector(io_context, evm_instance, "connector_with_mul");
    ASSERT_TRUE(contains_connector_after.has_value());
    EXPECT_TRUE(*contains_connector_after);
}

TEST_F(UnitTest, API_PostConnector_MissingTransformationDependencyReturnsBadRequest)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("post_connector_missing_dependency");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    auth::AuthManager auth_manager(io_context);
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const chain::Address caller = makeAddressFromByte(0x4B);
    const std::string caller_hex = evmc::hex(caller);
    (void)runAwaitable(io_context, evm_instance.addAccount(caller, evm::DEFAULT_GAS_LIMIT));
    (void)runAwaitable(io_context, evm_instance.setGas(caller, evm::DEFAULT_GAS_LIMIT));
    const std::string access_token = auth_manager.generateAccessToken(caller);

    Connector connector;
    connector.set_name("connector_missing_tx");
    auto * dimension = connector.add_dimensions();
    auto * transformation = dimension->add_transformations();
    transformation->set_name("mul_missing");

    const auto connector_json_res = parse::parseToJson(connector, parse::use_protobuf);
    ASSERT_TRUE(connector_json_res.has_value());

    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    http::Request request;
    request.setMethod(http::Method::POST)
           .setPath(http::URL("/connector"))
           .setVersion("HTTP/1.1")
           .setBody(*connector_json_res)
           .setHeader(http::Header::Authorization, std::format("Bearer {}", access_token));

    const auto response = runAwaitable(
        io_context,
        POST_connector(
            request,
            std::vector<server::RouteArg>{},
            server::QueryArgsList{},
            auth_manager,
            registry,
            evm_instance,
            cfg));

    ASSERT_EQ(response.getCode(), http::Code::BadRequest);
    const auto body = json::parse(response.getBody(), nullptr, false);
    ASSERT_FALSE(body.is_discarded());
    EXPECT_EQ(body["message"], "Failed to deploy connector. Error: Transformation missing");

    const auto contains_connector = containsConnector(io_context, evm_instance, "connector_missing_tx");
    ASSERT_TRUE(contains_connector.has_value());
    EXPECT_FALSE(*contains_connector);

    const auto connector_handle = runAwaitable(io_context, registry.getConnectorRecordHandle("connector_missing_tx"));
    EXPECT_FALSE(connector_handle.has_value());
}

TEST_F(UnitTest, API_PostConnector_DuplicateAfterRestartReturnsAlreadyRegistered)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("post_connector_duplicate_restart");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    const chain::Address caller = makeAddressFromByte(0x5A);
    const std::string caller_hex = evmc::hex(caller);

    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    Connector connector;
    connector.set_name("connector_dup_restart");
    connector.add_dimensions();
    const auto connector_json_res = parse::parseToJson(connector, parse::use_protobuf);
    ASSERT_TRUE(connector_json_res.has_value());

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());
        auth::AuthManager auth_manager(io_context);
        evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
        io_context.run();

        (void)runAwaitable(io_context, evm_instance.addAccount(caller, evm::DEFAULT_GAS_LIMIT));
        (void)runAwaitable(io_context, evm_instance.setGas(caller, evm::DEFAULT_GAS_LIMIT));
        const std::string access_token = auth_manager.generateAccessToken(caller);

        http::Request request;
        request.setMethod(http::Method::POST)
               .setPath(http::URL("/connector"))
               .setVersion("HTTP/1.1")
               .setBody(*connector_json_res)
               .setHeader(http::Header::Authorization, std::format("Bearer {}", access_token));

        // Run with the full pipeline so the RegistryProjector materialises registry state downstream.
        const auto response = runWithPipeline(
            io_context,
            evm_instance,
            registry,
            "post_connector_dup_s1",
            POST_connector(
                request,
                std::vector<server::RouteArg>{},
                server::QueryArgsList{},
                auth_manager,
                registry,
                evm_instance,
                cfg));

        ASSERT_EQ(response.getCode(), http::Code::Created);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["name"], "connector_dup_restart");
        EXPECT_EQ(body["author"], chain::normalizeHex(caller_hex));
    }

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());
        auth::AuthManager auth_manager(io_context);
        evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
        io_context.run();

        (void)runAwaitable(io_context, evm_instance.addAccount(caller, evm::DEFAULT_GAS_LIMIT));
        (void)runAwaitable(io_context, evm_instance.setGas(caller, evm::DEFAULT_GAS_LIMIT));
        const std::string access_token = auth_manager.generateAccessToken(caller);

        const auto contains_before = containsConnector(io_context, evm_instance, "connector_dup_restart");
        ASSERT_TRUE(contains_before.has_value());
        EXPECT_FALSE(*contains_before);

        // Simulate server startup: re-deploy stored connectors from JSON storage onto the
        // fresh EVM. Without this the EVM registry is empty and a duplicate POST would succeed
        // instead of returning CONNECTOR_ALREADY_REGISTERED.
        (void)runAwaitable(io_context, loader::loadStoredConnectors(evm_instance, registry, storage_path));

        http::Request request;
        request.setMethod(http::Method::POST)
               .setPath(http::URL("/connector"))
               .setVersion("HTTP/1.1")
               .setBody(*connector_json_res)
               .setHeader(http::Header::Authorization, std::format("Bearer {}", access_token));

        const auto response = runAwaitable(
            io_context,
            POST_connector(
                request,
                std::vector<server::RouteArg>{},
                server::QueryArgsList{},
                auth_manager,
                registry,
                evm_instance,
                cfg));

        ASSERT_EQ(response.getCode(), http::Code::BadRequest);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["message"], "Failed to deploy connector. Error: Connector already registered");

        const auto contains_after = containsConnector(io_context, evm_instance, "connector_dup_restart");
        ASSERT_TRUE(contains_after.has_value());
        EXPECT_TRUE(*contains_after);
    }
}

TEST_F(UnitTest, API_PostTransformation_DuplicateAfterRestartReturnsAlreadyRegistered)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("post_transformation_duplicate_restart");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    const chain::Address caller = makeAddressFromByte(0x5B);
    const std::string caller_hex = evmc::hex(caller);

    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    Transformation transformation;
    transformation.set_name("tx_dup_restart");
    transformation.set_sol_src("return x + 1;");
    const auto transformation_json_res = parse::parseToJson(transformation, parse::use_protobuf);
    ASSERT_TRUE(transformation_json_res.has_value());

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());
        auth::AuthManager auth_manager(io_context);
        evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
        io_context.run();

        (void)runAwaitable(io_context, evm_instance.addAccount(caller, evm::DEFAULT_GAS_LIMIT));
        (void)runAwaitable(io_context, evm_instance.setGas(caller, evm::DEFAULT_GAS_LIMIT));
        const std::string access_token = auth_manager.generateAccessToken(caller);

        http::Request request;
        request.setMethod(http::Method::POST)
               .setPath(http::URL("/transformation"))
               .setVersion("HTTP/1.1")
               .setBody(*transformation_json_res)
               .setHeader(http::Header::Authorization, std::format("Bearer {}", access_token));

        // Run with the full pipeline so the RegistryProjector materialises registry state downstream.
        const auto response = runWithPipeline(
            io_context,
            evm_instance,
            registry,
            "post_tx_dup_s1",
            POST_transformation(
                request,
                std::vector<server::RouteArg>{},
                server::QueryArgsList{},
                auth_manager,
                registry,
                evm_instance,
                cfg));

        ASSERT_EQ(response.getCode(), http::Code::Created);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["name"], "tx_dup_restart");
        EXPECT_EQ(body["author"], chain::normalizeHex(caller_hex));
    }

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());
        auth::AuthManager auth_manager(io_context);
        evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
        io_context.run();

        (void)runAwaitable(io_context, evm_instance.addAccount(caller, evm::DEFAULT_GAS_LIMIT));
        (void)runAwaitable(io_context, evm_instance.setGas(caller, evm::DEFAULT_GAS_LIMIT));
        const std::string access_token = auth_manager.generateAccessToken(caller);

        const auto contains_before = containsTransformation(io_context, evm_instance, "tx_dup_restart");
        ASSERT_TRUE(contains_before.has_value());
        EXPECT_FALSE(*contains_before);

        // Simulate server startup: re-deploy stored transformations onto the fresh EVM.
        // Without this the EVM registry is empty and a duplicate POST would succeed
        // instead of returning TRANSFORMATION_ALREADY_REGISTERED.
        (void)runAwaitable(io_context, loader::loadStoredTransformations(evm_instance, registry, storage_path));

        http::Request request;
        request.setMethod(http::Method::POST)
               .setPath(http::URL("/transformation"))
               .setVersion("HTTP/1.1")
               .setBody(*transformation_json_res)
               .setHeader(http::Header::Authorization, std::format("Bearer {}", access_token));

        const auto response = runAwaitable(
            io_context,
            POST_transformation(
                request,
                std::vector<server::RouteArg>{},
                server::QueryArgsList{},
                auth_manager,
                registry,
                evm_instance,
                cfg));

        ASSERT_EQ(response.getCode(), http::Code::BadRequest);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["message"], "Failed to deploy transformation. Error: Transformation already registered");

        const auto contains_after = containsTransformation(io_context, evm_instance, "tx_dup_restart");
        ASSERT_TRUE(contains_after.has_value());
        EXPECT_TRUE(*contains_after);
    }
}

// A creation refused for local capacity is the server's condition, not the client's:
// it is answered 507 and nothing is compiled or stored.
TEST_F(UnitTest, API_PostTransformation_StorageAdmissionRefusalReturnsInsufficientStorage)
{
    const auto storage_path = makeTestPath("post_transformation_storage_refused");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));

    auto & limits = loader::localStorageAdmission().limits;
    struct RestoreLimits
    {
        loader::StorageLimits & limits;
        loader::StorageLimits saved;
        ~RestoreLimits() { limits = saved; }
    } restore{limits, limits};
    limits.free_bytes = std::numeric_limits<std::uintmax_t>::max();

    const chain::Address caller = makeAddressFromByte(0x5D);
    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    Transformation transformation;
    transformation.set_name("tx_storage_refused");
    transformation.set_sol_src("return x + 1;");
    const auto transformation_json_res = parse::parseToJson(transformation, parse::use_protobuf);
    ASSERT_TRUE(transformation_json_res.has_value());

    asio::io_context io_context;
    registry::Registry registry(io_context, (storage_path / "registry.sqlite").string());
    auth::AuthManager auth_manager(io_context);
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    http::Request request;
    request.setMethod(http::Method::POST)
           .setPath(http::URL("/transformation"))
           .setVersion("HTTP/1.1")
           .setBody(*transformation_json_res)
           .setHeader(http::Header::Authorization, std::format("Bearer {}", auth_manager.generateAccessToken(caller)));

    const auto response = runAwaitable(
        io_context,
        POST_transformation(
            request,
            std::vector<server::RouteArg>{},
            server::QueryArgsList{},
            auth_manager,
            registry,
            evm_instance,
            cfg));

    ASSERT_EQ(response.getCode(), http::Code::InsufficientStorage);
    const auto body = json::parse(response.getBody(), nullptr, false);
    ASSERT_FALSE(body.is_discarded());
    EXPECT_EQ(body["message"], "Failed to deploy transformation. Error: Local storage capacity exhausted");
    EXPECT_FALSE(std::filesystem::exists(storage_path / "transformations" / "tx_storage_refused.json"));
}

// Without the in-process EVM event source a created entity would never reach the registry, so
// creation is refused before anything is stored.
TEST_F(UnitTest, API_PostEntity_IsForbiddenWithoutTheLocalEventSource)
{
    const auto storage_path = makeTestPath("post_entity_without_local_source");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));

    config::Config cfg;
    cfg.storage_path = storage_path;

    asio::io_context io_context;
    registry::Registry registry(io_context, (storage_path / "registry.sqlite").string());
    auth::AuthManager auth_manager(io_context);
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const auto request = [&](const std::string & path, const std::string & body)
    {
        http::Request created;
        created.setMethod(http::Method::POST)
               .setPath(http::URL(path))
               .setVersion("HTTP/1.1")
               .setBody(body)
               .setHeader(http::Header::Authorization,
                   std::format("Bearer {}", auth_manager.generateAccessToken(makeAddressFromByte(0x5E))));
        return created;
    };
    const auto expectForbidden = [](const http::Response & response)
    {
        EXPECT_EQ(response.getCode(), http::Code::Forbidden);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["message"], "Entity creation is disabled on this server");
    };

    expectForbidden(runAwaitable(io_context, POST_transformation(
        request("/transformation", R"({"name":"tx_no_local_source","sol_src":"return x;"})"),
        {}, {}, auth_manager, registry, evm_instance, cfg)));
    expectForbidden(runAwaitable(io_context, POST_condition(
        request("/condition", R"({"name":"cond_no_local_source","sol_src":"return true;"})"),
        {}, {}, auth_manager, registry, evm_instance, cfg)));
    expectForbidden(runAwaitable(io_context, POST_connector(
        request("/connector", R"({"name":"conn_no_local_source","dimensions":[{}]})"),
        {}, {}, auth_manager, registry, evm_instance, cfg)));

    EXPECT_FALSE(std::filesystem::exists(storage_path / "transformations" / "tx_no_local_source.json"));
    EXPECT_FALSE(std::filesystem::exists(storage_path / "conditions" / "cond_no_local_source.json"));
    EXPECT_FALSE(std::filesystem::exists(storage_path / "connectors" / "conn_no_local_source.json"));
}

TEST_F(UnitTest, API_PostCondition_DuplicateAfterRestartReturnsAlreadyRegistered)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("post_condition_duplicate_restart");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    const chain::Address caller = makeAddressFromByte(0x5C);
    const std::string caller_hex = evmc::hex(caller);

    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    Condition condition;
    condition.set_name("cond_dup_restart");
    condition.set_sol_src("return true;");
    const auto condition_json_res = parse::parseToJson(condition, parse::use_protobuf);
    ASSERT_TRUE(condition_json_res.has_value());

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());
        auth::AuthManager auth_manager(io_context);
        evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
        io_context.run();

        (void)runAwaitable(io_context, evm_instance.addAccount(caller, evm::DEFAULT_GAS_LIMIT));
        (void)runAwaitable(io_context, evm_instance.setGas(caller, evm::DEFAULT_GAS_LIMIT));
        const std::string access_token = auth_manager.generateAccessToken(caller);

        http::Request request;
        request.setMethod(http::Method::POST)
               .setPath(http::URL("/condition"))
               .setVersion("HTTP/1.1")
               .setBody(*condition_json_res)
               .setHeader(http::Header::Authorization, std::format("Bearer {}", access_token));

        // Run with the full pipeline so the RegistryProjector materialises registry state downstream.
        const auto response = runWithPipeline(
            io_context,
            evm_instance,
            registry,
            "post_cond_dup_s1",
            POST_condition(
                request,
                std::vector<server::RouteArg>{},
                server::QueryArgsList{},
                auth_manager,
                registry,
                evm_instance,
                cfg));

        ASSERT_EQ(response.getCode(), http::Code::Created);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["name"], "cond_dup_restart");
        EXPECT_EQ(body["author"], chain::normalizeHex(caller_hex));
    }

    {
        asio::io_context io_context;
        registry::Registry registry(io_context, db_path.string());
        auth::AuthManager auth_manager(io_context);
        evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
        io_context.run();

        (void)runAwaitable(io_context, evm_instance.addAccount(caller, evm::DEFAULT_GAS_LIMIT));
        (void)runAwaitable(io_context, evm_instance.setGas(caller, evm::DEFAULT_GAS_LIMIT));
        const std::string access_token = auth_manager.generateAccessToken(caller);

        const auto contains_before = containsCondition(io_context, evm_instance, "cond_dup_restart");
        ASSERT_TRUE(contains_before.has_value());
        EXPECT_FALSE(*contains_before);

        // Simulate server startup: re-deploy stored conditions onto the fresh EVM.
        // Without this the EVM registry is empty and a duplicate POST would succeed
        // instead of returning CONDITION_ALREADY_REGISTERED.
        (void)runAwaitable(io_context, loader::loadStoredConditions(evm_instance, registry, storage_path));

        http::Request request;
        request.setMethod(http::Method::POST)
               .setPath(http::URL("/condition"))
               .setVersion("HTTP/1.1")
               .setBody(*condition_json_res)
               .setHeader(http::Header::Authorization, std::format("Bearer {}", access_token));

        const auto response = runAwaitable(
            io_context,
            POST_condition(
                request,
                std::vector<server::RouteArg>{},
                server::QueryArgsList{},
                auth_manager,
                registry,
                evm_instance,
                cfg));

        ASSERT_EQ(response.getCode(), http::Code::BadRequest);
        const auto body = json::parse(response.getBody(), nullptr, false);
        ASSERT_FALSE(body.is_discarded());
        EXPECT_EQ(body["message"], "Failed to deploy condition. Error: Condition already registered");

        const auto contains_after = containsCondition(io_context, evm_instance, "cond_dup_restart");
        ASSERT_TRUE(contains_after.has_value());
        EXPECT_TRUE(*contains_after);
    }
}

TEST_F(UnitTest, API_Simulate_LazilyDeploysConnectorClosureFromDb)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("execute_lazy_deploy");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x54));

    const auto transformation_record = makeTransformationRecord("LazyTx", author_hex);
    ConnectorRecord connector_record = makeConnectorRecord("LazyConnector", author_hex);
    addConnectorDimension(connector_record, "", "LazyTx");

    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformation(makeAddressFromByte(0x31), transformation_record)));
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(makeAddressFromByte(0x32), connector_record)));
    // sol_src is not mirrored in the registry; the lazy redeploy of the transformation sources it from JSON storage.
    ASSERT_TRUE(writeJsonRecord(storage_path / "transformations" / "LazyTx.json", transformation_record));

    const auto contains_tx_before = containsTransformation(io_context, evm_instance, "LazyTx");
    ASSERT_TRUE(contains_tx_before.has_value());
    EXPECT_FALSE(*contains_tx_before);

    const auto contains_connector_before = containsConnector(io_context, evm_instance, "LazyConnector");
    ASSERT_TRUE(contains_connector_before.has_value());
    EXPECT_FALSE(*contains_connector_before);

    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    auto request = makeExecuteRequest("LazyConnector");
    const auto response = runAwaitable(
        io_context,
        POST_simulate(
            request,
            std::vector<server::RouteArg>{},
            server::QueryArgsList{},
            registry,
            evm_instance,
            cfg));

    ASSERT_EQ(response.getCode(), http::Code::OK);
    const auto body = json::parse(response.getBody(), nullptr, false);
    ASSERT_FALSE(body.is_discarded());
    EXPECT_TRUE(body.is_array());

    const auto contains_tx_after = containsTransformation(io_context, evm_instance, "LazyTx");
    ASSERT_TRUE(contains_tx_after.has_value());
    EXPECT_TRUE(*contains_tx_after);

    const auto contains_connector_after = containsConnector(io_context, evm_instance, "LazyConnector");
    ASSERT_TRUE(contains_connector_after.has_value());
    EXPECT_TRUE(*contains_connector_after);

    // Deploying names the address the connector is selected at, which the runner then resolves:
    // both calls of executeAll run in one EVM step, in order.
    const auto selected = runAwaitable(io_context,
        loader::ensureConnectorDeployed(evm_instance, registry, "LazyConnector", storage_path));
    ASSERT_TRUE(selected.has_value());
    auto resolve = chain::constructSelector("resolve(uint8,string)");
    const auto key = pt::abi::encodeTuple({
        pt::abi::uintComponent(static_cast<unsigned>(pt::EntityKind::CONNECTOR)), pt::abi::stringComponent("LazyConnector")});
    resolve.insert(resolve.end(), key.begin(), key.end());
    const auto results = runAwaitable(io_context, evm_instance.executeAll({
        {.sender = evm_instance.getRunnerAddress(), .recipient = evm_instance.getRegistryAddress(),
            .input = resolve, .gas_limit = evm::DEFAULT_GAS_LIMIT},
        {.sender = evm_instance.getRunnerAddress(), .recipient = chain::Address{}, .input = resolve,
            .gas_limit = evm::DEFAULT_GAS_LIMIT}}));
    ASSERT_EQ(results.size(), 2u);
    ASSERT_TRUE(results[0].has_value());
    EXPECT_EQ(chain::readAddressWord(*results[0]), selected);
    ASSERT_FALSE(results[1].has_value());
    EXPECT_EQ(results[1].error().kind, chain::ExecuteError::Kind::INVALID_INPUT);

    // The run has the gas cap of POST /execute: under too small a cap it is refused.
    cfg.execute.max_gas = 5'000;
    const auto capped = runAwaitable(io_context, POST_simulate(
        makeExecuteRequest("LazyConnector"), {}, {}, registry, evm_instance, cfg));
    ASSERT_EQ(capped.getCode(), http::Code::BadRequest) << capped.getBody();
    EXPECT_NE(capped.getBody().find("gas cap of 5000"), std::string::npos) << capped.getBody();
}

TEST_F(UnitTest, API_Simulate_BrokenDbDependencyReturnsInvariantError)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("execute_invariant_error");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    const chain::Address author = makeAddressFromByte(0x61);
    const std::string author_hex = evmc::hex(author);

    ConnectorRecord broken_connector = makeConnectorRecord("BrokenConnector", author_hex);
    addConnectorDimension(broken_connector, "", "MissingTx");

    {
        registry::SQLiteRegistryStore store(db_path.string());
        const evmc::bytes32 zero_format_hash{};
        const std::vector<registry::ScalarLabel> empty_labels;
        ASSERT_TRUE(store.addConnector(makeAddressFromByte(0x62), broken_connector, zero_format_hash, empty_labels));
    }

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    config::Config cfg;
    cfg.storage_path = storage_path;
    cfg.chain_ingestion.use_local_evm_source = true;

    auto request = makeExecuteRequest("BrokenConnector");
    const auto response = runAwaitable(
        io_context,
        POST_simulate(
            request,
            std::vector<server::RouteArg>{},
            server::QueryArgsList{},
            registry,
            evm_instance,
            cfg));

    ASSERT_EQ(response.getCode(), http::Code::InternalServerError);
    const auto body = json::parse(response.getBody(), nullptr, false);
    ASSERT_FALSE(body.is_discarded());
    EXPECT_EQ(body["message"], "Connector deployment invariant failed");

    const auto contains_connector_after = containsConnector(io_context, evm_instance, "BrokenConnector");
    ASSERT_TRUE(contains_connector_after.has_value());
    EXPECT_FALSE(*contains_connector_after);
}

// A chain-only connector runs on the local EVM from the creation code the chain deployed it
// and its transformation from, so constructor-initialized state survives: the
// transformation's source declares `uint256 bias = 7` outside its run body, which only its
// constructor sets. It simulates exactly like the same definitions created on this server.
// No chain is contacted and no compiler output of the publisher is needed.
TEST_F(UnitTest, API_Simulate_ReplaysChainEntitiesWithTheirConstructorState)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto root = makeTestPath("simulate_chain_replay");
    PathScope root_scope(root);
    const auto publisher_storage = root / "publisher";
    const auto local_storage = root / "local";
    const auto chain_storage = root / "chain";
    for(const auto & path : {publisher_storage, local_storage, chain_storage})
    {
        ASSERT_TRUE(prepareStorageLayout(path));
    }

    asio::io_context io_context;
    registry::Registry publisher_registry(io_context);
    evm::EVM publisher_evm(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    registry::Registry local_registry(io_context);
    evm::EVM local_evm(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    registry::Registry chain_registry(io_context, (root / "registry.sqlite").string());
    evm::EVM chain_evm(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const std::string author_hex = chain::addressToHex(makeAddressFromByte(0x56));
    // This server only accepts a function body, so its own version adds the 7 in the body.
    const auto transformation_record = makeTransformationRecord("BiasedTx", author_hex, "return x + 7;");
    ConnectorRecord connector_record = makeConnectorRecord("ChainConnector", author_hex);
    addConnectorDimension(connector_record, "", "BiasedTx");

    ASSERT_TRUE(runAwaitable(io_context, loader::deployTransformation(
        publisher_evm, publisher_registry, transformation_record, publisher_storage)).has_value());
    const auto transformation_publication = runAwaitable(io_context, loader::prepareTransformationPublication(
        publisher_evm, transformation_record, publisher_storage));
    ASSERT_TRUE(transformation_publication.has_value());

    // What another publisher put on chain: a transformation keeping its bias in a state
    // variable its constructor initializes, which only creation code can reproduce.
    const auto biased = runAwaitable(io_context, publisher_evm.compileSource(
        "BiasedTx.sol",
        "//SPDX-License-Identifier: MIT\n"
        "pragma solidity ^0.8.0;\n"
        "import \"transformation/TransformationBase.sol\";\n"
        "contract BiasedTx is TransformationBase{\n"
        "constructor(bytes32 contentHash_) TransformationBase(contentHash_){}\n"
        + pt::entityIdentityFunction(pt::EntityKind::TRANSFORMATION, "BiasedTx") +
        "function getArgsCount() public pure override returns (uint32){return 0;}\n"
        "uint256 bias = 7;\n"
        "function _runImpl(uint32 x, uint32 [] memory) internal view virtual override returns (uint32){ return x + uint32(bias); }\n"
        "}",
        "BiasedTx",
        publisher_storage / "transformations" / "build"));
    ASSERT_TRUE(biased.has_value()) << biased.error().message;
    loader::PreparedPublication biased_publication = *transformation_publication;
    biased_publication.creation_code = biased->creation_code;
    const auto & content_hash = biased_publication.publication.content_hash;
    biased_publication.creation_code.insert(biased_publication.creation_code.end(), content_hash.bytes, content_hash.bytes + 32);
    const auto connector_publication = runAwaitable(io_context, loader::prepareConnectorPublication(
        publisher_evm, connector_record, publisher_storage));
    ASSERT_TRUE(connector_publication.has_value());
    const auto published_connector = runAwaitable(io_context, loader::deployConnector(
        publisher_evm, publisher_registry, connector_record, publisher_storage));
    ASSERT_TRUE(published_connector);
    const auto connector_runtime = runAwaitable(io_context, publisher_evm.getCode(*published_connector));
    const auto clone = pt::decodeConnectorClone(connector_runtime);
    ASSERT_TRUE(clone);
    ASSERT_EQ(clone->dependencies.size(), 1u);


    config::Config cfg;
    cfg.chain_ingestion.use_local_evm_source = true;
    const auto simulate = [&](registry::Registry & registry, evm::EVM & evm, const std::filesystem::path & storage)
    {
        cfg.storage_path = storage;
        return runAwaitable(io_context, POST_simulate(
            makeExecuteRequest("ChainConnector"), {}, {}, registry, evm, cfg));
    };

    // The same definitions created on this server.
    ASSERT_TRUE(runAwaitable(io_context, local_registry.addTransformation(makeAddressFromByte(0x31), transformation_record)));
    ASSERT_TRUE(writeJsonRecord(local_storage / "transformations" / "BiasedTx.json", transformation_record));
    ASSERT_TRUE(runAwaitable(io_context, local_registry.addConnector(makeAddressFromByte(0x32), connector_record)));
    ASSERT_TRUE(writeJsonRecord(local_storage / "connectors" / "ChainConnector.json", connector_record));
    const auto local = simulate(local_registry, local_evm, local_storage);
    ASSERT_EQ(local.getCode(), http::Code::OK) << local.getBody();

    // The chain versions as projected: the transformation back-filled from registry state,
    // the connector from its event.
    const auto chainSource = [](const loader::PreparedPublication & prepared, const std::int64_t log_index)
    {
        return registry::EntitySource{
            .source_id = "eip155:1:0x00000000000000000000000000000000000000ab",
            .chain_namespace = "eip155:1",
            .registry_address = "0x00000000000000000000000000000000000000ab",
            .content_hash = chain::bytes32ToHex(prepared.publication.content_hash),
            .block_hash = "0x" + std::string(64, 'c'),
            .log_index = log_index};
    };
    const chain::Address transformation_address = makeAddressFromByte(0x71);
    const chain::Address connector_address = makeAddressFromByte(0x72);
    TransformationRecord chain_transformation = transformation_record;
    chain_transformation.mutable_transformation()->clear_sol_src();
    ASSERT_TRUE(runAwaitable(io_context, chain_registry.addTransformationVersion(
        chainSource(biased_publication, -1), transformation_address, chain_transformation)));
    ASSERT_TRUE(runAwaitable(io_context, chain_registry.addConnectorVersion(
        chainSource(*connector_publication, 3), connector_address, connector_record)));
    ASSERT_FALSE(runAwaitable(io_context, chain_registry.hasLocalEntity(pt::EntityKind::CONNECTOR, "ChainConnector")));

    const std::string source_id = chainSource(*connector_publication, 3).source_id;
    const auto incomplete = simulate(chain_registry, chain_evm, chain_storage);
    EXPECT_EQ(incomplete.getCode(), http::Code::ServiceUnavailable);
    EXPECT_NE(incomplete.getBody().find("no verified creation code"), std::string::npos);

    std::vector<std::uint8_t> args(connector_runtime.begin() + 45, connector_runtime.end());
    std::copy_n(transformation_address.bytes, 20, args.begin() + clone->dependencies_offset - 45 + 1);
    ASSERT_TRUE(runAwaitable(io_context, chain_registry.putChainCreationCode(source_id, connector_address,
        pt::connectorCloneCode(clone->implementation, args))));
    const auto missing_dependency = simulate(chain_registry, chain_evm, chain_storage);
    EXPECT_EQ(missing_dependency.getCode(), http::Code::ServiceUnavailable);
    EXPECT_NE(missing_dependency.getBody().find("no verified creation code"), std::string::npos);
    ASSERT_TRUE(runAwaitable(io_context, chain_registry.putChainCreationCode(
        source_id, transformation_address, biased_publication.creation_code)));
    const auto implementation = publisher_evm.connectorContract();
    ASSERT_TRUE(implementation);
    ASSERT_TRUE(runAwaitable(io_context, chain_registry.putChainCreationCode(
        source_id, clone->implementation, implementation->creation_code)));
    const auto from_chain = simulate(chain_registry, chain_evm, chain_storage);
    ASSERT_EQ(from_chain.getCode(), http::Code::OK) << from_chain.getBody();
    EXPECT_EQ(from_chain.getBody(), local.getBody());

    // The original pin survives a different version stored under the same name and a restart.
    auto replacement = chain_transformation;
    replacement.mutable_transformation()->set_args_count(1);
    auto replacement_source = chainSource(biased_publication, 4);
    replacement_source.content_hash = "0x" + std::string(64, 'd');
    ASSERT_TRUE(runAwaitable(io_context, chain_registry.addTransformationVersion(
        replacement_source, makeAddressFromByte(0x73), replacement)));
    registry::Registry reopened(io_context, (root / "registry.sqlite").string());
    evm::EVM restarted(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.restart();
    io_context.run();
    const auto after_restart = simulate(reopened, restarted, chain_storage);
    ASSERT_EQ(after_restart.getCode(), http::Code::OK) << after_restart.getBody();
    EXPECT_EQ(after_restart.getBody(), from_chain.getBody());

    // Nothing was compiled for the chain entities.
    EXPECT_FALSE(std::filesystem::exists(chain_storage / "transformations" / "build" / "BiasedTx.bin"));
    EXPECT_FALSE(std::filesystem::exists(chain_storage / "connectors" / "build" / "ChainConnector.bin"));
}

TEST_F(UnitTest, API_Simulate_ReplaysArchivedCompositeBindingsWithoutCurrentDependencies)
{
    const auto root = makeTestPath("archived_composite_bindings");
    PathScope cleanup(root);
    const auto storage = root / "storage";
    ASSERT_TRUE(prepareStorageLayout(storage));
    asio::io_context io;
    const auto author = makeAddressFromByte(0x57);
    const auto author_hex = chain::addressToHex(author);
    const auto db = (root / "registry.sqlite").string();
    const std::string source_id = "eip155:1:archive";
    config::Config cfg;
    cfg.storage_path = storage;
    cfg.chain_ingestion.use_local_evm_source = true;
    std::string expected;
    {
        registry::Registry registry(io, db);
        evm::EVM publisher(io, EVMC_SHANGHAI, solcPath(), ptPath());
        io.run();
        const auto transform = makeTransformationRecord("ArchiveStep", author_hex, "return x + 1;");
        const auto condition = makeConditionRecord("ArchiveGate", author_hex, "return true;");
        const auto tx = runAwaitable(io, loader::deployTransformation(publisher, registry, transform, storage));
        const auto gate = runAwaitable(io, loader::deployCondition(publisher, registry, condition, storage));
        ASSERT_TRUE(tx);
        ASSERT_TRUE(gate);
        const auto prepared_tx = runAwaitable(io, loader::prepareTransformationPublication(publisher, transform, storage));
        const auto prepared_gate = runAwaitable(io, loader::prepareConditionPublication(publisher, condition, storage));
        ASSERT_TRUE(prepared_tx);
        ASSERT_TRUE(prepared_gate);
        ASSERT_TRUE(runAwaitable(io, registry.putChainCreationCode(source_id, *tx, prepared_tx->creation_code)));
        ASSERT_TRUE(runAwaitable(io, registry.putChainCreationCode(source_id, *gate, prepared_gate->creation_code)));
        ASSERT_TRUE(runAwaitable(io, registry.addTransformation(*tx, transform)));
        ASSERT_TRUE(runAwaitable(io, registry.addCondition(*gate, condition)));

        auto leaf = makeConnectorRecord("ArchiveLeaf", author_hex);
        addConnectorDimension(leaf, "", "ArchiveStep");
        leaf.mutable_connector()->set_condition_name("ArchiveGate");
        auto replacement = makeConnectorRecord("ArchiveReplacement", author_hex);
        addConnectorDimension(replacement, "", "ArchiveStep");
        addConnectorDimension(replacement, "", "ArchiveStep");
        auto composite = makeConnectorRecord("ArchiveComposite", author_hex);
        addConnectorDimension(composite, "ArchiveLeaf", "ArchiveStep", {{"0", "ArchiveReplacement"}});
        auto top = makeConnectorRecord("ArchiveTop", author_hex);
        addConnectorDimension(top, "ArchiveComposite", "ArchiveStep");
        addConnectorDimension(top, "ArchiveComposite", "ArchiveStep");
        for(const auto & record : {leaf, replacement, composite, top})
        {
            const auto address = runAwaitable(io, loader::deployConnector(publisher, registry, record, storage));
            ASSERT_TRUE(address);
            const auto code = runAwaitable(io, publisher.getCode(*address));
            const auto clone = pt::decodeConnectorClone(code);
            ASSERT_TRUE(clone);
            ASSERT_TRUE(runAwaitable(io, registry.putChainCreationCode(source_id, *address,
                pt::connectorCloneCode(clone->implementation, std::span<const std::uint8_t>(code).subspan(45)))));
            const auto implementation = publisher.connectorContract();
            ASSERT_TRUE(implementation);
            ASSERT_TRUE(runAwaitable(io, registry.putChainCreationCode(source_id, clone->implementation, implementation->creation_code)));
            if(record.connector().name() != "ArchiveTop")
                ASSERT_TRUE(runAwaitable(io, registry.addConnector(*address, record)));
            else
            {
                const auto prepared = runAwaitable(io, loader::prepareConnectorPublication(publisher, record, storage));
                ASSERT_TRUE(prepared);
                registry::EntitySource source;
                source.source_id = source_id;
                source.content_hash = prepared->content_hash;
                ASSERT_TRUE(runAwaitable(io, registry.addConnectorVersion(source, *address, record)));
            }
        }
        const auto original = generateParticles(io, publisher, author, publisher.getRunnerAddress(),
            publisher.getRegistryAddress(), "ArchiveTop", 8, {{0, 0, 0}});
        ASSERT_TRUE(original);
        const auto original_json = parse::parseToJson(*original, parse::use_json);
        ASSERT_TRUE(original_json);
        expected = original_json->dump();
        const auto response = runAwaitable(io, POST_simulate(makeExecuteRequest("ArchiveTop"), {}, {}, registry, publisher, cfg));
        ASSERT_EQ(response.getCode(), http::Code::OK) << response.getBody();
        EXPECT_EQ(response.getBody(), expected);
    }
    // The archive alone answers for the dependencies.
    ASSERT_TRUE(executeSqlScript(root / "registry.sqlite",
        "DELETE FROM connectors WHERE source_id='local';"
        "DELETE FROM format_members WHERE source_id='local';"
        "DELETE FROM transformations WHERE source_id='local';"
        "DELETE FROM conditions WHERE source_id='local';"));
    registry::Registry reopened(io, db);
    evm::EVM restarted(io, EVMC_SHANGHAI, solcPath(), ptPath());
    io.restart();
    io.run();
    const auto response = runAwaitable(io, POST_simulate(makeExecuteRequest("ArchiveTop"), {}, {}, reopened, restarted, cfg));
    ASSERT_EQ(response.getCode(), http::Code::OK) << response.getBody();
    EXPECT_EQ(response.getBody(), expected);
}

TEST_F(UnitTest, SQLiteRegistryStore_QueryHelpers_PrepareFailureReturnsSafeDefaults)
{
    const auto storage_path = makeTestPath("sqlite_prepare_failure");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    registry::SQLiteRegistryStore store(db_path.string());

    ASSERT_TRUE(executeSqlScript(
        db_path,
        "PRAGMA foreign_keys=OFF;"
        "DROP TABLE connectors;"
        "DROP TABLE transformations;"
        "DROP TABLE conditions;"
        "DROP TABLE format_members;"
        "DROP TABLE scalar_labels_by_format;"));

    const evmc::bytes32 format_hash{};
    const chain::Address author = makeAddressFromByte(0x64);

    EXPECT_FALSE(store.hasConnector("missing"));
    EXPECT_FALSE(store.getConnectorRecordHandle("missing").has_value());
    EXPECT_FALSE(store.getConnectorFormatHash("missing").has_value());

    EXPECT_EQ(store.getFormatConnectorNamesCount(format_hash), 0u);
    const auto format_page = store.getFormatConnectorNamesCursor(format_hash, std::nullopt, 16);
    EXPECT_TRUE(format_page.entries.empty());
    EXPECT_FALSE(format_page.has_more);
    EXPECT_FALSE(format_page.next_after.has_value());
    EXPECT_FALSE(store.getScalarLabelsByFormatHash(format_hash).has_value());

    EXPECT_FALSE(store.hasTransformation("missing"));
    EXPECT_FALSE(store.getTransformationRecordHandle("missing").has_value());

    EXPECT_FALSE(store.hasCondition("missing"));
    EXPECT_FALSE(store.getConditionRecordHandle("missing").has_value());

    const auto authored_connectors_page = store.getAuthoredConnectorsCursor(author, std::nullopt, 16);
    EXPECT_TRUE(authored_connectors_page.entries.empty());
    EXPECT_FALSE(authored_connectors_page.has_more);
    EXPECT_FALSE(authored_connectors_page.next_after.has_value());

    const auto authored_transformations_page = store.getAuthoredTransformationsCursor(author, std::nullopt, 16);
    EXPECT_TRUE(authored_transformations_page.entries.empty());
    EXPECT_FALSE(authored_transformations_page.has_more);
    EXPECT_FALSE(authored_transformations_page.next_after.has_value());

    const auto authored_conditions_page = store.getAuthoredConditionsCursor(author, std::nullopt, 16);
    EXPECT_TRUE(authored_conditions_page.entries.empty());
    EXPECT_FALSE(authored_conditions_page.has_more);
    EXPECT_FALSE(authored_conditions_page.next_after.has_value());
}

TEST_F(UnitTest, Loader_StartupImport_DbHitJsonIsNoopAndKeepsFile)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("startup_import_db_hit");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x71));
    const auto db_record = makeTransformationRecord("ImportedTx", author_hex, "return x;");
    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformation(makeAddressFromByte(0x72), db_record)));

    const auto contains_before = containsTransformation(io_context, evm_instance, "ImportedTx");
    ASSERT_TRUE(contains_before.has_value());
    EXPECT_FALSE(*contains_before);

    const auto json_record = makeTransformationRecord("ImportedTx", author_hex, "return x + 99;");
    const auto json_file_path = storage_path / "transformations" / "ImportedTx.json";
    ASSERT_TRUE(writeJsonRecord(json_file_path, json_record));

    const auto file_before = readTextFile(json_file_path);
    ASSERT_TRUE(file_before.has_value());

    const bool import_result = runAwaitable(
        io_context,
        loader::importJsonStorageToDatabase(evm_instance, registry, storage_path));
    EXPECT_TRUE(import_result);

    const auto file_after = readTextFile(json_file_path);
    ASSERT_TRUE(file_after.has_value());
    EXPECT_EQ(*file_after, *file_before);

    const auto persisted_record = runAwaitable(io_context, registry.getTransformationRecordHandle("ImportedTx"));
    ASSERT_TRUE(persisted_record.has_value());
    ASSERT_TRUE(*persisted_record);
    // The registry mirrors only chain-derivable state; sol_src lives solely in the (untouched) JSON file.
    EXPECT_TRUE((*persisted_record)->transformation().sol_src().empty());

    // Import now always deploys to EVM from JSON regardless of DB state; DB writes are handled
    // downstream by the event pipeline (RegistryProjector), not synchronously at import time.
    const auto contains_after = containsTransformation(io_context, evm_instance, "ImportedTx");
    ASSERT_TRUE(contains_after.has_value());
    EXPECT_TRUE(*contains_after);
}

TEST_F(UnitTest, Loader_StartupImport_DbMissImportsConnectorDependencyChain)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("startup_import_chain");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x81));

    const auto transformation_record = makeTransformationRecord("ImportTx", author_hex);
    const auto condition_record = makeConditionRecord("ImportCond", author_hex, "return true;");

    ConnectorRecord leaf_connector = makeConnectorRecord("ImportLeaf", author_hex);
    addConnectorDimension(leaf_connector, "", "ImportTx");

    ConnectorRecord root_connector = makeConnectorRecord("ImportRoot", author_hex);
    addConnectorDimension(root_connector, "ImportLeaf", "ImportTx");
    root_connector.mutable_connector()->set_condition_name("ImportCond");

    ASSERT_TRUE(writeJsonRecord(storage_path / "transformations" / "ImportTx.json", transformation_record));
    ASSERT_TRUE(writeJsonRecord(storage_path / "conditions" / "ImportCond.json", condition_record));
    ASSERT_TRUE(writeJsonRecord(storage_path / "connectors" / "ImportLeaf.json", leaf_connector));
    ASSERT_TRUE(writeJsonRecord(storage_path / "connectors" / "ImportRoot.json", root_connector));

    const bool import_result = runAwaitable(
        io_context,
        loader::importJsonStorageToDatabase(evm_instance, registry, storage_path));
    EXPECT_TRUE(import_result);

    // Registry DB population now happens downstream via the event pipeline (RegistryProjector);
    // importJsonStorageToDatabase only populates the local EVM. Verify EVM presence directly.
    const auto contains_tx = containsTransformation(io_context, evm_instance, "ImportTx");
    ASSERT_TRUE(contains_tx.has_value());
    EXPECT_TRUE(*contains_tx);

    const auto contains_cond = containsCondition(io_context, evm_instance, "ImportCond");
    ASSERT_TRUE(contains_cond.has_value());
    EXPECT_TRUE(*contains_cond);

    const auto contains_leaf = containsConnector(io_context, evm_instance, "ImportLeaf");
    ASSERT_TRUE(contains_leaf.has_value());
    EXPECT_TRUE(*contains_leaf);

    const auto contains_root = containsConnector(io_context, evm_instance, "ImportRoot");
    ASSERT_TRUE(contains_root.has_value());
    EXPECT_TRUE(*contains_root);
}

TEST_F(UnitTest, Loader_StartupImport_UnresolvedDependencySkipsAndDoesNotInsertObject)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("startup_import_missing_dependency");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x91));
    ConnectorRecord broken_connector = makeConnectorRecord("ImportBroken", author_hex);
    addConnectorDimension(broken_connector, "", "MissingImportTx");
    ASSERT_TRUE(writeJsonRecord(storage_path / "connectors" / "ImportBroken.json", broken_connector));

    const bool import_result = runAwaitable(
        io_context,
        loader::importJsonStorageToDatabase(evm_instance, registry, storage_path));
    EXPECT_FALSE(import_result);

    const auto connector_handle = runAwaitable(io_context, registry.getConnectorRecordHandle("ImportBroken"));
    EXPECT_FALSE(connector_handle.has_value());

    const auto contains_connector = containsConnector(io_context, evm_instance, "ImportBroken");
    ASSERT_TRUE(contains_connector.has_value());
    EXPECT_FALSE(*contains_connector);
}

TEST_F(UnitTest, Loader_StartupImport_DbCycleDependencyReturnsErrorWithoutCrash)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto storage_path = makeTestPath("startup_import_db_cycle_dependency");
    PathScope storage_scope(storage_path);
    ASSERT_TRUE(prepareStorageLayout(storage_path));
    const auto db_path = storage_path / "registry.sqlite";

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xA1));

    ConnectorRecord cycle_a = makeConnectorRecord("ImportCycleA", author_hex);
    addConnectorDimension(cycle_a, "ImportCycleB", "");

    ConnectorRecord cycle_b = makeConnectorRecord("ImportCycleB", author_hex);
    addConnectorDimension(cycle_b, "ImportCycleA", "");

    {
        registry::SQLiteRegistryStore store(db_path.string());
        const evmc::bytes32 zero_format_hash{};
        const std::vector<registry::ScalarLabel> empty_labels;
        ASSERT_TRUE(store.addConnector(makeAddressFromByte(0xA2), cycle_a, zero_format_hash, empty_labels));
        ASSERT_TRUE(store.addConnector(makeAddressFromByte(0xA3), cycle_b, zero_format_hash, empty_labels));
    }

    ConnectorRecord root_connector = makeConnectorRecord("ImportUsesCycle", author_hex);
    addConnectorDimension(root_connector, "ImportCycleA", "");
    ASSERT_TRUE(writeJsonRecord(storage_path / "connectors" / "ImportUsesCycle.json", root_connector));

    asio::io_context io_context;
    registry::Registry registry(io_context, db_path.string());
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const bool import_result = runAwaitable(
        io_context,
        loader::importJsonStorageToDatabase(evm_instance, registry, storage_path));
    EXPECT_FALSE(import_result);

    const auto imported_handle = runAwaitable(io_context, registry.getConnectorRecordHandle("ImportUsesCycle"));
    EXPECT_FALSE(imported_handle.has_value());

    const auto contains_imported = containsConnector(io_context, evm_instance, "ImportUsesCycle");
    ASSERT_TRUE(contains_imported.has_value());
    EXPECT_FALSE(*contains_imported);
}
