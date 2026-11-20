#include <exception>
#include <limits>
#include <sstream>
#include <string_view>

#include "evm.hpp"

#include <cctype>
#include <regex>

#include <nlohmann/json.hpp>
#include "utils.hpp"
#include "temporary_directory.hpp"

namespace dcn::evm
{
    namespace
    {
        std::vector<std::string> _solcArguments(
            const std::filesystem::path & out_dir,
            const std::filesystem::path & base_path,
            const std::vector<std::filesystem::path> & include_paths)
        {
            const CompilerSettings & settings = SOLC_SETTINGS;
            std::vector<std::string> args{
                "--evm-version", std::string(settings.evm_version),
                "--overwrite", "-o", out_dir.string(),
                "--bin", "--bin-runtime", "--abi", "--metadata"};

            if(settings.via_ir)
            {
                args.emplace_back("--via-ir");
            }
            if(settings.optimizer)
            {
                args.emplace_back("--optimize");
                args.emplace_back("--optimize-runs");
                args.emplace_back(std::to_string(settings.optimizer_runs));
            }
            if(!base_path.empty())
            {
                args.emplace_back("--base-path");
                args.emplace_back(base_path.string());
            }
            for(const auto & include_path : include_paths)
            {
                args.emplace_back("--include-path");
                args.emplace_back(include_path.string());
            }
            return args;
        }

        // The exit code a child process reports when the solc executable could not be started.
        constexpr int EXEC_FAILED_EXIT_CODE = 127;

        // solc's exit code and output, or why solc could not be run at all.
        std::expected<std::pair<int, std::string>, std::string> _runSolc(
            const std::filesystem::path & solc_path,
            std::vector<std::string> args,
            const std::optional<std::size_t> memory_limit = std::nullopt)
        {
            try
            {
                auto run = native::runProcess(solc_path.string(), std::move(args), SOLC_TIMEOUT, memory_limit);
                if(run.first == EXEC_FAILED_EXIT_CODE)
                {
                    return std::unexpected(std::format("cannot start '{}': {}", solc_path.string(), run.second));
                }
                return run;
            }
            catch(const std::exception & error)
            {
                return std::unexpected(std::format("cannot run '{}': {}", solc_path.string(), error.what()));
            }
        }

        std::string _readSolcVersion(const std::filesystem::path & solc_path)
        {
            const auto run = _runSolc(solc_path, {"--version"});
            static const std::regex pattern(R"((\d+\.\d+\.\d+\+commit\.[0-9a-fA-F]+))");
            std::smatch match;
            if(run && run->first == 0 && std::regex_search(run->second, match, pattern))
            {
                return match[1].str();
            }
            spdlog::error("Cannot determine the solc version of '{}'", solc_path.string());
            return {};
        }

        std::optional<std::string> _readFile(const std::filesystem::path & path)
        {
            std::ifstream input(path, std::ios::binary);
            if(!input.is_open())
            {
                return std::nullopt;
            }
            return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        }

        std::optional<std::vector<std::uint8_t>> _readHexFile(const std::filesystem::path & path)
        {
            auto text = _readFile(path);
            if(!text)
            {
                return std::nullopt;
            }
            std::erase_if(*text, [](const unsigned char c) { return std::isspace(c) != 0; });
            auto bytes = evmc::from_hex(*text);
            if(!bytes)
            {
                return std::nullopt;
            }
            return std::vector<std::uint8_t>(bytes->begin(), bytes->end());
        }

        std::expected<CompiledContract, std::string> _readCompiledContract(
            const std::filesystem::path & directory, const std::string & name)
        {
            auto creation = _readHexFile(directory / (name + ".bin"));
            auto runtime = _readHexFile(directory / (name + ".bin-runtime"));
            const auto text = _readFile(directory / (name + "_meta.json"));
            if(!creation || !runtime || runtime->empty() || !text)
                return std::unexpected(std::format("solc produced no output for '{}'", name));
            const auto metadata = nlohmann::json::parse(*text, nullptr, false);
            const auto sources = metadata.is_object() ? metadata.find("sources") : metadata.end();
            if(metadata.is_discarded() || sources == metadata.end() || !sources->is_object())
                return std::unexpected(std::format("solc metadata for '{}' lists no sources", name));
            CompiledContract compiled{.creation_code = std::move(*creation), .runtime_code = std::move(*runtime)};
            for(const auto & [unit, description] : sources->items())
            {
                const auto hash = description.is_object() ? description.find("keccak256") : description.end();
                if(hash == description.end() || !hash->is_string())
                    return std::unexpected(std::format("solc metadata has no hash for source '{}'", unit));
                compiled.sources.emplace(unit, hash->get<std::string>());
            }
            return compiled;
        }
    }

