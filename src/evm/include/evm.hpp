#pragma once

#include <array>
#include <chrono>
#include <map>
#include <string_view>
#include <cstddef>
#include <cstdint>
#include <string>
#include <cstring>
#include <filesystem>
#include <vector>
#include <expected>
#include <fstream>
#include <istream>
#include <optional>

// Undefine the conflicting macro
#ifdef interface
    #undef interface
#endif

#include <evmc/evmc.h>
#include <evmc/evmc.hpp>
#include <evmc/mocked_host.hpp>

#include <evmc/hex.hpp>

#include <evmone/evmone.h>

#ifndef interface
    #define interface __STRUCT__
#endif

#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include "absl_containers.hpp"

#include "async.hpp"
#include "crypto.hpp"
#include "chain.hpp"

#include "evm_storage.hpp"
#include "evm_formatter.hpp"
#include "temporary_directory.hpp"

namespace dcn::evm
{
    /// The one set of solc settings every contract is compiled with and every artifact records.
    struct CompilerSettings
    {
        std::string_view evm_version;
        bool optimizer = true;
        std::uint32_t optimizer_runs = 200;
        bool via_ir = true;
        /// Whether solc appends the CBOR metadata trailer to the bytecode.
        bool cbor_metadata = false;
    };

    inline constexpr CompilerSettings SOLC_SETTINGS{
        .evm_version = "shanghai",
        .optimizer = true,
        .optimizer_runs = 200,
        .via_ir = true,
        .cbor_metadata = false};

    /// Upper bound on one solc run; a compilation still running then is killed.
    inline constexpr std::chrono::seconds SOLC_TIMEOUT{120};

    /// Memory one solc run of user source may use, together with what it starts.
    inline constexpr std::size_t SOLC_MEMORY_LIMIT = 4ULL * 1024 * 1024 * 1024;

    /// Largest compiler output file read back: bytecode, metadata, syntax tree.
    inline constexpr std::uintmax_t SOLC_OUTPUT_LIMIT = 16 * 1024 * 1024;

    struct CompileError
    {
        enum class Kind : std::uint8_t
        {
            // solc ran and did not build the contract: compiler errors, a crash, no usable
            // output or SOLC_TIMEOUT. The same source fails the same way again.
            REJECTED,
            // The compilation could not be carried out here: the work directory, the source
            // file or the solc process could not be set up. Worth retrying.
            FAILED
        };

        Kind kind = Kind::FAILED;
        std::string message;
    };

    struct CompiledContract
    {
        std::vector<std::uint8_t> creation_code;
        std::vector<std::uint8_t> runtime_code;

        // Every source unit the compilation read, by stable unit name, with the keccak256
        // solc recorded for it in the contract metadata.
        std::map<std::string, std::string> sources{};

        // solc's compact JSON syntax tree of the compiled source unit itself, when
        // compileSource was asked for it; null otherwise.
        nlohmann::json ast{};
    };

    class EVM
    {
    public:
        using EmittedLogRecord = EVMStorage::EmittedLogRecord;

        EVM(asio::io_context & io_context, evmc_revision rev, std::filesystem::path solc_path, std::filesystem::path pt_path);
        ~EVM();

        EVM(const EVM&) = delete;
        EVM& operator=(const EVM&) = delete;

        EVM(EVM&&) = delete;
        EVM& operator=(EVM&&) = delete;

        asio::awaitable<bool> addAccount(chain::Address address, std::uint64_t initial_gas) noexcept;
        asio::awaitable<bool> setGas(chain::Address address, std::uint64_t gas) noexcept;

        // Compiles one file with SOLC_SETTINGS. solc runs on a dedicated thread, one
        // compilation at a time, so the io_context keeps serving while it works.
        asio::awaitable<bool> compile(std::filesystem::path code_path,
                std::filesystem::path out_dir,
                std::filesystem::path base_path = {},
                std::filesystem::path include_path = {}) const noexcept;

        // Compiles `source` as the source unit `unit_name` against the PT sources and returns
        // `contract_name`'s code. The unit sits on an include path, so its name carries no
        // machine-specific directory: the bytecode metadata, and with it the bytecode, is
        // the same wherever the source is compiled. With `syntax_tree`, the unit's syntax tree
        // is returned too.
        asio::awaitable<std::expected<CompiledContract, CompileError>> compileSource(
                std::string unit_name,
                std::string source,
                std::string contract_name,
                std::filesystem::path work_dir,
                bool syntax_tree = false) const;

        // Exact compiler version, e.g. "0.8.30+commit.73712a01"; empty when it could not be read.
        const std::string & solcVersion() const;

