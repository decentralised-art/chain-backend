#include "loader.hpp"

#include "utils.hpp"
#include "file.hpp"
#include "storage_admission.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <string_view>
#include <type_traits>

namespace dcn::loader
{
    namespace
    {
        const std::array<std::string, 3> PT_STORAGE_ENTITY_DIRS{
            "connectors",
            "transformations",
            "conditions"
        };

        struct JsonImportContext
        {
            absl::flat_hash_map<std::string, TransformationRecord> transformations;
            absl::flat_hash_map<std::string, ConditionRecord> conditions;
            absl::flat_hash_map<std::string, ConnectorRecord> connectors;

            absl::flat_hash_set<std::string> imported_transformations;
            absl::flat_hash_set<std::string> importing_transformations;

            absl::flat_hash_set<std::string> imported_conditions;
            absl::flat_hash_set<std::string> importing_conditions;

            absl::flat_hash_set<std::string> imported_connectors;
            absl::flat_hash_set<std::string> importing_connectors;

            std::vector<std::string> connector_import_stack;
        };

        struct ConnectorEnsureContext
        {
            absl::flat_hash_set<std::string> done;
            absl::flat_hash_set<std::string> visiting;

            std::vector<std::string> connector_deploy_stack;

            // The first reason a chain entity could not be deployed.
            std::string failure;
        };

        // A creation admitted to local storage: its lease, and the definition it saves,
        // serialized once for admission, the artifact and the saved file.
        struct AdmittedCreation
        {
            std::unique_ptr<StorageAdmission::Lease> lease;
            std::string definition;
        };

        struct StackPushGuard
        {
            explicit StackPushGuard(std::vector<std::string> & stack, const std::string & value)
                : stack_ref(stack)
            {
                stack_ref.push_back(value);
            }

            ~StackPushGuard()
            {
                if(!stack_ref.empty())
                {
                    stack_ref.pop_back();
                }
            }

            StackPushGuard(const StackPushGuard &) = delete;
            StackPushGuard & operator=(const StackPushGuard &) = delete;

            std::vector<std::string> & stack_ref;
        };

        constexpr std::size_t MAX_CONNECTOR_IMPORT_DEPTH = 4096;

        static std::string formatDependencyStack(const std::vector<std::string> & stack)
        {
            if(stack.empty())
            {
                return "<empty>";
            }

            std::ostringstream oss;
            for(std::size_t i = 0; i < stack.size(); ++i)
            {
                if(i != 0)
                {
                    oss << " -> ";
                }
                oss << stack[i];
            }

            return oss.str();
        }

        static std::vector<std::uint8_t> makeSingleStringCallInput(
            const std::string_view signature,
            const std::string & value)
        {
            std::vector<std::uint8_t> input_data;
            const auto selector = chain::constructSelector(std::string(signature));
            input_data.insert(input_data.end(), selector.begin(), selector.end());

            std::vector<std::uint8_t> offset(32, 0);
            offset[31] = 0x20;
            input_data.insert(input_data.end(), offset.begin(), offset.end());

            const auto encoded_value = evm::encodeAsArg(value);
            input_data.insert(input_data.end(), encoded_value.begin(), encoded_value.end());
            return input_data;
        }

        static std::optional<bool> parseBoolWord(const std::vector<std::uint8_t> & output)
        {
            if(output.size() < 32)
            {
                return std::nullopt;
            }

            return output.back() != 0;
        }

        static asio::awaitable<std::optional<bool>> containsRegistryEntry(
            evm::EVM & evm,
            const std::string_view signature,
            const std::string & name)
        {
            auto input_data = makeSingleStringCallInput(signature, name);
            co_await evm.setGas(evm.getRegistryAddress(), evm::DEFAULT_GAS_LIMIT);
            const auto exec_result = co_await evm.execute(
                evm.getRegistryAddress(),
                evm.getRegistryAddress(),
                std::move(input_data),
                evm::DEFAULT_GAS_LIMIT,
                0);
            if(!exec_result)
            {
                spdlog::error(
                    "Failed to call registry contains method '{}' for '{}': {}",
                    signature,
                    name,
                    static_cast<int>(exec_result.error().kind));
                co_return std::nullopt;
            }

            const auto parsed = parseBoolWord(exec_result.value());
            if(!parsed.has_value())
            {
                spdlog::error(
                    "Failed to parse contains result '{}' for '{}': invalid ABI output size={}",
                    signature,
                    name,
                    exec_result.value().size());
                co_return std::nullopt;
            }

            co_return parsed;
        }

        std::string ptSourceRevisionImpl(const std::filesystem::path & pt_path)
        {
            const auto contracts = pt_path / "contracts";
            std::error_code ec;
            std::vector<std::filesystem::path> files;
            for(std::filesystem::recursive_directory_iterator it(contracts, ec), end; it != end && !ec; it.increment(ec))
            {
                std::error_code type_ec;
                if(it->is_regular_file(type_ec) && !type_ec && it->path().extension() == ".sol")
                {
                    files.push_back(it->path());
                }
            }
            if(ec) return {};
            std::ranges::sort(files);

            std::string source;
            for(const auto & path : files)
            {
                const auto relative = std::filesystem::relative(path, contracts, ec);
                if(ec) return {};
                std::ifstream input(path, std::ios::binary);
                if(!input) return {};
                source += relative.generic_string();
                source.push_back('\0');
                source.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
                source.push_back('\0');
            }
            return source.empty() ? std::string{} : chain::bytes32ToHex(chain::keccakString(source));
        }

        // The paths of every `import "path";` directive. A plain scan: the source carries user
        // code, and std::regex recurses per character.
        static std::vector<std::string> solidityImports(const std::string_view source)
        {
            constexpr std::string_view keyword = "import";
            constexpr std::string_view whitespace = " \t\n\v\f\r";
            constexpr std::string_view quotes = "\"'";
            constexpr auto npos = std::string_view::npos;

            std::vector<std::string> imports;
            for(std::size_t pos = source.find(keyword); pos != npos; pos = source.find(keyword, pos))
            {
                pos += keyword.size();
                const std::size_t open = source.find_first_not_of(whitespace, pos);
                if(open == pos || open == npos || quotes.find(source[open]) == npos) continue;

                const std::size_t close = source.find_first_of(quotes, open + 1);
                if(close == npos || close == open + 1) continue;

                const std::size_t semicolon = source.find_first_not_of(whitespace, close + 1);
                if(semicolon == npos || source[semicolon] != ';') continue;

                imports.emplace_back(source.substr(open + 1, close - open - 1));
                pos = semicolon + 1;
            }
            std::ranges::sort(imports);
            imports.erase(std::ranges::unique(imports).begin(), imports.end());
            return imports;
        }
    }

    asio::awaitable<bool> ensureTransformationImported(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        JsonImportContext & context);
    asio::awaitable<bool> ensureConditionImported(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        JsonImportContext & context);
    asio::awaitable<bool> ensureConnectorImported(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        JsonImportContext & context);
    asio::awaitable<bool> ensureConnectorDeployedImpl(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        ConnectorEnsureContext & context);
    static asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> deployConnectorWithContext(
        evm::EVM & evm,
        registry::Registry & registry,
        ConnectorRecord connector_record,
        const std::filesystem::path & storage_path,
        std::optional<AdmittedCreation> creation,
        ConnectorEnsureContext & ensure_context);