    namespace
    {
        std::vector<std::uint8_t> copyResultBytes(const evmc::Result & result)
        {
            if(result.output_data == nullptr || result.output_size == 0)
            {
                return {};
            }

            return std::vector<std::uint8_t>(result.output_data, result.output_data + result.output_size);
        }
    }

    template<>
    std::vector<std::uint8_t> encodeAsArg<chain::Address>(const chain::Address & address)
    {
        std::vector<std::uint8_t> encoded(32, 0); // Initialize with 32 zero bytes
        std::copy(address.bytes, address.bytes + 20, encoded.begin() + 12); // Right-align in last 20 bytes
        return encoded;
    }

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::uint32_t>(const std::uint32_t & value)
    {
        std::vector<std::uint8_t> encoded(32, 0); // Initialize with 32 zero bytes

        // Encode as big-endian and place in the last 4 bytes (right-aligned)
        encoded[28] = static_cast<std::uint8_t>((value >> 24) & 0xFF);
        encoded[29] = static_cast<std::uint8_t>((value >> 16) & 0xFF);
        encoded[30] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
        encoded[31] = static_cast<std::uint8_t>(value & 0xFF);

        return encoded;
    }

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::vector<std::uint32_t>>(const std::vector<std::uint32_t>& vec)
    {
        std::vector<std::uint8_t> encoded;

        // Step 1: offset to the data section (0x20 = 32)
        encoded.resize(32, 0);
        encoded[31] = 0x20; // offset is 32 bytes

        // Step 2: dynamic data section begins
        std::vector<std::uint8_t> data;

        // 2.1: encode length (number of elements)
        data.resize(32, 0);
        std::uint32_t length = static_cast<std::uint32_t>(vec.size());
        data[28] = static_cast<std::uint8_t>((length >> 24) & 0xFF);
        data[29] = static_cast<std::uint8_t>((length >> 16) & 0xFF);
        data[30] = static_cast<std::uint8_t>((length >> 8) & 0xFF);
        data[31] = static_cast<std::uint8_t>(length & 0xFF);

        // 2.2: encode each element (right-aligned uint32 in 32 bytes)
        for (const std::uint32_t val : vec)
        {
            std::vector<std::uint8_t> element(32, 0);
            element[28] = static_cast<std::uint8_t>((val >> 24) & 0xFF);
            element[29] = static_cast<std::uint8_t>((val >> 16) & 0xFF);
            element[30] = static_cast<std::uint8_t>((val >> 8) & 0xFF);
            element[31] = static_cast<std::uint8_t>(val & 0xFF);
            data.insert(data.end(), element.begin(), element.end());
        }

        // Step 3: append the data section after the 32-byte offset
        encoded.insert(encoded.end(), data.begin(), data.end());

        return encoded;
    }

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::vector<std::tuple<std::uint32_t, std::uint32_t>>>(const std::vector<std::tuple<std::uint32_t, std::uint32_t>>& vec)
    {
        std::vector<std::uint8_t> encoded;

        // Encode length
        std::vector<std::uint8_t> length(32, 0);
        uint64_t len = vec.size();
        for (int i = 0; i < 8; ++i)
            length[31 - i] = static_cast<uint8_t>(len >> (i * 8));
        
        encoded.insert(encoded.end(), length.begin(), length.end());

        // Encode each pair as two int32s in a 32-byte ABI word each
        for (const auto& [a, b] : vec)
        {
            std::vector<std::uint8_t> elem(32, 0);
            for (int i = 0; i < 4; ++i)
                elem[31 - i] = static_cast<uint8_t>(a >> (i * 8));
            
            encoded.insert(encoded.end(), elem.begin(), elem.end());

            std::fill(elem.begin(), elem.end(), 0);
            for (int i = 0; i < 4; ++i)
                elem[31 - i] = static_cast<uint8_t>(b >> (i * 8));
            
            encoded.insert(encoded.end(), elem.begin(), elem.end());
        }

        return encoded;
    }

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>>>(const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>>& vec)
    {
        std::vector<std::uint8_t> encoded;

        std::vector<std::uint8_t> length(32, 0);
        uint64_t len = vec.size();
        for(int i = 0; i < 8; ++i)
        {
            length[31 - i] = static_cast<std::uint8_t>(len >> (i * 8));
        }
        encoded.insert(encoded.end(), length.begin(), length.end());

        for(const auto & [a, b, c] : vec)
        {
            std::vector<std::uint8_t> elem(32, 0);

            for(int i = 0; i < 4; ++i)
            {
                elem[31 - i] = static_cast<std::uint8_t>(a >> (i * 8));
            }
            encoded.insert(encoded.end(), elem.begin(), elem.end());

            std::fill(elem.begin(), elem.end(), 0);
            for(int i = 0; i < 4; ++i)
            {
                elem[31 - i] = static_cast<std::uint8_t>(b >> (i * 8));
            }
            encoded.insert(encoded.end(), elem.begin(), elem.end());

            std::fill(elem.begin(), elem.end(), 0);
            for(int i = 0; i < 4; ++i)
            {
                elem[31 - i] = static_cast<std::uint8_t>(c >> (i * 8));
            }
            encoded.insert(encoded.end(), elem.begin(), elem.end());
        }

        return encoded;
    }

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::string>(const std::string& str)
    {
        std::vector<std::uint8_t> encoded;

        std::vector<uint8_t> len_enc(32, 0);
        const std::size_t length = str.size();
        for(std::size_t i = 0; i < sizeof(length); ++i)
        {
            len_enc[31 - i] = static_cast<std::uint8_t>((length >> (8 * i)) & 0xFF);
        }

        encoded.insert(encoded.end(), len_enc.begin(), len_enc.end()); // string length
        encoded.insert(encoded.end(), str.begin(), str.end());             // string bytes

        // pad to multiple of 32 bytes
        size_t pad = (32 - (str.size() % 32)) % 32;
        encoded.insert(encoded.end(), pad, 0);
        
        return encoded;
    }