        // The connector implementation every connector clones, from the compilation of this EVM's Registry.
        std::expected<CompiledContract, CompileError> connectorContract() const;

        asio::awaitable<std::expected<chain::Address, chain::DeployError>> deploy(  
                    std::istream & code_stream, 
                    chain::Address sender,
                    std::vector<std::uint8_t> constructor_args,
                    std::uint64_t gas_limit,
                    std::uint64_t value) noexcept;

        asio::awaitable<std::expected<chain::Address, chain::DeployError>> deploy(
                    std::filesystem::path code_path,    
                    chain::Address sender,
                    std::vector<uint8_t> constructor_args,
                    std::uint64_t gas_limit,
                    std::uint64_t value) noexcept;

        asio::awaitable<std::expected<std::vector<std::uint8_t>, chain::ExecuteError>> execute(
                    chain::Address sender,
                    chain::Address recipient, 
                    std::vector<std::uint8_t> input_bytes,
                    std::uint64_t gas_limit,
                    std::uint64_t value) noexcept;

        struct Call
        {
            chain::Address sender;
            chain::Address recipient;
            std::vector<std::uint8_t> input;
            std::uint64_t gas_limit = 0;
            std::uint64_t value = 0;
        };

        // Runs `calls` in order in one step of the EVM strand: no other call or deployment
        // changes state between them. A failed call does not stop the ones after it.
        asio::awaitable<std::vector<std::expected<std::vector<std::uint8_t>, chain::ExecuteError>>> executeAll(
                    std::vector<Call> calls) noexcept;

        asio::awaitable<std::vector<EmittedLogRecord>> getLogsSince(std::uint64_t after_seq, std::size_t limit) noexcept;
        asio::awaitable<std::int64_t> getHeadBlockNumber() noexcept;

        // keccak256 of the code at `address`; zero when it has none.
        asio::awaitable<evmc::bytes32> getCodeHash(chain::Address address) noexcept;

        // The code at `address`; empty when it has none.
        asio::awaitable<std::vector<std::uint8_t>> getCode(chain::Address address) noexcept;

        // Deploys verified, stateless PT creation code once per code hash.
        asio::awaitable<std::optional<chain::Address>> deployReplica(std::vector<std::uint8_t> creation_code);
        // Registers a verified replica in the in-process registry, without publishing an event.
        asio::awaitable<bool> registerReplica(std::uint8_t kind, std::string name, chain::Address entity, chain::Address author);

        chain::Address getRegistryAddress() const;
        chain::Address getRunnerAddress() const;
        // The account that deployed the PT contracts: the local registry's owner.
        chain::Address getGenesisAddress() const;

        const std::filesystem::path & getSolcPath() const;
        const std::filesystem::path & getPTPath() const;

        // Where this instance compiled the PT contracts it deployed at startup: a directory
        // of its own, so EVM instances sharing one PT path never touch each other's output.
        const std::filesystem::path & getPTOutPath() const;

    protected:
        asio::awaitable<bool> loadPT();

    private:
        // Runs one call; the caller is on `_strand`.
        std::expected<std::vector<std::uint8_t>, chain::ExecuteError> _call(const Call & call) noexcept;

        asio::strand<asio::io_context::executor_type> _strand;
        
        evmc::VM _vm;
        evmc_revision _rev;

        std::filesystem::path _solc_path;
        std::filesystem::path _pt_path;
        // Removed with the EVM, after ~EVM has stopped the compile pool that writes into it.
        utils::TemporaryDirectory _pt_out;
        std::string _solc_version;

        mutable asio::thread_pool _compile_pool{1};

        EVMStorage _storage;
        
        chain::Address _genesis_address;
        chain::Address _console_log_address;

        chain::Address _registry_address;
        chain::Address _runner_address;
        std::map<evmc::bytes32, chain::Address> _replicas;
    };

    asio::awaitable<std::expected<std::vector<std::uint8_t>, chain::ExecuteError>> fetchOwner(EVM & evm, const chain::Address & address);

    template<class T>
    std::vector<std::uint8_t> encodeAsArg(const T & val);

    template<>
    std::vector<std::uint8_t> encodeAsArg<chain::Address>(const chain::Address & address);

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::uint32_t>(const std::uint32_t & value);

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::vector<std::uint32_t>>(const std::vector<std::uint32_t> & vec);

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::vector<std::tuple<std::uint32_t, std::uint32_t>>>(const std::vector<std::tuple<std::uint32_t, std::uint32_t>>& vec);

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>>>(const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>>& vec);

    template<>
    std::vector<std::uint8_t> encodeAsArg<std::string>(const std::string& str);
}