    // A connector is compiled and registered against the local EVM's registry, so each
    // dependency's content hash is read from there: it names the exact content the
    // connector was built against, and it exists as soon as the dependency is deployed,
    // before any event about it has been projected.
    static asio::awaitable<std::expected<std::vector<pt::ArtifactDependency>, pt::PTDeployError>>
    collectConnectorDependencies(
        evm::EVM & evm,
        const Connector & connector)
    {
        std::set<std::pair<pt::EntityKind, std::string>> names;
        for(const auto & dimension : connector.dimensions())
        {
            for(const auto & transformation : dimension.transformations())
            {
                if(!transformation.name().empty())
                {
                    names.emplace(pt::EntityKind::TRANSFORMATION, transformation.name());
                }
            }
            if(!dimension.composite().empty())
            {
                names.emplace(pt::EntityKind::CONNECTOR, dimension.composite());
            }
            for(const auto & [_, binding] : dimension.bindings())
            {
                if(!binding.empty()) names.emplace(pt::EntityKind::CONNECTOR, binding);
            }
        }
        if(!connector.condition_name().empty())
        {
            names.emplace(pt::EntityKind::CONDITION, connector.condition_name());
        }

        std::vector<pt::ArtifactDependency> dependencies;
        dependencies.reserve(names.size());
        for(const auto & [kind, name] : names)
        {
            std::vector<std::uint8_t> call = chain::constructSelector("getEntityContentHash(uint8,string)");
            const std::vector<std::uint8_t> key = pt::abi::encodeTuple({
                pt::abi::uintComponent(static_cast<std::uint64_t>(kind)),
                pt::abi::stringComponent(name)});
            call.insert(call.end(), key.begin(), key.end());

            co_await evm.setGas(evm.getRegistryAddress(), evm::DEFAULT_GAS_LIMIT);
            const auto output = co_await evm.execute(
                evm.getRegistryAddress(), evm.getRegistryAddress(), std::move(call), evm::DEFAULT_GAS_LIMIT, 0);
            if(!output || output->size() != 32)
            {
                spdlog::error("Cannot bundle connector '{}': reading dependency '{}' failed", connector.name(), name);
                co_return std::unexpected(pt::PTDeployError{});
            }

            evmc::bytes32 content_hash{};
            std::ranges::copy(*output, content_hash.bytes);
            if(content_hash == evmc::bytes32{})
            {
                spdlog::error("Cannot bundle connector '{}': dependency '{}' is not registered", connector.name(), name);
                co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::INVALID_INPUT});
            }
            dependencies.push_back({.kind = kind, .name = name, .content_hash = chain::bytes32ToHex(content_hash)});
        }
        co_return dependencies;
    }

    // Loads the retained local definition of an entity created on this server.
    template<class T>
    static std::optional<T> _loadSingleJSONRecord(const std::filesystem::path & file_path)
    {
        std::error_code ec;
        if(!std::filesystem::exists(file_path, ec) || ec)
        {
            return std::nullopt;
        }

        std::ifstream file(file_path);
        if(!file.is_open())
        {
            spdlog::error("Failed to open JSON record file: {}", file_path.string());
            return std::nullopt;
        }

        std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        file.close();

        auto loaded_result = parse::parseFromJson<T>(json, parse::use_protobuf);
        if(!loaded_result)
        {
            spdlog::error("Failed to parse JSON record file: {}", file_path.string());
            return std::nullopt;
        }

        return std::move(*loaded_result);
    }

    // The definition of a local connector: its retained JSON, or its registry record.
    static asio::awaitable<std::optional<ConnectorRecord>> _loadLocalConnector(
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path)
    {
        if(!pt::isValidEntityName(name)) co_return std::nullopt;
        if(auto stored = _loadSingleJSONRecord<ConnectorRecord>(storage_path / "connectors" / (name + ".json")))
        {
            co_return stored;
        }

        const auto handle = co_await registry.getConnectorRecordHandle(name);
        if(!handle || !*handle) co_return std::nullopt;
        co_return ConnectorRecord(**handle);
    }

    template<class T>
    static absl::flat_hash_map<std::string, T> _loadJSONRecords(std::filesystem::path dir)
    {
        absl::flat_hash_map<std::string, T> loaded_data;
        parse::Result<T> loaded_result;

        std::size_t json_files_seen = 0;
        std::size_t loaded_records = 0;
        std::size_t open_failures = 0;
        std::size_t parse_failures = 0;
        
        bool success = true;

        try {
            for (const auto& entry : std::filesystem::directory_iterator(dir)) 
            {
                if(!entry.is_regular_file() || entry.path().extension() != ".json")
                {
                    continue;
                }

                ++json_files_seen;
                
                spdlog::debug("JSON import scanning file '{}'", entry.path().string());

                std::ifstream file(entry.path());

                if(!file.is_open())
                {
                    spdlog::error(std::format("Failed to open file: {}", entry.path().string()));
                    ++open_failures;
                    continue;
                }

                std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
                file.close();

                loaded_result = parse::parseFromJson<T>(json, parse::use_protobuf);
                if(!loaded_result)
                {
                    spdlog::error(std::format("Failed to parse JSON: {}", json));
                    ++parse_failures;
                    continue;
                }

                loaded_data.try_emplace(entry.path().stem().string(), std::move(*loaded_result));
                ++loaded_records;
            }
        } 
        catch (const std::filesystem::filesystem_error& e) 
        {
            spdlog::error(std::format("Filesystem error: {}", e.what()));
            success = false;
        } 
        catch (const std::exception& e) 
        {
            spdlog::error(std::format("Exception: {}", e.what()));
            success = false;
        }

        if(!success)
        {
            return {};
        }

        spdlog::debug(
            "JSON import scan finished for '{}': files={}, loaded={}, open_failures={}, parse_failures={}",
            dir.string(),
            json_files_seen,
            loaded_records,
            open_failures,
            parse_failures);

        return loaded_data;
    }

    std::string ptSourceRevision(const std::filesystem::path & pt_path)
    {
        return ptSourceRevisionImpl(pt_path);
    }

    void clearStorageScratch(const std::filesystem::path & storage_path)
    {
        // Scratch left behind is harmless: the inventory skips build directories and the
        // loaders read only `.json`, so a failure is reported and the rest is still cleared.
        // An hour is far longer than any compile (evm::SOLC_TIMEOUT) or staged write lasts, so
        // a process starting on storage another one is using never removes its work.
        const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
        const auto clear = [cutoff](const std::filesystem::path & dir, const auto & is_scratch)
        {
            std::error_code error;
            for(auto it = std::filesystem::directory_iterator(dir, error);
                !error && it != std::filesystem::directory_iterator(); it.increment(error))
            {
                if(!is_scratch(it->path())) continue;
                std::error_code time_error;
                const auto written = it->last_write_time(time_error);
                if(time_error || written > cutoff) continue;
                std::error_code remove_error;
                std::filesystem::remove_all(it->path(), remove_error);
                if(remove_error)
                    spdlog::warn("Cannot remove scratch '{}': {}", it->path().string(), remove_error.message());
            }
            if(error && error != std::errc::no_such_file_or_directory)
                spdlog::warn("Cannot clear scratch in '{}': {}", dir.string(), error.message());
        };
        for(const std::string & entity_dir : PT_STORAGE_ENTITY_DIRS)
        {
            // Nothing reads compiler output after compileSource returns, so everything under a
            // build directory is scratch, including directories left by an interrupted compile.
            // A staged definition is only ever committed by the operation that staged it.
            clear(storage_path / entity_dir / "build", [](const std::filesystem::path &) { return true; });
            clear(storage_path / entity_dir, [](const std::filesystem::path & path) { return path.extension() == ".tmp"; });
        }
    }

    // keccak256 over the PT (and library) sources a compilation read, by stable source
    // unit name and content hash, excluding the entity's own generated unit. Identifies
    // exactly the protocol code an artifact was built against, so an unrelated PT change
    // does not change it.
    static std::string _sourcesRevision(
        const std::map<std::string, std::string> & sources,
        const std::string & own_unit)
    {
        std::string preimage;
        for(const auto & [unit, content_hash] : sources)
        {
            if(unit == own_unit) continue;
            preimage += unit;
            preimage.push_back('\0');
            preimage += content_hash;
            preimage.push_back('\0');
        }
        return chain::bytes32ToHex(chain::keccakString(preimage));
    }

    // Compiles the entity, builds its artifact bundle and binds both into a publication.
    // Shared by local simulation deployment and remote publication so an entity is
    // registered the same way on the local EVM and on a real chain; `ctor_prefix_args`
    // and the registry the publication is bound to are the only differences.
    // `definition_json` is `object` already serialized, when the caller has it.
    template<class T, class InternalGetter, class SolidityCodeCtor>
    static asio::awaitable<std::expected<PreparedPublication, pt::PTDeployError>> _preparePublication(
        evm::EVM & evm,
        T object,
        InternalGetter getter,
        const std::filesystem::path out_dir,
        SolidityCodeCtor solidity_code_ctor,
        pt::EntityKind entity_kind,
        std::vector<std::uint8_t> ctor_prefix_args,
        std::optional<pt::ConnectorRegistration> registration,
        std::vector<pt::ArtifactDependency> dependencies,
        std::string_view definition_json = {}
    )
    {
        using Internal_t = std::invoke_result_t<InternalGetter, T>;
        const Internal_t & internal = std::invoke(getter, object);
        const std::string name = internal.name();
        spdlog::debug("_preparePublication '{}'", name);

        // The name becomes a Solidity contract identifier and a file name.
        if(!pt::isValidEntityName(name))
        {
            spdlog::error("Entity name '{}' is not a valid identifier", name);
            co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::INVALID_INPUT});
        }

        const auto address_result = evmc::from_hex<chain::Address>(object.owner());
        if(!address_result)
        {
            spdlog::error("Failed to parse address");
            co_return std::unexpected(pt::PTDeployError{pt::PTDeployError::Kind::INVALID_INPUT});
        }

        // Generated source is part of the bundle whose hash the publication carries.
        using SolidityCodeResult_t = std::decay_t<std::invoke_result_t<SolidityCodeCtor, Internal_t>>;
        const auto solidity_code_result = std::invoke(std::forward<SolidityCodeCtor>(solidity_code_ctor), internal);

        std::string solidity_code;
        // Where a user-written function body sits in the code, for transformations and conditions.
        std::optional<pt::EntitySolidity> user_code;
        if constexpr(std::is_same_v<SolidityCodeResult_t, parse::Result<std::string>>
                     || std::is_same_v<SolidityCodeResult_t, parse::Result<pt::EntitySolidity>>)
        {
            if(!solidity_code_result)
            {
                spdlog::error(
                    "Failed to construct Solidity code for `{}`: parse error kind={} ({})",
                    name,
                    static_cast<int>(solidity_code_result.error().kind),
                    solidity_code_result.error().message);
                co_return std::unexpected(pt::PTDeployError{
                    .kind = pt::PTDeployError::Kind::INVALID_INPUT,
                    .message = solidity_code_result.error().message});
            }

            if constexpr(std::is_same_v<SolidityCodeResult_t, parse::Result<pt::EntitySolidity>>)
            {
                user_code = *solidity_code_result;
                solidity_code = user_code->code;
            }
            else
            {
                solidity_code = *solidity_code_result;
            }
        }
        else if constexpr(std::is_same_v<SolidityCodeResult_t, std::string>)
        {
            solidity_code = solidity_code_result;
        }
        else
        {
            static_assert(utils::always_false<SolidityCodeResult_t>, "Unsupported Solidity code constructor return type");
        }

        if(solidity_code.empty())
        {
            spdlog::error("Failed to construct Solidity code for `{}`: empty source", name);
            co_return std::unexpected(pt::PTDeployError{pt::PTDeployError::Kind::INVALID_INPUT});
        }

        const std::string unit_name = name + ".sol";
        const auto compiled = co_await evm.compileSource(
            unit_name, solidity_code, name, out_dir / "build", user_code.has_value());
        if(!compiled)
        {
            spdlog::error("Failed to compile `{}`: {}", name, compiled.error().message);
            co_return std::unexpected(compiled.error().kind == evm::CompileError::Kind::REJECTED
                ? pt::PTDeployError{.kind = pt::PTDeployError::Kind::INVALID_INPUT}
                : pt::PTDeployError{});
        }

        // Nothing is deployed from a contract whose user code reaches outside its function body
        // or reads an argument past its args_count.
        if(user_code)
        {
            const auto checked = pt::checkEntityContract(entity_kind, name, *user_code, compiled->ast);
            if(!checked)
            {
                spdlog::warn("Refused {} `{}` of {}: {}", pt::entityKindName(entity_kind), name, object.owner(), checked.error().message);
                co_return std::unexpected(checked.error());
            }
        }

        pt::Publication publication;
        publication.kind = entity_kind;
        publication.name = name;
        publication.owner = *address_result;
        publication.metadata_hash = pt::computeMetadataHash(entity_kind, name);
        publication.deadline = std::numeric_limits<std::uint64_t>::max();
        if(registration)
        {
            publication.registration_hash = pt::computeRegistrationHash(*registration);
        }

        std::string serialized;
        if(definition_json.empty())
        {
            auto serialization = parse::parseToJson(object, parse::use_protobuf);
            if(!serialization)
            {
                spdlog::error("Failed to serialize artifact definition for `{}`", name);
                co_return std::unexpected(pt::PTDeployError{});
            }
            serialized = std::move(*serialization);
            definition_json = serialized;
        }

        nlohmann::json definition;
        try
        {
            definition = nlohmann::json::parse(definition_json);
        }
        catch(const std::exception & error)
        {
            spdlog::error("Failed to canonicalize artifact definition for `{}`: {}", name, error.what());
            co_return std::unexpected(pt::PTDeployError{});
        }

        std::string source_fragment;
        if constexpr(requires { internal.sol_src(); }) source_fragment = internal.sol_src();

        const evm::CompilerSettings & settings = evm::SOLC_SETTINGS;
        const auto bundle_bytes = pt::encodeArtifactBundle(pt::ArtifactBundle{
            .kind = entity_kind,
            .name = name,
            .definition = std::move(definition),
            .sol_src = std::move(source_fragment),
            .generated_solidity = solidity_code,
            .pt_revision = _sourcesRevision(compiled->sources, unit_name),
            .solc_version = evm.solcVersion(),
            .evm_version = std::string(settings.evm_version),
            .optimizer = settings.optimizer,
            .optimizer_runs = settings.optimizer_runs,
            .via_ir = settings.via_ir,
            .imports = solidityImports(solidity_code),
            .creation_code_hash = chain::bytes32ToHex(
                chain::keccakBytes(compiled->creation_code.data(), compiled->creation_code.size())),
            .runtime_code_hash = chain::bytes32ToHex(
                chain::keccakBytes(compiled->runtime_code.data(), compiled->runtime_code.size())),
            .metadata_hash = chain::bytes32ToHex(publication.metadata_hash),
            .dependencies = dependencies});
        if(!bundle_bytes)
        {
            spdlog::error("Failed to build artifact bundle for `{}`: {}", name, bundle_bytes.error());
            co_return std::unexpected(pt::PTDeployError{});
        }

        // The content hash is the protocol's commitment to the bundle; the bundle itself is
        // not kept.
        publication.content_hash = pt::computeContentHash(*bundle_bytes);
        const std::string content_hash = chain::bytes32ToHex(publication.content_hash);

        // Publication is one transaction: the registry deploys with CREATE2, validates the
        // deployed runtime against these hashes, then registers and emits the event.
        std::vector<std::uint8_t> creation_code = compiled->creation_code;
        creation_code.insert(creation_code.end(), ctor_prefix_args.begin(), ctor_prefix_args.end());
        creation_code.insert(
            creation_code.end(), publication.content_hash.bytes, publication.content_hash.bytes + 32);
        creation_code.insert(
            creation_code.end(), publication.metadata_hash.bytes, publication.metadata_hash.bytes + 32);

        publication.creation_code_hash = chain::keccakBytes(creation_code.data(), creation_code.size());
        publication.runtime_code_hash =
            chain::keccakBytes(compiled->runtime_code.data(), compiled->runtime_code.size());

        co_return PreparedPublication{
            .publication = std::move(publication),
            .creation_code = std::move(creation_code),
            .runtime_code = compiled->runtime_code,
            .artifact_bytes = *bundle_bytes,
            .content_hash = content_hash,
            .registration = std::move(registration),
            .dependencies = std::move(dependencies)
        };
    }

    // Calldata registering `prepared` with an empty owner signature: the sender is the owner.
    static std::vector<std::uint8_t> _encodePublishCall(const PreparedPublication & prepared)
    {
        switch(prepared.publication.kind)
        {
        case pt::EntityKind::CONNECTOR:
            return pt::encodePublishConnectorCall(
                prepared.creation_code, prepared.publication, *prepared.registration, {});
        case pt::EntityKind::TRANSFORMATION:
            return pt::encodePublishTransformationCall(prepared.creation_code, prepared.publication, {});
        case pt::EntityKind::CONDITION:
            return pt::encodePublishConditionCall(prepared.creation_code, prepared.publication, {});
        }
        return {};
    }

    // Registers `prepared` with the in-process EVM's registry and returns the entity's
    // address. The owner sends the publication itself, so the registry accepts an empty
    // owner signature; the nonce is the local registry's.
    static asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> _publishLocally(
        evm::EVM & evm,
        PreparedPublication & prepared)
    {
        pt::Publication & publication = prepared.publication;
        const chain::Address address = publication.owner;
        const std::string name = publication.name;

        co_await evm.addAccount(address, evm::DEFAULT_GAS_LIMIT);
        co_await evm.setGas(address, evm::DEFAULT_GAS_LIMIT);

        const auto nonce_result = co_await evm.execute(
            address,
            evm.getRegistryAddress(),
            pt::encodePublicationNonceCall(address),
            evm::DEFAULT_GAS_LIMIT,
            0);
        const auto nonce = nonce_result ? chain::readUint64Word(*nonce_result) : std::nullopt;
        if(!nonce)
        {
            spdlog::error("Failed to read publication nonce for `{}`", name);
            co_return std::unexpected(pt::PTDeployError{});
        }
        publication.nonce = *nonce;

        const auto publish_result = co_await evm.execute(
            address,
            evm.getRegistryAddress(),
            _encodePublishCall(prepared),
            evm::DEFAULT_GAS_LIMIT,
            0);

        if(!publish_result)
        {
            const auto & error = publish_result.error();
            spdlog::error("Failed to publish object `{}`: {}", name, std::format("{}", error.kind));

            const auto pt_error = parse::decodeBytes<pt::PTDeployError>(error.result_bytes);
            if(!pt_error)
            {
                std::string output_hex = "<empty>";
                if(!error.result_bytes.empty())
                {
                    output_hex = evmc::hex(evmc::bytes_view{error.result_bytes.data(), error.result_bytes.size()});
                }

                spdlog::error(std::format(
                    "Failed to parse PTDeployError: {} ({}) output={}",
                    static_cast<int>(pt_error.error().kind),
                    pt_error.error().message,
                    output_hex));
                co_return std::unexpected(pt::PTDeployError{});
            }

            co_return std::unexpected(pt_error.value());
        }

        const auto object_address_res = chain::readAddressWord(*publish_result);
        if(!object_address_res)
        {
            spdlog::error("Failed to parse published address for `{}`", name);
            co_return std::unexpected(pt::PTDeployError{pt::PTDeployError::Kind::INVALID_INPUT});
        }

        spdlog::info("Object address '{}': {}", name, evmc::hex(*object_address_res));
        co_return *object_address_res;
    }

    template<class Record>
    static std::expected<AdmittedCreation, pt::PTDeployError> _admitCreation(
        const Record & record, const std::filesystem::path & root, const std::string & client)
    {
        auto definition = parse::parseToJson(record, parse::use_protobuf);
        if(!definition) return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::INVALID_INPUT});
        auto lease = localStorageAdmission().acquire(root, record.owner(), client, definition->size());
        if(!lease) return std::unexpected(lease.error());
        return AdmittedCreation{.lease = std::move(*lease), .definition = std::move(*definition)};
    }

    // Deploys through the registry factory on the in-process EVM. With `creation` the
    // definition is saved; without it the entity is rebuilt from one already stored.
    template<class T, class InternalGetter, class SolidityCodeCtor>
    static asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> _deployObjectLocally(
        evm::EVM & evm,
        registry::Registry & registry,
        T object,
        InternalGetter getter,
        const std::filesystem::path out_dir,
        SolidityCodeCtor solidity_code_ctor,
        pt::EntityKind entity_kind,
        std::vector<std::uint8_t> ctor_prefix_args,
        std::optional<pt::ConnectorRegistration> registration,
        std::vector<pt::ArtifactDependency> dependencies,
        std::optional<AdmittedCreation> creation = std::nullopt
    )
    {
        auto prepared = co_await _preparePublication(
            evm,
            object,
            getter,
            out_dir,
            std::forward<SolidityCodeCtor>(solidity_code_ctor),
            entity_kind,
            std::move(ctor_prefix_args),
            std::move(registration),
            std::move(dependencies),
            creation ? std::string_view(creation->definition) : std::string_view{});
        if(!prepared)
        {
            // A stored definition the checks refuse fails every rebuild the same way: name the
            // file to fix.
            const auto kind = prepared.error().kind;
            if(!creation && (kind == pt::PTDeployError::Kind::INVALID_INPUT || kind == pt::PTDeployError::Kind::CODE_OUTSIDE_BODY))
            {
                spdlog::error("Stored definition '{}' is refused: {}: {}; fix or remove it",
                    (out_dir / (std::invoke(getter, object).name() + ".json")).string(),
                    std::format("{}", kind), prepared.error().message);
            }
            co_return std::unexpected(prepared.error());
        }

        const std::string name = prepared->publication.name;

        // The runtime code of a transformation or condition is kept with the registry, as
        // for chain entities. It is stored by its hash before the publication, so the
        // entity is never registered without it.
        if(entity_kind != pt::EntityKind::CONNECTOR
           && !co_await registry.putRuntimeCode(
               chain::bytes32ToHex(prepared->publication.runtime_code_hash), prepared->runtime_code))
        {
            spdlog::error("Failed to store the runtime code of `{}`", name);
            co_return std::unexpected(pt::PTDeployError{});
        }

        // The definition is staged durably before publication, so a failed write leaves
        // nothing registered, and it replaces the stored file only once publication succeeds,
        // so a refused publication never touches the definition already saved under the name.
        const std::filesystem::path definition_path = out_dir / (name + ".json");
        std::optional<std::filesystem::path> staged;
        if(creation)
        {
            auto staging = file::stageFileDurably(definition_path, creation->definition);
            if(!staging)
            {
                spdlog::error("Cannot save local entity '{}': {}", name, staging.error());
                co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::DEFINITION_NOT_SAVED});
            }
            staged = std::move(*staging);
        }

        const auto published = co_await _publishLocally(evm, *prepared);
        if(!published)
        {
            if(staged)
            {
                std::error_code remove_error;
                std::filesystem::remove(*staged, remove_error);
            }
            co_return std::unexpected(published.error());
        }

        if(staged)
        {
            // Only the rename is left, and it needs no new space. Should it still fail, the
            // entity stays registered on the local EVM until restart and the caller is told
            // that its definition was not saved, a server fault a retry cannot repair.
            const auto committed = file::commitStagedFile(*staged, definition_path);
            if(!committed)
            {
                spdlog::error("Local entity '{}' is registered but its definition was not saved: {}", name, committed.error());
                co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::DEFINITION_NOT_SAVED});
            }
            creation->lease->record(definition_path);
        }

        spdlog::debug("Object '{}' added", name);
        co_return *published;
    }


    // Keeps the first reason a chain entity could not be deployed: the deepest dependency
    // fails first, and it is the one to fix.
    static void _noteFailure(std::string * failure, std::string reason)
    {
        spdlog::error("{}", reason);
        if(failure && failure->empty()) *failure = std::move(reason);
    }

    // Deploys the chain entity at `location` on the in-process EVM by running the creation
    // code the chain deployed it from, so it starts from exactly the constructor state the
    // chain has. A connector's registry constructor argument is pointed at the local
    // registry, where its dependencies are deployed the same way. The local registry checks
    // the result against the entity's registry event as the chain registry did.
    static asio::awaitable<std::expected<chain::Address, std::string>> _replayChainEntity(
        evm::EVM & evm,
        registry::Registry & registry,
        const pt::EntityKind kind,
        const std::string & name,
        const registry::EntityLocation & location,
        const std::string & owner,
        std::optional<pt::ConnectorRegistration> registration = std::nullopt)
    {
        const registry::EntitySource & source = location.source;
        const std::string label = std::format("{} '{}'", pt::entityKindName(kind), name);

        auto creation_code = co_await registry.getChainCreationCode(source.source_id, location.address);
        if(!creation_code)
        {
            co_return std::unexpected(source.log_index < 0
                ? std::format("{} was read from registry state and its publication could not be located, "
                    "so its constructor state cannot be reproduced", label)
                : std::format("{}: its creation code could not be recovered from its publication transaction "
                    "(a relay that builds the call on chain), so its constructor state cannot be reproduced", label));
        }

        const auto owner_address = evmc::from_hex<chain::Address>(owner);
        const auto content_hash = evmc::from_hex<evmc::bytes32>(source.content_hash);
        const auto metadata_hash = evmc::from_hex<evmc::bytes32>(source.metadata_hash);
        const auto runtime_code_hash = evmc::from_hex<evmc::bytes32>(source.runtime_code_hash);
        if(!owner_address || !content_hash || !metadata_hash || !runtime_code_hash)
        {
            co_return std::unexpected(std::format("{}: its registry record is malformed", label));
        }

        if(kind == pt::EntityKind::CONNECTOR)
        {
            // A PT connector's constructor arguments end with its registry, content hash and
            // metadata hash words.
            constexpr std::size_t TRAILING_ARGUMENT_BYTES = 3 * 32;
            const auto chain_registry = evmc::from_hex<chain::Address>(source.registry_address);
            const auto registry_word = creation_code->size() >= TRAILING_ARGUMENT_BYTES
                ? creation_code->end() - TRAILING_ARGUMENT_BYTES
                : creation_code->end();
            const std::vector<std::uint8_t> chain_registry_word =
                chain_registry ? evm::encodeAsArg(*chain_registry) : std::vector<std::uint8_t>{};
            if(!registration || registry_word == creation_code->end() || chain_registry_word.empty()
               || !std::equal(chain_registry_word.begin(), chain_registry_word.end(), registry_word))
            {
                co_return std::unexpected(std::format(
                    "{} does not take its registry as a PT connector constructor does", label));
            }
            std::ranges::copy(evm::encodeAsArg(evm.getRegistryAddress()), registry_word);
        }

        PreparedPublication prepared{
            .publication = pt::Publication{
                .kind = kind,
                .name = name,
                .owner = *owner_address,
                .content_hash = *content_hash,
                .metadata_hash = *metadata_hash,
                .creation_code_hash = chain::keccakBytes(*creation_code),
                .runtime_code_hash = *runtime_code_hash,
                .registration_hash = registration ? pt::computeRegistrationHash(*registration) : evmc::bytes32{},
                .deadline = std::numeric_limits<std::uint64_t>::max()},
            .creation_code = std::move(*creation_code),
            .registration = std::move(registration)};

        const auto published = co_await _publishLocally(evm, prepared);
        if(!published)
        {
            co_return std::unexpected(std::format(
                "{}: replaying its creation code on the local EVM failed (local registry error {})",
                label, static_cast<int>(published.error().kind)));
        }
        spdlog::info("Replayed chain {} on the local EVM", label);
        co_return *published;
    }

    static asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> deployConnectorWithContext(
        evm::EVM & evm,
        registry::Registry & registry,
        ConnectorRecord connector_record,
        const std::filesystem::path & storage_path,
        std::optional<AdmittedCreation> creation,
        ConnectorEnsureContext & ensure_context)
    {
        const Connector & connector = connector_record.connector();

        spdlog::debug(
            "JSON import deploy connector '{}': validating dependencies before deploy",
            connector.name());

        for(const auto & dimension : connector.dimensions())
        {
            for(const auto & transformation : dimension.transformations())
            {
                const std::string & transformation_name = transformation.name();
                if(transformation_name.empty())
                {
                    continue;
                }

                if(!co_await ensureTransformationDeployed(evm, registry, transformation_name, storage_path))
                {
                    spdlog::error(
                        "Cannot deploy connector '{}': dependency transformation '{}' is not deployable",
                        connector.name(),
                        transformation_name);
                    co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::TRANSFORMATION_MISSING});
                }
            }

            if(!dimension.composite().empty())
            {
                if(!co_await ensureConnectorDeployedImpl(
                    evm,
                    registry,
                    dimension.composite(),
                    storage_path,
                    ensure_context))
                {
                    spdlog::error(
                        "Cannot deploy connector '{}': dependency connector '{}' is not deployable",
                        connector.name(),
                        dimension.composite());
                    co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::CONNECTOR_MISSING});
                }
            }

            for(const auto & [_, binding_target] : dimension.bindings())
            {
                if(binding_target.empty())
                {
                    continue;
                }

                if(!co_await ensureConnectorDeployedImpl(
                    evm,
                    registry,
                    binding_target,
                    storage_path,
                    ensure_context))
                {
                    spdlog::error(
                        "Cannot deploy connector '{}': binding dependency connector '{}' is not deployable",
                        connector.name(),
                        binding_target);
                    co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::CONNECTOR_MISSING});
                }
            }
        }

        if(!connector.condition_name().empty())
        {
            if(!co_await ensureConditionDeployed(evm, registry, connector.condition_name(), storage_path))
            {
                spdlog::error(
                    "Cannot deploy connector '{}': dependency condition '{}' is not deployable",
                    connector.name(),
                    connector.condition_name());
                co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::CONDITION_MISSING});
            }
        }

        auto registration = pt::buildConnectorRegistration(connector);
        if(!registration)
        {
            spdlog::error("Connector '{}' has a binding slot that is not a uint32", connector.name());
            co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::INVALID_INPUT});
        }

        auto dependencies = co_await collectConnectorDependencies(evm, connector);
        if(!dependencies) co_return std::unexpected(dependencies.error());

        co_return co_await _deployObjectLocally(
            evm,
            registry,
            std::move(connector_record),
            &ConnectorRecord::connector,
            storage_path / "connectors",
            &constructConnectorSolidityCode,
            pt::EntityKind::CONNECTOR,
            evm::encodeAsArg(evm.getRegistryAddress()),
            std::move(registration),
            std::move(*dependencies),
            std::move(creation));
    }

    asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> deployConnector(
        evm::EVM & evm,
        registry::Registry & registry,
        ConnectorRecord connector_record,
        const std::filesystem::path & storage_path,
        bool persist_json,
        std::string client)
    {
        // Admitted before its dependencies are deployed, so the slot covers the whole creation.
        std::optional<AdmittedCreation> creation;
        if(persist_json)
        {
            auto admitted = _admitCreation(connector_record, storage_path, client);
            if(!admitted) co_return std::unexpected(admitted.error());
            creation = std::move(*admitted);
        }
        ConnectorEnsureContext ensure_context;
        ensure_context.connector_deploy_stack.reserve(64);
        co_return co_await deployConnectorWithContext(
            evm,
            registry,
            std::move(connector_record),
            storage_path,
            std::move(creation),
            ensure_context);
    }

    asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> deployTransformation(
        evm::EVM & evm,
        registry::Registry & registry,
        TransformationRecord transformation_record,
        const std::filesystem::path & storage_path,
        bool persist_json,
        std::string client)
    {
        std::optional<AdmittedCreation> creation;
        if(persist_json)
        {
            auto admitted = _admitCreation(transformation_record, storage_path, client);
            if(!admitted) co_return std::unexpected(admitted.error());
            creation = std::move(*admitted);
        }
        co_return co_await _deployObjectLocally(evm,
            registry,
            std::move(transformation_record),
            &TransformationRecord::transformation,
            storage_path / "transformations",
            &constructTransformationSolidityCode,
            pt::EntityKind::TRANSFORMATION,
            std::vector<std::uint8_t>{},
            std::nullopt,
            {},
            std::move(creation));
    }


    asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> deployCondition(
        evm::EVM & evm,
        registry::Registry & registry,
        ConditionRecord condition_record,
        const std::filesystem::path & storage_path,
        bool persist_json,
        std::string client)
    {
        std::optional<AdmittedCreation> creation;
        if(persist_json)
        {
            auto admitted = _admitCreation(condition_record, storage_path, client);
            if(!admitted) co_return std::unexpected(admitted.error());
            creation = std::move(*admitted);
        }
        co_return co_await _deployObjectLocally(evm,
            registry,
            std::move(condition_record),
            &ConditionRecord::condition,
            storage_path / "conditions",
            &constructConditionSolidityCode,
            pt::EntityKind::CONDITION,
            std::vector<std::uint8_t>{},
            std::nullopt,
            {},
            std::move(creation));
    }


    asio::awaitable<std::expected<PreparedPublication, pt::PTDeployError>> prepareTransformationPublication(
        evm::EVM & evm,
        TransformationRecord transformation_record,
        const std::filesystem::path & storage_path)
    {
        co_return co_await _preparePublication(
            evm,
            std::move(transformation_record),
            &TransformationRecord::transformation,
            storage_path / "transformations",
            &constructTransformationSolidityCode,
            pt::EntityKind::TRANSFORMATION,
            std::vector<std::uint8_t>{},
            std::nullopt,
            {});
    }

    asio::awaitable<std::expected<PreparedPublication, pt::PTDeployError>> prepareConditionPublication(
        evm::EVM & evm,
        ConditionRecord condition_record,
        const std::filesystem::path & storage_path)
    {
        co_return co_await _preparePublication(
            evm,
            std::move(condition_record),
            &ConditionRecord::condition,
            storage_path / "conditions",
            &constructConditionSolidityCode,
            pt::EntityKind::CONDITION,
            std::vector<std::uint8_t>{},
            std::nullopt,
            {});
    }

    asio::awaitable<std::expected<PreparedPublication, pt::PTDeployError>> prepareConnectorPublication(
        evm::EVM & evm,
        ConnectorRecord connector_record,
        const std::filesystem::path & storage_path,
        const chain::Address & target_registry)
    {
        auto registration = pt::buildConnectorRegistration(connector_record.connector());
        if(!registration)
        {
            co_return std::unexpected(pt::PTDeployError{.kind = pt::PTDeployError::Kind::INVALID_INPUT});
        }

        auto dependencies = co_await collectConnectorDependencies(evm, connector_record.connector());
        if(!dependencies) co_return std::unexpected(dependencies.error());

        co_return co_await _preparePublication(
            evm,
            std::move(connector_record),
            &ConnectorRecord::connector,
            storage_path / "connectors",
            &constructConnectorSolidityCode,
            pt::EntityKind::CONNECTOR,
            evm::encodeAsArg(target_registry),
            std::move(registration),
            std::move(*dependencies));
    }

    std::optional<TransformationRecord> loadLocalTransformation(
        const std::filesystem::path & storage_path,
        const std::string & name)
    {
        if(!pt::isValidEntityName(name)) return std::nullopt;
        return _loadSingleJSONRecord<TransformationRecord>(storage_path / "transformations" / (name + ".json"));
    }

    std::optional<ConditionRecord> loadLocalCondition(
        const std::filesystem::path & storage_path,
        const std::string & name)
    {
        if(!pt::isValidEntityName(name)) return std::nullopt;
        return _loadSingleJSONRecord<ConditionRecord>(storage_path / "conditions" / (name + ".json"));
    }

    std::optional<ConnectorRecord> loadLocalConnector(
        const std::filesystem::path & storage_path,
        const std::string & name)
    {
        if(!pt::isValidEntityName(name)) return std::nullopt;
        return _loadSingleJSONRecord<ConnectorRecord>(storage_path / "connectors" / (name + ".json"));
    }


    asio::awaitable<bool> loadStoredConnectors(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::filesystem::path & storage_path)
    {
        spdlog::info("Loading stored connectors...");

        auto loaded_connectors = _loadJSONRecords<ConnectorRecord>(storage_path / "connectors");
        if(loaded_connectors.empty())
        {
            co_return false;
        }

        const auto sorted_connectors = utils::topologicalSort<ConnectorRecord, std::string, std::vector>(
                loaded_connectors,
                [](const ConnectorRecord & record)
                {
                    std::vector<std::string> dependencies;
                    dependencies.reserve(static_cast<std::size_t>(record.connector().dimensions_size()));
                    for(const auto & dimension : record.connector().dimensions())
                    {
                        if(dimension.composite().empty())
                        {
                            if(dimension.bindings_size() != 0)
                            {
                                for(const auto & [_, binding_target] : dimension.bindings())
                                {
                                    if(!binding_target.empty())
                                    {
                                        dependencies.push_back(binding_target);
                                    }
                                }
                            }
                            continue;
                        }

                        dependencies.push_back(dimension.composite());

                        for(const auto & [_, binding_target] : dimension.bindings())
                        {
                            if(binding_target.empty())
                            {
                                continue;
                            }
                            dependencies.push_back(binding_target);
                        }
                    }
                    return dependencies;
                },
                [](const std::string & composite) {return composite;}
            );

        bool success = true;
        std::size_t i = 0;
        const std::size_t progress_batch_size = (sorted_connectors.size() / 100) + 1;
        assert(progress_batch_size > 0);

        for(const auto & name : sorted_connectors)
        {
            const auto deploy_result = co_await deployConnector(
                evm,
                registry,
                loaded_connectors.at(name),
                storage_path,
                false);
            if(!deploy_result)
            {
                spdlog::error("Failed to deploy connector `{}`", name);
                success = false;
            }

            if(++i % progress_batch_size == 0) {spdlog::debug("{}/{} connectors loaded", i, loaded_connectors.size());}
        }

        co_return success;
    }


    asio::awaitable<bool> loadStoredTransformations(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::filesystem::path & storage_path)
    {
        spdlog::info("Loading stored transformations...");

        auto loaded_transformations = _loadJSONRecords<TransformationRecord>(storage_path / "transformations");
        if(loaded_transformations.empty())
        {
            co_return false;
        }

        bool success = true;
        std::size_t i = 0;
        const std::size_t progress_batch_size = (loaded_transformations.size() / 100) + 1;
        assert(progress_batch_size > 0);

        for(auto & [name, transformation] : loaded_transformations)
        {
            const auto deploy_result = co_await deployTransformation(
                evm,
                registry,
                transformation,
                storage_path,
                false);
            if(!deploy_result)
            {
                spdlog::error("Failed to deploy transformation `{}`", name);
                success = false;
            }

            if(++i % progress_batch_size == 0) {spdlog::debug("{}/{} transformations loaded", i, loaded_transformations.size());}
        }

        co_return success;
    }

    asio::awaitable<bool> loadStoredConditions(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::filesystem::path & storage_path)
    {
        spdlog::info("Loading stored conditions...");

        auto loaded_conditions = _loadJSONRecords<ConditionRecord>(storage_path / "conditions");
        if(loaded_conditions.empty())
        {
            co_return false;
        }

        bool success = true;
        std::size_t i = 0;
        const std::size_t progress_batch_size = (loaded_conditions.size() / 100) + 1;
        assert(progress_batch_size > 0);

        for(auto & [name, condition] : loaded_conditions)
        {
            const auto deploy_result = co_await deployCondition(
                evm,
                registry,
                condition,
                storage_path,
                false);
            if(!deploy_result)
            {
                spdlog::error("Failed to deploy condition `{}`", name);
                success = false;
            }

            if(++i % progress_batch_size == 0) {spdlog::debug("{}/{} conditions loaded", i, loaded_conditions.size());}
        }

        co_return success;
    }

    asio::awaitable<bool> ensureTransformationDeployed(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        std::string * failure)
    {
        if(name.empty())
        {
            spdlog::error("Cannot deploy transformation with empty name");
            co_return false;
        }

        const auto contains_res = co_await containsRegistryEntry(evm, "containsTransformation(string)", name);
        if(!contains_res.has_value())
        {
            co_return false;
        }
        if(*contains_res)
        {
            co_return true;
        }

        // A chain transformation is replayed from the creation code the chain deployed it from.
        const auto location = co_await registry.getEntityLocation(registry::EntityKind::TRANSFORMATION, name);
        if(location && location->source.source_id != registry::LOCAL_SOURCE_ID)
        {
            const auto projected = co_await registry.getTransformationRecordHandle(name);
            if(!projected || !*projected)
            {
                _noteFailure(failure, std::format("transformation '{}' has no registry record", name));
                co_return false;
            }
            const auto replayed = co_await _replayChainEntity(
                evm, registry, pt::EntityKind::TRANSFORMATION, name, *location, (**projected).owner());
            if(!replayed)
            {
                _noteFailure(failure, replayed.error());
                co_return false;
            }
            co_return true;
        }

        auto record = loadLocalTransformation(storage_path, name);
        if(!record)
        {
            spdlog::error("Transformation '{}' has no stored definition", name);
            co_return false;
        }

        const auto deploy_result = co_await deployTransformation(evm, registry, std::move(*record), storage_path, false);
        if(!deploy_result &&
            deploy_result.error().kind != pt::PTDeployError::Kind::TRANSFORMATION_ALREADY_REGISTERED)
        {
            spdlog::error(
                "Failed to deploy transformation '{}' from DB for runtime use: {}",
                name,
                static_cast<int>(deploy_result.error().kind));
            co_return false;
        }

        co_return true;
    }

    asio::awaitable<bool> ensureConditionDeployed(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        std::string * failure)
    {
        if(name.empty())
        {
            co_return true;
        }

        const auto contains_res = co_await containsRegistryEntry(evm, "containsCondition(string)", name);
        if(!contains_res.has_value())
        {
            co_return false;
        }
        if(*contains_res)
        {
            co_return true;
        }

        // A chain condition is replayed from the creation code the chain deployed it from.
        const auto location = co_await registry.getEntityLocation(registry::EntityKind::CONDITION, name);
        if(location && location->source.source_id != registry::LOCAL_SOURCE_ID)
        {
            const auto projected = co_await registry.getConditionRecordHandle(name);
            if(!projected || !*projected)
            {
                _noteFailure(failure, std::format("condition '{}' has no registry record", name));
                co_return false;
            }
            const auto replayed = co_await _replayChainEntity(
                evm, registry, pt::EntityKind::CONDITION, name, *location, (**projected).owner());
            if(!replayed)
            {
                _noteFailure(failure, replayed.error());
                co_return false;
            }
            co_return true;
        }

        auto record = loadLocalCondition(storage_path, name);
        if(!record)
        {
            spdlog::error("Condition '{}' has no stored definition", name);
            co_return false;
        }

        const auto deploy_result = co_await deployCondition(evm, registry, std::move(*record), storage_path, false);
        if(!deploy_result &&
            deploy_result.error().kind != pt::PTDeployError::Kind::CONDITION_ALREADY_REGISTERED)
        {
            spdlog::error(
                "Failed to deploy condition '{}' from DB for runtime use: {}",
                name,
                static_cast<int>(deploy_result.error().kind));
            co_return false;
        }

        co_return true;
    }

    asio::awaitable<bool> ensureConnectorDeployed(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        std::string * failure)
    {
        ConnectorEnsureContext context;
        context.connector_deploy_stack.reserve(64);
        const bool deployed = co_await ensureConnectorDeployedImpl(evm, registry, name, storage_path, context);
        if(failure) *failure = std::move(context.failure);
        co_return deployed;
    }

    asio::awaitable<bool> importJsonStorageToDatabase(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::filesystem::path & storage_path)
    {
        JsonImportContext context;
        context.connector_import_stack.reserve(64);

        spdlog::debug("JSON storage import start: storage_path='{}'", storage_path.string());

        context.transformations = _loadJSONRecords<TransformationRecord>(storage_path / "transformations");
        context.conditions = _loadJSONRecords<ConditionRecord>(storage_path / "conditions");
        context.connectors = _loadJSONRecords<ConnectorRecord>(storage_path / "connectors");

        std::vector<std::string> transformation_names;
        transformation_names.reserve(context.transformations.size());
        for(const auto & [name, _] : context.transformations)
        {
            transformation_names.push_back(name);
        }
        std::ranges::sort(transformation_names);

        std::vector<std::string> condition_names;
        condition_names.reserve(context.conditions.size());
        for(const auto & [name, _] : context.conditions)
        {
            condition_names.push_back(name);
        }
        std::ranges::sort(condition_names);

        std::vector<std::string> connector_names;
        connector_names.reserve(context.connectors.size());
        for(const auto & [name, _] : context.connectors)
        {
            connector_names.push_back(name);
        }
        std::ranges::sort(connector_names);

        spdlog::debug(
            "JSON storage import inventory: transformations={}, conditions={}, connectors={}",
            transformation_names.size(),
            condition_names.size(),
            connector_names.size());
        
        spdlog::debug("JSON storage import trace logging active (debug level)");

        bool success = true;

        for(std::size_t i = 0; i < transformation_names.size(); ++i)
        {
            const auto & name = transformation_names[i];
            
            spdlog::debug(
                "JSON storage import transformation {}/{}: '{}'",
                i + 1,
                transformation_names.size(),
                name);

            try
            {
                if(!co_await ensureTransformationImported(evm, registry, name, storage_path, context))
                {
                    success = false;
                }
            }
            catch(const std::exception & e)
            {
                spdlog::error("Unhandled exception while importing transformation '{}': {}", name, e.what());
                success = false;
            }
        }

        for(std::size_t i = 0; i < condition_names.size(); ++i)
        {
            const auto & name = condition_names[i];
            
            spdlog::debug(
                "JSON storage import condition {}/{}: '{}'",
                i + 1,
                condition_names.size(),
                name);

            try
            {
                if(!co_await ensureConditionImported(evm, registry, name, storage_path, context))
                {
                    success = false;
                }
            }
            catch(const std::exception & e)
            {
                spdlog::error("Unhandled exception while importing condition '{}': {}", name, e.what());
                success = false;
            }
        }

        for(std::size_t i = 0; i < connector_names.size(); ++i)
        {
            const auto & name = connector_names[i];

            spdlog::debug(
                "JSON storage import connector {}/{}: '{}'",
                i + 1,
                connector_names.size(),
                name);
            
            try
            {
                if(!co_await ensureConnectorImported(evm, registry, name, storage_path, context))
                {
                    success = false;
                }
            }
            catch(const std::exception & e)
            {
                spdlog::error("Unhandled exception while importing connector '{}': {}", name, e.what());
                success = false;
            }
        }

        spdlog::debug("JSON storage import finished with status={}", success ? "success" : "failure");
        co_return success;
    }

    asio::awaitable<bool> ensureTransformationImported(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        JsonImportContext & context)
    {
        spdlog::debug("JSON import ensure transformation '{}': begin", name);

        if(context.imported_transformations.contains(name))
        {
            spdlog::debug("JSON import ensure transformation '{}': already imported in current session", name);
            co_return true;
        }

        if(context.importing_transformations.contains(name))
        {
            spdlog::error("Transformation import cycle detected for '{}'", name);
            co_return false;
        }

        const auto json_it = context.transformations.find(name);
        if(json_it == context.transformations.end())
        {
            spdlog::error("Transformation '{}' not found in DB or JSON storage", name);
            co_return false;
        }

        context.importing_transformations.insert(name);

        const auto deploy_result = co_await deployTransformation(
            evm,
            registry,
            json_it->second,
            storage_path,
            false);

        context.importing_transformations.erase(name);

        if(!deploy_result && deploy_result.error().kind != pt::PTDeployError::Kind::TRANSFORMATION_ALREADY_REGISTERED)
        {
            spdlog::error(
                "Failed to import transformation '{}' from JSON into EVM: {}",
                name,
                static_cast<int>(deploy_result.error().kind));
            co_return false;
        }

        if(deploy_result)
        {
            spdlog::debug("JSON import ensure transformation '{}': deployed at {}", name, evmc::hex(deploy_result.value()));
        }
        else
        {
            spdlog::debug("JSON import ensure transformation '{}': already on EVM", name);
        }

        context.imported_transformations.insert(name);
        spdlog::debug("JSON import ensure transformation '{}': complete", name);
        co_return true;
    }

    asio::awaitable<bool> ensureConditionImported(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        JsonImportContext & context)
    {
        if(name.empty())
        {
            co_return true;
        }

        spdlog::debug("JSON import ensure condition '{}': begin", name);

        if(context.imported_conditions.contains(name))
        {
            spdlog::debug("JSON import ensure condition '{}': already imported in current session", name);
            co_return true;
        }

        if(context.importing_conditions.contains(name))
        {
            spdlog::error("Condition import cycle detected for '{}'", name);
            co_return false;
        }

        const auto json_it = context.conditions.find(name);
        if(json_it == context.conditions.end())
        {
            spdlog::error("Condition '{}' not found in DB or JSON storage", name);
            co_return false;
        }

        context.importing_conditions.insert(name);

        const auto deploy_result = co_await deployCondition(
            evm,
            registry,
            json_it->second,
            storage_path,
            false);

        context.importing_conditions.erase(name);

        if(!deploy_result && deploy_result.error().kind != pt::PTDeployError::Kind::CONDITION_ALREADY_REGISTERED)
        {
            spdlog::error(
                "Failed to import condition '{}' from JSON into EVM: {}",
                name,
                static_cast<int>(deploy_result.error().kind));
            co_return false;
        }

        if(deploy_result)
        {
            spdlog::debug("JSON import ensure condition '{}': deployed at {}", name, evmc::hex(deploy_result.value()));
        }
        else
        {
            spdlog::debug("JSON import ensure condition '{}': already on EVM", name);
        }

        context.imported_conditions.insert(name);
        spdlog::debug("JSON import ensure condition '{}': complete", name);
        co_return true;
    }

    asio::awaitable<bool> ensureConnectorImported(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        JsonImportContext & context)
    {
        StackPushGuard stack_guard(context.connector_import_stack, name);
        const std::size_t depth = context.connector_import_stack.size();

        if(depth > MAX_CONNECTOR_IMPORT_DEPTH)
        {
            spdlog::error(
                "Connector import recursion depth overflow (depth={}, max={}): {}",
                depth,
                MAX_CONNECTOR_IMPORT_DEPTH,
                formatDependencyStack(context.connector_import_stack));
            co_return false;
        }

        spdlog::debug(
            "JSON import ensure connector '{}': begin (depth={}, path={})",
            name,
            depth,
            formatDependencyStack(context.connector_import_stack));

        if(context.imported_connectors.contains(name))
        {
            spdlog::debug("JSON import ensure connector '{}': already imported in current session", name);
            co_return true;
        }

        if(context.importing_connectors.contains(name))
        {
            spdlog::error(
                "Connector import cycle detected for '{}': {}",
                name,
                formatDependencyStack(context.connector_import_stack));
            co_return false;
        }

        const auto json_it = context.connectors.find(name);
        if(json_it == context.connectors.end())
        {
            spdlog::error("Connector '{}' not found in DB or JSON storage", name);
            co_return false;
        }

        context.importing_connectors.insert(name);
        const ConnectorRecord & connector_record = json_it->second;
        const Connector & connector = connector_record.connector();

        bool ok = true;

        for(const auto & dimension : connector.dimensions())
        {
            for(const auto & transformation : dimension.transformations())
            {
                const std::string & transformation_name = transformation.name();
                if(transformation_name.empty())
                {
                    continue;
                }

                spdlog::debug(
                    "JSON import connector '{}' requires transformation '{}'",
                    name,
                    transformation_name);

                if(!co_await ensureTransformationImported(
                    evm,
                    registry,
                    transformation_name,
                    storage_path,
                    context))
                {
                    ok = false;
                    break;
                }

                if(!co_await ensureTransformationDeployed(
                    evm,
                    registry,
                    transformation_name,
                    storage_path))
                {
                    ok = false;
                    break;
                }
            }

            if(!ok)
            {
                break;
            }

            if(!dimension.composite().empty())
            {
                spdlog::debug(
                    "JSON import connector '{}' requires composite connector '{}'",
                    name,
                    dimension.composite());

                if(!co_await ensureConnectorImported(
                    evm,
                    registry,
                    dimension.composite(),
                    storage_path,
                    context))
                {
                    ok = false;
                    break;
                }

                if(!co_await ensureConnectorDeployed(
                    evm,
                    registry,
                    dimension.composite(),
                    storage_path))
                {
                    ok = false;
                    break;
                }
            }

            for(const auto & [_, binding_target] : dimension.bindings())
            {
                if(binding_target.empty())
                {
                    continue;
                }

                spdlog::debug(
                    "JSON import connector '{}' requires binding target connector '{}'",
                    name,
                    binding_target);

                if(!co_await ensureConnectorImported(
                    evm,
                    registry,
                    binding_target,
                    storage_path,
                    context))
                {
                    ok = false;
                    break;
                }

                if(!co_await ensureConnectorDeployed(
                    evm,
                    registry,
                    binding_target,
                    storage_path))
                {
                    ok = false;
                    break;
                }
            }

            if(!ok)
            {
                break;
            }
        }

        if(ok && !connector.condition_name().empty())
        {
            spdlog::debug(
                "JSON import connector '{}' requires condition '{}'",
                name,
                connector.condition_name());

            if(!co_await ensureConditionImported(
                evm,
                registry,
                connector.condition_name(),
                storage_path,
                context))
            {
                ok = false;
            }
            else if(!co_await ensureConditionDeployed(
                evm,
                registry,
                connector.condition_name(),
                storage_path))
            {
                ok = false;
            }
        }

        if(ok)
        {
            spdlog::debug("JSON import connector '{}': deploying from JSON", name);

            const auto deploy_result = co_await deployConnector(
                evm,
                registry,
                connector_record,
                storage_path,
                false);
            if(!deploy_result && deploy_result.error().kind != pt::PTDeployError::Kind::CONNECTOR_ALREADY_REGISTERED)
            {
                spdlog::error(
                    "Failed to import connector '{}' from JSON into EVM: {}",
                    name,
                    static_cast<int>(deploy_result.error().kind));
                ok = false;
            }
            else if(deploy_result)
            {
                spdlog::debug("JSON import connector '{}': deployed at {}", name, evmc::hex(deploy_result.value()));
            }
            else
            {
                spdlog::debug("JSON import connector '{}': already on EVM", name);
            }
        }

        context.importing_connectors.erase(name);

        if(!ok)
        {
            spdlog::debug("JSON import ensure connector '{}': failed", name);
            co_return false;
        }

        context.imported_connectors.insert(name);
        spdlog::debug("JSON import ensure connector '{}': complete", name);

        co_return true;
    }

    asio::awaitable<bool> ensureConnectorDeployedImpl(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        ConnectorEnsureContext & context)
    {
        StackPushGuard stack_guard(context.connector_deploy_stack, name);
        const std::size_t depth = context.connector_deploy_stack.size();

        if(depth > MAX_CONNECTOR_IMPORT_DEPTH)
        {
            spdlog::error(
                "Connector deploy recursion depth overflow (depth={}, max={}): {}",
                depth,
                MAX_CONNECTOR_IMPORT_DEPTH,
                formatDependencyStack(context.connector_deploy_stack));
            co_return false;
        }

        spdlog::debug(
            "JSON import ensure deployed connector '{}': begin (depth={}, path={})",
            name,
            depth,
            formatDependencyStack(context.connector_deploy_stack));

        if(name.empty())
        {
            spdlog::error("Cannot deploy connector with empty name");
            co_return false;
        }

        if(context.done.contains(name))
        {
            spdlog::debug("JSON import ensure deployed connector '{}': already deployed in current walk", name);
            co_return true;
        }

        if(context.visiting.contains(name))
        {
            spdlog::error(
                "Connector deployment cycle detected for '{}': {}",
                name,
                formatDependencyStack(context.connector_deploy_stack));
            co_return false;
        }

        const auto contains_res = co_await containsRegistryEntry(evm, "containsConnector(string)", name);
        if(!contains_res.has_value())
        {
            co_return false;
        }
        if(*contains_res)
        {
            context.done.insert(name);
            spdlog::debug("JSON import ensure deployed connector '{}': already present on-chain", name);
            co_return true;
        }

        // A chain connector's registry event describes its dependencies and registration; the
        // connector itself is replayed from the creation code the chain deployed it from.
        const auto location = co_await registry.getEntityLocation(registry::EntityKind::CONNECTOR, name);
        const bool chain_entity = location && location->source.source_id != registry::LOCAL_SOURCE_ID;
        std::optional<ConnectorRecord> record;
        if(chain_entity)
        {
            const auto projected = co_await registry.getConnectorRecordHandle(name);
            if(!projected || !*projected)
            {
                _noteFailure(&context.failure, std::format("connector '{}' has no registry record", name));
                co_return false;
            }
            record = ConnectorRecord(**projected);
        }
        else
        {
            record = co_await _loadLocalConnector(registry, name, storage_path);
        }
        if(!record)
        {
            spdlog::error("Connector '{}' has no stored definition", name);
            co_return false;
        }

        context.visiting.insert(name);

        const Connector & connector = record->connector();
        bool ok = true;

        for(const auto & dimension : connector.dimensions())
        {
            for(const auto & transformation : dimension.transformations())
            {
                const auto & transformation_name = transformation.name();
                if(transformation_name.empty())
                {
                    continue;
                }

                spdlog::debug(
                    "JSON import deploy connector '{}' requires deployed transformation '{}'",
                    name,
                    transformation_name);

                if(!co_await ensureTransformationDeployed(
                    evm,
                    registry,
                    transformation_name,
                    storage_path,
                    &context.failure))
                {
                    ok = false;
                    break;
                }
            }

            if(!ok)
            {
                break;
            }

            if(!dimension.composite().empty())
            {
                spdlog::debug(
                    "JSON import deploy connector '{}' requires deployed composite '{}'",
                    name,
                    dimension.composite());

                if(!co_await ensureConnectorDeployedImpl(
                    evm,
                    registry,
                    dimension.composite(),
                    storage_path,
                    context))
                {
                    ok = false;
                    break;
                }
            }

            for(const auto & [_, binding_target] : dimension.bindings())
            {
                if(binding_target.empty())
                {
                    continue;
                }

                spdlog::debug(
                    "JSON import deploy connector '{}' requires deployed binding target '{}'",
                    name,
                    binding_target);

                if(!co_await ensureConnectorDeployedImpl(
                    evm,
                    registry,
                    binding_target,
                    storage_path,
                    context))
                {
                    ok = false;
                    break;
                }
            }

            if(!ok)
            {
                break;
            }
        }

        if(ok && !connector.condition_name().empty())
        {
            spdlog::debug(
                "JSON import deploy connector '{}' requires deployed condition '{}'",
                name,
                connector.condition_name());

            if(!co_await ensureConditionDeployed(
                evm,
                registry,
                connector.condition_name(),
                storage_path,
                &context.failure))
            {
                ok = false;
            }
        }

        if(ok && chain_entity)
        {
            const auto replayed = co_await _replayChainEntity(
                evm, registry, pt::EntityKind::CONNECTOR, name, *location, record->owner(),
                pt::buildConnectorRegistration(record->connector()));
            if(!replayed)
            {
                _noteFailure(&context.failure, replayed.error());
                ok = false;
            }
        }
        else if(ok)
        {
            spdlog::debug("JSON import deploy connector '{}': deploying from DB record", name);

            const auto deploy_result = co_await deployConnectorWithContext(
                evm,
                registry,
                *record,
                storage_path,
                std::nullopt,
                context);
            if(!deploy_result &&
                deploy_result.error().kind != pt::PTDeployError::Kind::CONNECTOR_ALREADY_REGISTERED)
            {
                spdlog::error(
                    "Failed to deploy connector '{}' from DB for runtime use: {}",
                    name,
                    static_cast<int>(deploy_result.error().kind));
                ok = false;
            }
            else if(deploy_result)
            {
                spdlog::debug("JSON import deploy connector '{}': deployed at {}", name, evmc::hex(deploy_result.value()));
            }
            else
            {
                spdlog::debug("JSON import deploy connector '{}': already on EVM", name);
            }
        }

        context.visiting.erase(name);
        if(!ok)
        {
            spdlog::debug("JSON import ensure deployed connector '{}': failed", name);
            co_return false;
        }

        context.done.insert(name);
        spdlog::debug("JSON import ensure deployed connector '{}': complete", name);
        co_return true;
    }

}