    asio::awaitable<std::expected<std::vector<std::uint8_t>, chain::ExecuteError>> fetchOwner(EVM & evm, const chain::Address & address)
    {
        spdlog::debug(std::format("Fetching contract owner: {}", address));
        std::vector<uint8_t> input_data;
        const auto selector = chain::constructSelector("getOwner()");
        input_data.insert(input_data.end(), selector.begin(), selector.end());
        co_return co_await evm.execute(evm.getRegistryAddress(), address, input_data, 1'000'000, 0);
    }

    EVM::EVM(asio::io_context & io_context, evmc_revision rev, std::filesystem::path solc_path, std::filesystem::path pt_path)
    :   _strand(asio::make_strand(io_context)),
        _vm(evmc_create_evmone()),
        _rev(rev),
        _solc_path(std::move(solc_path)),
        _pt_path(std::move(pt_path)),
        _pt_out(std::filesystem::temp_directory_path(), "dcn-pt-out-"),
        _storage(_vm, _rev)
    {
        if (!_vm)
        {
            throw std::runtime_error("Failed to create EVM instance");
        }

        _solc_version = _readSolcVersion(_solc_path);

        _vm.set_option("O", "0"); // disable optimizations

        // Nothing else can reach _storage before the constructor returns, so the
        // built-in accounts are created directly instead of through the strand.
        std::memcpy(_genesis_address.bytes + (20 - 7), "genesis", 7);
        _storage.add_account(_genesis_address);
        _storage.set_balance(_genesis_address, DEFAULT_GAS_LIMIT);
        spdlog::info(std::format("Genesis address: {}", _genesis_address));

        std::memcpy(_console_log_address.bytes + (20 - 11), "console.log", 11);
        _storage.add_account(_console_log_address);
        _storage.set_balance(_console_log_address, DEFAULT_GAS_LIMIT);

        co_spawn(
            io_context,
            loadPT(),
            [&io_context](std::exception_ptr exception_ptr, bool loaded_ok)
            {
                if(exception_ptr)
                {
                    utils::logException(exception_ptr, "PT loader coroutine failed");
                    spdlog::critical("Stopping io_context because PT failed to load");
                    io_context.stop();
                    return;
                }

                if(!loaded_ok)
                {
                    spdlog::critical("PT failed to load");
                    spdlog::critical("Stopping io_context because PT failed to load");
                    io_context.stop();
                }
            });
    }
    
    EVM::~EVM()
    {
        // A compilation still running writes into _pt_out: let it finish (SOLC_TIMEOUT bounds
        // it) and drop the queued ones before the member removes the directory.
        _compile_pool.stop();
        _compile_pool.join();
    }

    const std::string_view ORIGIN_REGISTRY_VIEW_SOURCE = R"(// SPDX-License-Identifier: GPL-3.0
pragma solidity >=0.8.2 <0.9.0;

contract OriginRegistryView
{
    address private immutable _owner = msg.sender;
    mapping(address => address) public replicaOf;
    mapping(bytes32 => bytes32) private _answers;
    bytes32[] private _bound;

    modifier onlyOwner()
    {
        require(msg.sender == _owner);
        _;
    }

    function setReplica(address chainAddress, address replica) external onlyOwner
    {
        replicaOf[chainAddress] = replica;
    }

    // Answers the exact call `call` with the word `answer` until unbindAll.
    function bind(bytes calldata call, bytes32 answer) external onlyOwner
    {
        bytes32 key = keccak256(call);
        _answers[key] = answer;
        _bound.push(key);
    }

    function unbindAll() external onlyOwner
    {
        for(uint256 i = 0; i < _bound.length; ++i) delete _answers[_bound[i]];
        delete _bound;
    }

    // Any other call is a lookup: the word bound to it, or zero.
    fallback(bytes calldata call) external returns (bytes memory)
    {
        return abi.encode(_answers[keccak256(call)]);
    }
}
)";

    chain::Address EVM::getRegistryAddress() const
    {
        return _registry_address;
    }

    chain::Address EVM::getGenesisAddress() const
    {
        return _genesis_address;
    }

    chain::Address EVM::getOriginRegistryViewAddress() const
    {
        return _origin_registry_view_address;
    }

    asio::awaitable<evmc::bytes32> EVM::getCodeHash(chain::Address address) noexcept
    {
        co_await async::ensureOnStrand(_strand);
        co_return _storage.get_code_hash(address);
    }

    chain::Address EVM::getRunnerAddress() const
    {
        return _runner_address;
    }

    const std::filesystem::path & EVM::getSolcPath() const 
    {
        return _solc_path;
    }

    const std::filesystem::path & EVM::getPTPath() const 
    {
        return _pt_path;
    }

    const std::filesystem::path & EVM::getPTOutPath() const
    {
        return _pt_out.path();
    }

    asio::awaitable<bool> EVM::addAccount(chain::Address address, std::uint64_t initial_gas) noexcept
    {
        co_await async::ensureOnStrand(_strand);

        if(_storage.account_exists(address))
        {
            spdlog::warn(std::format("addAccount: Account {} already exists", evmc::hex(address)));
            co_return false;
        }

        if(_storage.add_account(address))
        {
            _storage.set_balance(address, initial_gas);
        }
        else
        {
            co_return false;
        }

        co_return true;
    }

    asio::awaitable<bool> EVM::setGas(chain::Address address, std::uint64_t gas) noexcept
    {
        co_await async::ensureOnStrand(_strand);

        if(!_storage.account_exists(address))
        {
            spdlog::warn(std::format("addAccount: Account {} does not exist", evmc::hex(address)));
            co_return false;
        }

        _storage.set_balance(address, gas);
        co_return true;
    }

    const std::string & EVM::solcVersion() const
    {
        return _solc_version;
    }

    asio::awaitable<bool> EVM::compile(
        std::filesystem::path code_path,
        std::filesystem::path out_dir,
        std::filesystem::path base_path,
        std::filesystem::path include_path) const noexcept
    {
        std::error_code exists_ec;
        if(!std::filesystem::exists(code_path, exists_ec))
        {
            spdlog::error(std::format("File {} does not exist", code_path.string()));
            co_return false;
        }

        if(!include_path.empty() && base_path.empty())
        {
            spdlog::error("Base path must be specified if includes are specified");
            co_return false;
        }

        std::vector<std::filesystem::path> include_paths;
        if(!include_path.empty()) include_paths.push_back(std::move(include_path));
        std::vector<std::string> args = _solcArguments(out_dir, base_path, include_paths);
        args.push_back(code_path.string());

        const auto run = co_await asio::co_spawn(
            _compile_pool,
            [solc = _solc_path, args = std::move(args)]() mutable
                -> asio::awaitable<std::expected<std::pair<int, std::string>, std::string>>
            {
                co_return _runSolc(solc, std::move(args));
            },
            asio::use_awaitable);
        if(!run)
        {
            spdlog::error("Cannot compile {}: {}", code_path.string(), run.error());
            co_return false;
        }

        spdlog::info("Solc exited with code {},\n{}\n{}", run->first, code_path.string(), run->second);

        co_return run->first == 0;
    }

    asio::awaitable<std::expected<CompiledContract, CompileError>> EVM::compileSource(
        std::string unit_name,
        std::string source,
        std::string contract_name,
        std::filesystem::path work_dir,
        const bool syntax_tree) const
    {
        const std::filesystem::path solc = _solc_path;
        const std::filesystem::path pt_contracts = _pt_path / "contracts";
        const std::filesystem::path pt_modules = _pt_path / "node_modules";

        const auto failed = [](std::string message)
        {
            return std::unexpected(CompileError{.kind = CompileError::Kind::FAILED, .message = std::move(message)});
        };
        const auto rejected = [](std::string message)
        {
            return std::unexpected(CompileError{.kind = CompileError::Kind::REJECTED, .message = std::move(message)});
        };

        // The compiler thread owns scratch files only until its result has been read.
        co_return co_await asio::co_spawn(
            _compile_pool,
            [=]() -> asio::awaitable<std::expected<CompiledContract, CompileError>>
            {
                std::error_code ec;
                std::filesystem::create_directories(work_dir, ec);
                if(ec)
                {
                    co_return failed(std::format("cannot create '{}': {}", work_dir.string(), ec.message()));
                }

                std::optional<utils::TemporaryDirectory> scratch;
                try
                {
                    scratch.emplace(work_dir);
                }
                catch(const std::exception & error)
                {
                    co_return failed(error.what());
                }
                const auto & output_dir = scratch->path();
                const std::filesystem::path source_path = output_dir / unit_name;
                {
                    std::ofstream output(source_path, std::ios::binary | std::ios::trunc);
                    output << source;
                    if(!output)
                    {
                        co_return failed(std::format("cannot write '{}'", source_path.string()));
                    }
                }

                std::vector<std::string> args = _solcArguments(output_dir, pt_contracts, {pt_modules, output_dir});
                if(syntax_tree)
                {
                    // Keyed by source unit name in combined.json. The per-file syntax tree
                    // output is named after the file name alone, so an imported unit with the
                    // same file name would overwrite it.
                    args.emplace_back("--combined-json");
                    args.emplace_back("ast");
                }
                args.push_back(source_path.string());
                const auto run = _runSolc(solc, std::move(args), SOLC_MEMORY_LIMIT);
                if(!run)
                {
                    co_return failed(run.error());
                }
                if(run->first != 0)
                {
                    co_return rejected(std::format("solc exited with {}: {}", run->first, run->second));
                }

                // solc has run to completion: whatever is wrong with its output follows from
                // the source.

                std::vector<std::string> outputs{contract_name + ".bin", contract_name + ".bin-runtime", contract_name + "_meta.json"};
                if(syntax_tree) outputs.emplace_back("combined.json");
                for(const auto & file : outputs)
                {
                    if(std::filesystem::file_size(output_dir / file, ec) > SOLC_OUTPUT_LIMIT && !ec)
                        co_return rejected("Compiler output exceeds the local artifact size limit");
                }
                auto compiled = _readCompiledContract(output_dir, contract_name);
                if(!compiled) co_return rejected(compiled.error());
                if(syntax_tree)
                {
                    const auto member = [](nlohmann::json * node, const std::string & key) -> nlohmann::json *
                    {
                        if(!node || !node->is_object()) return nullptr;
                        const auto it = node->find(key);
                        return it == node->end() ? nullptr : &*it;
                    };
                    const auto combined_text = _readFile(output_dir / "combined.json");
                    nlohmann::json combined = combined_text
                        ? nlohmann::json::parse(*combined_text, nullptr, false)
                        : nlohmann::json();
                    nlohmann::json * unit_ast = member(member(member(&combined, "sources"), unit_name), "AST");
                    if(!unit_ast)
                    {
                        co_return rejected(std::format("solc produced no syntax tree for '{}'", unit_name));
                    }
                    compiled->ast = std::move(*unit_ast);
                }
                if(!compiled->sources.contains(unit_name))
                {
                    co_return rejected(std::format(
                        "solc did not record '{}' under its stable source unit name", unit_name));
                }

                co_return std::move(*compiled);
            },
            asio::use_awaitable);
    }

    std::expected<CompiledContract, CompileError> EVM::connectorContract() const
    {
        auto compiled = _readCompiledContract(getPTOutPath() / "registry", "ConnectorInstance");
        if(!compiled) return std::unexpected(CompileError{.kind = CompileError::Kind::FAILED, .message = compiled.error()});
        return std::move(*compiled);
    }

    asio::awaitable<std::expected<chain::Address, chain::DeployError>> EVM::deploy(
                        std::istream & code_stream,
                        chain::Address sender,
                        std::vector<std::uint8_t> constructor_args, 
                        std::uint64_t gas_limit,
                        std::uint64_t value) noexcept
    {
        const std::string code_hex = std::string(std::istreambuf_iterator<char>(code_stream), std::istreambuf_iterator<char>());
        const std::optional<evmc::bytes> bytecode_result = evmc::from_hex(code_hex);
        if(!bytecode_result)
        {
            spdlog::error("Cannot parse bytecode");
            co_return std::unexpected(chain::DeployError{
                .kind = chain::DeployError::Kind::INVALID_INPUT,
                .message = "Cannot parse bytecode"
            });
        }
        const auto & bytecode = *bytecode_result;

        if(bytecode.size() == 0)
        {
            spdlog::error("Empty bytecode");
            co_return std::unexpected(chain::DeployError{
                .kind = chain::DeployError::Kind::INVALID_INPUT,
                .message = "Empty bytecode"
            });
        }

        if(!constructor_args.empty())
        {
            std::string hex_str;
            for(const std::uint8_t & b : constructor_args)
            {
                hex_str += evmc::hex(b);
            }

            spdlog::debug(std::format("Constructor args: {}", hex_str));
        }

        std::vector<uint8_t> deployment_input;
        deployment_input.reserve(bytecode.size() + constructor_args.size());
        deployment_input.insert(deployment_input.end(), bytecode.begin(), bytecode.end());
        deployment_input.insert(deployment_input.end(), constructor_args.begin(), constructor_args.end());

        evmc_message create_msg{};
        create_msg.kind       = EVMC_CREATE;
        create_msg.sender     = sender;
        std::memcpy(create_msg.sender.bytes, sender.bytes, 20);
        
        create_msg.gas        = gas_limit;
        create_msg.input_data = deployment_input.data();
        create_msg.input_size = deployment_input.size();

        // fill message value
        evmc_uint256be value256{};
        std::memcpy(&value256.bytes[24], &value, sizeof(value));  // Big endian: last 8 bytes hold the value
        create_msg.value = value256;

        co_await async::ensureOnStrand(_strand);

        const evmc::Result result = _storage.call(create_msg);        

        if (result.status_code != EVMC_SUCCESS)
        {
            const chain::DeployError error{
                .kind = (result.status_code == EVMC_REVERT)
                    ? chain::DeployError::Kind::TRANSACTION_REVERTED
                    : chain::DeployError::Kind::UNKNOWN,
                .message = std::format("Failed to deploy contract: {}", result.status_code),
                .result_bytes = copyResultBytes(result)
            };

            std::string output_hex = "<empty>";
            if(result.output_data != nullptr && result.output_size > 0)
            {
                output_hex = evmc::hex(evmc::bytes_view{result.output_data, result.output_size});
            }

            spdlog::error(std::format("Failed to deploy contract: {}, error: {} {}", result.status_code, error.kind, output_hex));
            co_return std::unexpected(error);
        }

        // Display result
        spdlog::info("EVM deployment status: {}", evmc_status_code_to_string(result.status_code));
        spdlog::info("Gas left: {}", result.gas_left);

        if (result.output_data){
            spdlog::debug("Output size: {}", result.output_size);
        }

        co_return result.create_address;
     }

    asio::awaitable<std::expected<chain::Address, chain::DeployError>> EVM::deploy(
                        std::filesystem::path code_path,
                        chain::Address sender,
                        std::vector<uint8_t> constructor_args,
                        std::uint64_t gas_limit,
                        std::uint64_t value) noexcept
    {
        spdlog::debug(std::format("Deploying contract from file: {}", code_path.string()));
        std::ifstream file(code_path, std::ios::binary);
        co_return co_await deploy(file, std::move(sender), std::move(constructor_args),  gas_limit, value);
    }

    asio::awaitable<std::expected<std::vector<std::uint8_t>, chain::ExecuteError>> EVM::execute(
                    chain::Address sender,
                    chain::Address recipient,
                    std::vector<std::uint8_t> input_bytes,
                    std::uint64_t gas_limit,
                    std::uint64_t value) noexcept
    {
        if(std::ranges::all_of(recipient.bytes, [](uint8_t b) { return b == 0; }))
        {
            spdlog::error("Cannot create a contract with execute function. Use dedicated deploy method.");
            co_return std::unexpected(chain::ExecuteError{
                .kind = chain::ExecuteError::Kind::INVALID_INPUT,
                .message = "Cannot create a contract with execute function. Use dedicated deploy method."
            });
        }

        evmc_message msg{};
        msg.gas = gas_limit;
        msg.kind = EVMC_CALL;
        msg.sender = sender;
        msg.recipient = recipient;

        if(!input_bytes.empty())
        {
            msg.input_data = input_bytes.data();
            msg.input_size = input_bytes.size();
        }
        else
        {
            msg.input_data = nullptr;
            msg.input_size = 0;
        }

        evmc_uint256be value256{};
        std::memcpy(&value256.bytes[24], &value, sizeof(value));  // Big endian: last 8 bytes hold the value
        msg.value = value256;

        co_await async::ensureOnStrand(_strand);
        evmc::Result result = _storage.call(msg);
        
        if (result.status_code != EVMC_SUCCESS)
        {
            const chain::ExecuteError error
            {
                .kind = chain::ExecuteError::Kind::TRANSACTION_REVERTED,
                .result_bytes = copyResultBytes(result)
            };

            std::string output_hex = "<empty>";
            if(result.output_data != nullptr && result.output_size > 0)
            {
                output_hex = evmc::hex(evmc::bytes_view{result.output_data, result.output_size});
            }

            spdlog::error(std::format("Failed to execute contract: {}, error: {} {}", result.status_code, error.kind, output_hex));
            co_return std::unexpected(error);
        }

        // Display result
        spdlog::info("EVM execution status: {}", evmc_status_code_to_string(result.status_code));
        spdlog::info("Gas left: {}", result.gas_left);

        if (result.output_data){
            spdlog::debug("Output size: {}", result.output_size);
        }

        co_return copyResultBytes(result);
    }

    asio::awaitable<std::vector<EVM::EmittedLogRecord>> EVM::getLogsSince(
        const std::uint64_t after_seq,
        const std::size_t limit) noexcept
    {
        co_await async::ensureOnStrand(_strand);
        co_return _storage.get_logs_since(after_seq, limit);
    }

    asio::awaitable<std::int64_t> EVM::getHeadBlockNumber() noexcept
    {
        co_await async::ensureOnStrand(_strand);
        co_return _storage.head_block_number();
    }

    asio::awaitable<bool> EVM::loadPT()
    { 
        const auto  contracts_dir = _pt_path    / "contracts";
        const auto node_modules = _pt_path      / "node_modules";
        const auto  out_dir = _pt_out.path();
        const auto proxy_out_dir = out_dir      / "proxy";

        std::filesystem::create_directories(out_dir);
        
        // The registry and the runner sit behind the same proxy contract.
        if(co_await compile(
                contracts_dir / "proxy" / "PTContractProxy.sol",
                proxy_out_dir,
                contracts_dir,
                node_modules) == false)
        {
            spdlog::error("Failed to compile contract proxy");
            co_return false;
        }

        { // deploy registry implementation + proxy
            if(co_await compile(
                    contracts_dir / "registry" / "RegistryBase.sol",
                    out_dir / "registry",
                    contracts_dir,
                    node_modules) == false)
            {
                spdlog::error("Failed to compile registry");
                co_return false;
            }

            const auto registry_impl_address_res = co_await deploy(
                    out_dir / "registry" / "RegistryBase.bin", 
                    _genesis_address,
                    {}, 
                    DEFAULT_GAS_LIMIT, 
                    0);

            if(!registry_impl_address_res)
                co_return false;

            const auto registry_impl_address = registry_impl_address_res.value();
            spdlog::info("Registry implementation address: {}", evmc::hex(registry_impl_address));

            const auto registry_proxy_address_res = co_await deploy(
                    proxy_out_dir / "PTContractProxy.bin",
                    _genesis_address,
                    encodeAsArg(registry_impl_address),
                    DEFAULT_GAS_LIMIT,
                    0);

            if(!registry_proxy_address_res)
                co_return false;

            _registry_address = registry_proxy_address_res.value();
            spdlog::info("Registry proxy address: {}", evmc::hex(_registry_address));

            // The local registry publishes from the start: it imports a chain entity's replica
            // only when simulation needs one, and that never races a publication.
            if(!co_await execute(_genesis_address, _registry_address,
                   chain::constructSelector("openPublishing()"), DEFAULT_GAS_LIMIT, 0))
            {
                spdlog::error("Failed to open publishing on the local registry");
                co_return false;
            }
        }

        { // deploy the OriginRegistryView
            const auto compiled = co_await compileSource(
                "OriginRegistryView.sol", std::string(ORIGIN_REGISTRY_VIEW_SOURCE), "OriginRegistryView", out_dir / "origin-registry-view");
            if(!compiled)
            {
                spdlog::error("Failed to compile the OriginRegistryView: {}", compiled.error().message);
                co_return false;
            }
            std::istringstream code(evmc::hex(evmc::bytes_view{compiled->creation_code.data(), compiled->creation_code.size()}));
            const auto view_address = co_await deploy(code, _genesis_address, {}, DEFAULT_GAS_LIMIT, 0);
            if(!view_address) co_return false;
            _origin_registry_view_address = *view_address;
        }

        { // deploy runner implementation + proxy
            if(co_await compile(
                    contracts_dir / "runner" /  "Runner.sol",
                    out_dir / "runner", 
                    contracts_dir,
                    node_modules) == false)
            {
                spdlog::error("Failed to compile runner");
                co_return false;
            }
            
            spdlog::debug("Deploy runner implementation");
            const auto runner_impl_address_res = co_await deploy(
                    out_dir / "runner" / "Runner.bin", 
                    _genesis_address,
                    {}, 
                    DEFAULT_GAS_LIMIT, 
                    0);

            if(!runner_impl_address_res)
                co_return false;

            const auto runner_impl_address = runner_impl_address_res.value();
            spdlog::info("Runner implementation address: {}", evmc::hex(runner_impl_address));

            spdlog::debug("Deploy runner proxy");
            const auto runner_proxy_address_res = co_await deploy(
                    proxy_out_dir / "PTContractProxy.bin",
                    _genesis_address,
                    encodeAsArg(runner_impl_address),
                    DEFAULT_GAS_LIMIT,
                    0);

            if(!runner_proxy_address_res)
                co_return false;
        
            _runner_address = runner_proxy_address_res.value();
            spdlog::info("Runner proxy address: {}", evmc::hex(_runner_address));
        }

        co_return true;
    }

}
