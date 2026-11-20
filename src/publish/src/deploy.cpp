#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <string_view>
#include <sstream>

#include <spdlog/spdlog.h>

#include "chain.hpp"
#include "condition.hpp"
#include "connector.hpp"
#include "pt_reads.hpp"
#include "registry_events.hpp"
#include "transformation.hpp"
#include "publication.hpp"
#include "publisher.hpp"

#include "deploy.hpp"

namespace dcn::publish
{
    namespace
    {
        constexpr std::size_t MAX_CREATION_CODE_BYTES = 256 * 1024;

        std::expected<std::vector<std::uint8_t>, std::string> readCreationCode(
            const std::filesystem::path & path)
        {
            std::error_code ec;
            if(!std::filesystem::is_regular_file(path, ec) || ec)
            {
                return std::unexpected(std::format("missing compiled contract '{}'", path.string()));
            }

            std::ifstream input(path);
            if(!input.is_open())
            {
                return std::unexpected(std::format("cannot read '{}'", path.string()));
            }

            std::ostringstream buffer;
            buffer << input.rdbuf();
            std::string hex = buffer.str();
            std::erase_if(hex, [](const unsigned char c) { return std::isspace(c) != 0; });

            const auto bytes = evmc::from_hex(hex);
            if(!bytes || bytes->empty())
            {
                return std::unexpected(std::format("'{}' is not hex bytecode", path.string()));
            }
            if(bytes->size() > MAX_CREATION_CODE_BYTES)
            {
                return std::unexpected(std::format("'{}' exceeds the creation code limit", path.string()));
            }

            return std::vector<std::uint8_t>(bytes->begin(), bytes->end());
        }

        // Creation code followed by one ABI-encoded address constructor argument.
        std::vector<std::uint8_t> withAddressArg(std::vector<std::uint8_t> creation_code, const chain::Address & argument)
        {
            const std::vector<std::uint8_t> encoded = pt::abi::encodeTuple({pt::abi::addressComponent(argument)});
            creation_code.insert(creation_code.end(), encoded.begin(), encoded.end());
            return creation_code;
        }

        std::expected<chain::Address, std::string> deployedAddress(const rpc::TransactionReceipt & receipt)
        {
            const auto address = evmc::from_hex<chain::Address>(receipt.contract_address);
            if(!address || *address == chain::Address{})
            {
                return std::unexpected("deployment receipt carries no contract address");
            }
            return *address;
        }

        std::int64_t steadyNowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        // Sends transactions one after another from the operator account. The nonce is read
        // once and then advanced locally, so consecutive transactions never depend on a
        // provider's pending pool having caught up.
        class Deployer
        {
            public:
                Deployer(
                    const rpc::EthClient & client,
                    const Signer & signer,
                    const std::uint64_t chain_id,
                    const DeployConfig & config)
                    : _client(client)
                    , _signer(signer)
                    , _chain_id(chain_id)
                    , _config(config)
                    , _from(chain::addressToHex(signer.address()))
                {
                }

                asio::awaitable<std::expected<rpc::TransactionReceipt, std::string>> deploy(
                    std::vector<std::uint8_t> creation_code)
                {
                    co_return co_await _send(std::nullopt, std::move(creation_code));
                }

                asio::awaitable<std::expected<rpc::TransactionReceipt, std::string>> call(
                    const chain::Address to,
                    std::vector<std::uint8_t> data)
                {
                    co_return co_await _send(to, std::move(data));
                }

            private:
                asio::awaitable<std::expected<rpc::TransactionReceipt, std::string>> _send(
                    const std::optional<chain::Address> to,
                    std::vector<std::uint8_t> data)
                {
                    const std::string data_hex = chain::bytesToHex(data);
                    const std::optional<std::string> to_hex = to
                        ? std::optional<std::string>(chain::addressToHex(*to))
                        : std::nullopt;

                    const auto estimate = co_await _client.estimateGas(
                        _from,
                        to_hex ? std::optional<std::string_view>(*to_hex) : std::nullopt,
                        data_hex);
                    if(!estimate)
                    {
                        if(estimate.error().kind == rpc::RpcError::Kind::EXECUTION)
                        {
                            co_return std::unexpected(std::format(
                                "transaction would revert: {}",
                                estimate.error().data.empty()
                                    ? estimate.error().message
                                    : describeRevert(estimate.error().data)));
                        }
                        co_return std::unexpected(std::format("eth_estimateGas failed: {}", estimate.error().message));
                    }
                    if(*estimate > _config.max_gas)
                    {
                        co_return std::unexpected(std::format(
                            "gas estimate {} exceeds the configured maximum {}", *estimate, _config.max_gas));
                    }

                    const auto fees = co_await _client.feeEstimate();
                    if(!fees)
                    {
                        co_return std::unexpected(std::format("fee lookup failed: {}", fees.error().message));
                    }
                    if(fees->max_fee_per_gas > _config.max_fee_per_gas_wei)
                    {
                        co_return std::unexpected(std::format(
                            "network fee {} wei/gas is above the configured ceiling {} wei/gas",
                            fees->max_fee_per_gas,
                            _config.max_fee_per_gas_wei));
                    }

                    if(!_next_nonce)
                    {
                        const auto count = co_await _client.transactionCount(_from, rpc::BLOCK_TAG_PENDING);
                        if(!count)
                        {
                            co_return std::unexpected(std::format(
                                "eth_getTransactionCount failed: {}", count.error().message));
                        }
                        _next_nonce = *count;
                    }

                    const Transaction transaction{
                        .chain_id = _chain_id,
                        .nonce = *_next_nonce,
                        .max_priority_fee_per_gas = fees->max_priority_fee_per_gas,
                        .max_fee_per_gas = fees->max_fee_per_gas,
                        .gas_limit = std::min(
                            _config.max_gas,
                            *estimate + (*estimate * _config.gas_limit_headroom_percent) / 100),
                        .to = to,
                        .value = 0,
                        .data = std::move(data)
                    };

                    const auto raw = _signer.signTransaction(transaction);
                    if(!raw)
                    {
                        co_return std::unexpected(raw.error());
                    }
                    const std::string tx_hash = transactionHash(*raw);

                    const auto sent = co_await _client.sendRawTransaction(*raw);
                    if(!sent && !rpc::isAlreadyKnown(sent.error()))
                    {
                        // The nonce may have been consumed elsewhere; read it again next time.
                        _next_nonce.reset();
                        co_return std::unexpected(std::format(
                            "eth_sendRawTransaction failed: {}", sent.error().message));
                    }
                    ++*_next_nonce;

                    const auto receipt = co_await _awaitReceipt(tx_hash);
                    if(!receipt) co_return std::unexpected(receipt.error());
                    if(!receipt->success)
                    {
                        co_return std::unexpected(std::format("transaction {} reverted", tx_hash));
                    }
                    co_return *receipt;
                }

                asio::awaitable<std::expected<rpc::TransactionReceipt, std::string>> _awaitReceipt(
                    const std::string & tx_hash) const
                {
                    const std::int64_t deadline = steadyNowMs() + static_cast<std::int64_t>(_config.receipt_deadline_ms);
                    asio::steady_timer timer(co_await asio::this_coro::executor);

                    while(true)
                    {
                        const auto receipt = co_await _client.transactionReceipt(tx_hash);
                        if(receipt && receipt->has_value())
                        {
                            co_return **receipt;
                        }
                        if(!receipt && !receipt.error().retryable())
                        {
                            co_return std::unexpected(std::format(
                                "receipt lookup for {} failed: {}", tx_hash, receipt.error().message));
                        }
                        if(steadyNowMs() >= deadline)
                        {
                            co_return std::unexpected(std::format(
                                "no receipt for {} before the deadline; the transaction outcome is unknown", tx_hash));
                        }

                        timer.expires_after(std::chrono::milliseconds(_config.receipt_poll_interval_ms));
                        std::error_code wait_ec;
                        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, wait_ec));
                    }
                }

                const rpc::EthClient & _client;
                const Signer & _signer;
                std::uint64_t _chain_id;
                DeployConfig _config;
                std::string _from;
                std::optional<std::uint64_t> _next_nonce;
        };

        asio::awaitable<std::expected<std::string, std::string>> implementationCodeHash(
            const rpc::EthClient & client,
            const chain::Address implementation,
            const std::string_view label)
        {
            const auto code_hash = co_await rpc::readCodeHash(client, chain::addressToHex(implementation));
            if(!code_hash || !code_hash->has_value())
            {
                co_return std::unexpected(std::format("deployed {} implementation has no code", label));
            }
            co_return **code_hash;
        }

        std::vector<std::uint8_t> upgradeToAndCallData(const chain::Address & implementation)
        {
            std::vector<std::uint8_t> data = chain::constructSelector("upgradeToAndCall(address,bytes)");
            const std::vector<std::uint8_t> arguments = pt::abi::encodeTuple({
                pt::abi::addressComponent(implementation),
                pt::abi::bytesComponent({})});
            data.insert(data.end(), arguments.begin(), arguments.end());
            return data;
        }

        // Both proxies of a deployment share one pinned upgrade owner, so only that
        // account may change a deployment that already has contracts.
        std::expected<void, std::string> requireOwner(const Signer & signer, const DeploymentManifest & manifest)
        {
            const std::string signer_address = chain::addressToHex(signer.address());
            if(signer_address != manifest.owner)
            {
                return std::unexpected(std::format(
                    "the signing account {} is not the deployment owner {}", signer_address, manifest.owner));
            }
            return {};
        }

        // The manifest fields describing one contract.
        struct ContractFields
        {
            std::string & proxy;
            std::string & impl;
            std::string & impl_code_hash;
            std::string & tx;
        };

        ContractFields fieldsOf(DeploymentManifest & manifest, const PtContract contract)
        {
            if(contract == PtContract::REGISTRY)
            {
                return {manifest.registry, manifest.registry_impl, manifest.registry_impl_code_hash, manifest.registry_tx};
            }
            return {manifest.runner, manifest.runner_impl, manifest.runner_impl_code_hash, manifest.runner_tx};
        }
    }

    asio::awaitable<std::expected<DeploymentManifest, std::string>> deployContract(
        const rpc::EthClient & client,
        const Signer & signer,
        const PtContract contract,
        const std::filesystem::path & impl_bin,
        const std::filesystem::path & proxy_bin,
        DeploymentManifest manifest,
        DeployConfig config)
    {
        const std::string_view label = contractLabel(contract);
        const PtContract other = contract == PtContract::REGISTRY ? PtContract::RUNNER : PtContract::REGISTRY;

        if(contract == PtContract::RUNNER && manifest.registry.empty())
        {
            co_return std::unexpected("a runner can only be added to a deployment that has a registry");
        }
        if(!fieldsOf(manifest, other).proxy.empty())
        {
            if(const auto owner = requireOwner(signer, manifest); !owner) co_return std::unexpected(owner.error());

            // The contract that stays must be the one the manifest describes before gas is
            // spent on a deployment around it.
            const auto current = co_await verifyContract(client, manifest, other);
            if(!current)
            {
                co_return std::unexpected(std::format(
                    "the current {} does not match the manifest: {}", contractLabel(other), current.error()));
            }
        }

        auto impl_code = readCreationCode(impl_bin);
        if(!impl_code) co_return std::unexpected(impl_code.error());

        auto proxy_code = readCreationCode(proxy_bin);
        if(!proxy_code) co_return std::unexpected(proxy_code.error());

        Deployer deployer(client, signer, manifest.chain_id, config);

        spdlog::info("Deploying PT {} implementation...", label);
        const auto impl_receipt = co_await deployer.deploy(std::move(*impl_code));
        if(!impl_receipt) co_return std::unexpected(impl_receipt.error());
        const auto impl = deployedAddress(*impl_receipt);
        if(!impl) co_return std::unexpected(impl.error());

        spdlog::info("Deploying PT {} proxy...", label);
        const auto proxy_receipt = co_await deployer.deploy(withAddressArg(std::move(*proxy_code), *impl));
        if(!proxy_receipt) co_return std::unexpected(proxy_receipt.error());
        const auto proxy = deployedAddress(*proxy_receipt);
        if(!proxy) co_return std::unexpected(proxy.error());

        const auto impl_hash = co_await implementationCodeHash(client, *impl, label);
        if(!impl_hash) co_return std::unexpected(impl_hash.error());

        const ContractFields fields = fieldsOf(manifest, contract);
        fields.proxy = chain::addressToHex(*proxy);
        fields.impl = chain::addressToHex(*impl);
        fields.impl_code_hash = *impl_hash;
        fields.tx = proxy_receipt->tx_hash;
        manifest.owner = chain::addressToHex(signer.address());
        if(contract == PtContract::REGISTRY)
        {
            // Events can only exist from the block the registry proxy was created in.
            manifest.deployment_block = proxy_receipt->block_number;
            manifest.protocol_id = rpc::ptProtocolId();
            manifest.protocol_version = rpc::PT_PROTOCOL_VERSION;
        }

        // The manifest is only worth persisting if the deployment it describes verifies.
        const auto verified = co_await verifyDeployment(client, manifest);
        if(!verified)
        {
            co_return std::unexpected(std::format(
                "{} {} (implementation {}) was deployed but failed verification: {}",
                label, fields.proxy, fields.impl, verified.error()));
        }

        spdlog::info("PT {} {} deployed, delegating to {}", label, fields.proxy, fields.impl);
        co_return manifest;
    }

    asio::awaitable<std::expected<DeploymentManifest, std::string>> upgradeContract(
        const rpc::EthClient & client,
        const Signer & signer,
        const PtContract contract,
        const std::filesystem::path & impl_bin,
        DeploymentManifest manifest,
        DeployConfig config)
    {
        if(manifest.protocol_version != rpc::PT_PROTOCOL_VERSION)
        {
            co_return std::unexpected("a protocol version change requires a fresh deployment; proxy storage cannot be reused");
        }
        const std::string_view label = contractLabel(contract);
        const ContractFields fields = fieldsOf(manifest, contract);
        if(fields.proxy.empty())
        {
            co_return std::unexpected(std::format("the manifest has no {} to upgrade", label));
        }
        if(const auto owner = requireOwner(signer, manifest); !owner) co_return std::unexpected(owner.error());
        const auto proxy = evmc::from_hex<chain::Address>(fields.proxy);
        if(!proxy)
        {
            co_return std::unexpected(std::format("the manifest {} address '{}' is invalid", label, fields.proxy));
        }

        auto impl_code = readCreationCode(impl_bin);
        if(!impl_code) co_return std::unexpected(impl_code.error());

        // The proxy about to be upgraded must be the one the manifest describes.
        const auto current = co_await verifyDeployment(client, manifest);
        if(!current)
        {
            co_return std::unexpected(std::format(
                "the current deployment does not match the manifest: {}", current.error()));
        }

        Deployer deployer(client, signer, manifest.chain_id, config);

        spdlog::info("Deploying PT {} implementation...", label);
        const auto impl_receipt = co_await deployer.deploy(std::move(*impl_code));
        if(!impl_receipt) co_return std::unexpected(impl_receipt.error());
        const auto impl = deployedAddress(*impl_receipt);
        if(!impl) co_return std::unexpected(impl.error());

        const auto impl_hash = co_await implementationCodeHash(client, *impl, label);
        if(!impl_hash) co_return std::unexpected(impl_hash.error());

        fields.impl = chain::addressToHex(*impl);
        fields.impl_code_hash = *impl_hash;

        // The proxy is only pointed at code that identifies as this PT protocol; protocolId()
        // and protocolVersion() are pure, so the implementation answers them directly.
        const auto identity = co_await rpc::readPtIdentity(client, fields.impl);
        if(!identity || identity->protocol_id != rpc::ptProtocolId()
           || identity->protocol_version != rpc::PT_PROTOCOL_VERSION)
        {
            co_return std::unexpected(std::format(
                "the new {} implementation {} does not identify as PT protocol version {}; the proxy was not upgraded",
                label, fields.impl, rpc::PT_PROTOCOL_VERSION));
        }

        const std::string recovery = std::format(
            "{} {}: verify the proxy implementation before retrying; if it is {}, "
            "recover the manifest by setting {}_impl={} and {}_impl_code_hash={}",
            label, fields.proxy, fields.impl, label, fields.impl, label, fields.impl_code_hash);

        spdlog::info("Upgrading PT {} proxy {}...", label, fields.proxy);
        const auto upgraded = co_await deployer.call(*proxy, upgradeToAndCallData(*impl));
        if(!upgraded) co_return std::unexpected(std::format("{}; {}", upgraded.error(), recovery));

        const auto verified = co_await verifyDeployment(client, manifest);
        if(!verified)
        {
            co_return std::unexpected(std::format(
                "upgrade transaction {} succeeded but verification failed: {}; {}",
                upgraded->tx_hash, verified.error(), recovery));
        }

        spdlog::info("PT {} {} now delegates to {}", label, fields.proxy, fields.impl);
        co_return manifest;
    }

    namespace
    {
        // Why the entity at `entity`, deployed by the registry `origin` of `protocol`, cannot be
        // replayed exactly; nullopt when it can. Memoized by address in `verdicts`. A transient
        // RPC failure aborts the import instead.
        asio::awaitable<std::expected<std::optional<std::string>, std::string>> unreplayable(
            const rpc::EthClient & client,
            const pt::OriginProtocol & protocol,
            const chain::Address & origin,
            const pt::EntityKind kind,
            const std::string & name,
            const chain::Address & entity,
            const std::int64_t snapshot,
            std::map<chain::Address, std::optional<std::string>> & verdicts,
            const unsigned depth)
        {
            using Verdict = std::optional<std::string>;
            if(const auto known = verdicts.find(entity); known != verdicts.end()) co_return known->second;
            if(depth > 32) co_return Verdict{"its pins nest too deep"};

            Verdict verdict;
            const auto recovered = co_await rpc::recoverOriginPublication(client, protocol, origin, kind, name, entity, snapshot);
            if(!recovered && recovered.error().retryable())
            {
                co_return std::unexpected(std::format("recovering {} failed: {}", chain::addressToHex(entity), recovered.error().message));
            }
            if(!recovered) verdict = std::format("its publication cannot be read: {}", recovered.error().message);
            else if(!*recovered) verdict = "its publication is not found (a node without historical state cannot locate it)";
            else if(!(**recovered).creation_code)
            {
                verdict = "its creation code cannot be recovered (published through a relay that builds the call on chain)";
            }
            else if(kind == pt::EntityKind::CONNECTOR)
            {
                const auto definition = protocol.connectorDefinition((**recovered).location.data_hex, (**recovered).location.topics);
                if(!definition)
                {
                    verdict = "its definition cannot be decoded from its announcement";
                }
                else
                {
                    const auto pins = co_await rpc::readConnectorPins(client, protocol, entity, definition->connector(), snapshot);
                    if(!pins && pins.error().retryable())
                    {
                        co_return std::unexpected(std::format(
                            "reading the pins of {} failed: {}", chain::addressToHex(entity), pins.error().message));
                    }
                    if(!pins) verdict = std::format("its pins cannot be read: {}", pins.error().message);
                    else for(const pt::DependencyPin & pin : *pins)
                    {
                        const auto pinned = co_await unreplayable(
                            client, protocol, origin, pin.kind, pin.name, pin.address, snapshot, verdicts, depth + 1);
                        if(!pinned) co_return std::unexpected(pinned.error());
                        if(*pinned)
                        {
                            verdict = std::format("it pins {} '{}' at {}, which cannot be replayed: {}",
                                pt::entityKindName(pin.kind), pin.name, chain::addressToHex(pin.address), **pinned);
                            break;
                        }
                    }
                }
            }
            verdicts[entity] = verdict;
            co_return verdict;
        }
    }

    asio::awaitable<std::expected<void, std::string>> openPublishing(
        const rpc::EthClient & client,
        const Signer & signer,
        const DeploymentManifest & manifest,
        DeployConfig config)
    {
        if(const auto owner = requireOwner(signer, manifest); !owner) co_return std::unexpected(owner.error());
        const auto registry = evmc::from_hex<chain::Address>(manifest.registry);
        if(!registry) co_return std::unexpected("the manifest has no registry");

        Deployer deployer(client, signer, manifest.chain_id, config);
        const auto receipt = co_await deployer.call(*registry, chain::constructSelector("openPublishing()"));
        if(!receipt) co_return std::unexpected(std::format("opening publishing failed: {}", receipt.error()));
        spdlog::info("Publishing is open on registry {}", manifest.registry);
        co_return std::expected<void, std::string>{};
    }

    asio::awaitable<std::expected<RegistryImportReport, std::string>> importRegistry(
        const rpc::EthClient & client,
        const Signer & signer,
        const DeploymentManifest & manifest,
        RegistryImportConfig import,
        DeployConfig config)
    {
        if(const auto owner = requireOwner(signer, manifest); !owner) co_return std::unexpected(owner.error());
        const auto registry = evmc::from_hex<chain::Address>(manifest.registry);
        if(!registry) co_return std::unexpected("the manifest has no registry");
        if(import.log_batch_blocks <= 0 || import.batch_size == 0) co_return std::unexpected("the import batch sizes must be positive");
        const std::string origin_hex = chain::addressToHex(import.origin);

        const auto identified = co_await rpc::identifyOriginProtocol(client, origin_hex);
        if(!identified) co_return std::unexpected(identified.error());
        const pt::OriginProtocol & protocol = **identified;

        RegistryImportReport report;
        if(import.snapshot_block)
        {
            report.snapshot_block = *import.snapshot_block;
        }
        else
        {
            const auto finalized = co_await client.blockByTag(rpc::BLOCK_TAG_FINALIZED);
            if(!finalized || !*finalized) co_return std::unexpected("cannot read the finalized block");
            report.snapshot_block = (**finalized).number;
        }
        const std::int64_t snapshot = report.snapshot_block;
        const std::string tag = chain::toHexQuantity(snapshot);
        spdlog::info("Importing the entries of {} registry {} at block {}", protocol.label(), origin_hex, snapshot);

        // The last announcement of each name, which is the one a surviving entry comes from.
        struct Candidate
        {
            pt::EntityKind kind;
            std::string name;
            std::int64_t block = 0;
            std::int64_t log_index = 0;
        };
        std::map<std::pair<pt::EntityKind, std::string>, Candidate> latest;
        for(std::int64_t from = import.from_block; from <= snapshot; from += import.log_batch_blocks)
        {
            const rpc::LogFilter filter{
                .from_block = from,
                .to_block = std::min(snapshot, from + import.log_batch_blocks - 1),
                .address = origin_hex,
                .topic0 = protocol.announcement_topics};
            const auto logs = co_await client.getLogs(filter);
            if(!logs) co_return std::unexpected(std::format("reading the announcements of {} failed: {}", origin_hex, logs.error().message));
            for(const nlohmann::json & log : *logs)
            {
                const auto data = log.find("data");
                const auto topics = log.find("topics");
                const auto block = log.find("blockNumber");
                const auto index = log.find("logIndex");
                if(data == log.end() || topics == log.end() || block == log.end() || index == log.end()
                   || !data->is_string() || !topics->is_array() || !block->is_string() || !index->is_string())
                {
                    continue;
                }
                std::vector<std::string> topic_list;
                for(const nlohmann::json & topic : *topics)
                {
                    if(topic.is_string()) topic_list.push_back(chain::normalizeHex(topic.get<std::string>()));
                }
                const auto announced = protocol.announced(data->get<std::string>(), topic_list);
                const auto block_number = parse::parseHexQuantity(block->get<std::string>());
                const auto log_index = parse::parseHexQuantity(index->get<std::string>());
                if(!announced || !block_number || !log_index) continue;
                Candidate candidate{.kind = announced->kind, .name = announced->name, .block = *block_number, .log_index = *log_index};
                auto [entry, inserted] = latest.try_emplace(std::pair(announced->kind, announced->name), candidate);
                if(!inserted && std::pair(entry->second.block, entry->second.log_index) < std::pair(candidate.block, candidate.log_index))
                {
                    entry->second = candidate;
                }
            }
        }
        std::vector<Candidate> ordered;
        for(auto & [key, candidate] : latest) ordered.push_back(std::move(candidate));
        std::ranges::sort(ordered, [](const Candidate & a, const Candidate & b)
        {
            return std::pair(a.block, a.log_index) < std::pair(b.block, b.log_index);
        });

        std::map<chain::Address, std::optional<std::string>> verdicts;
        std::vector<pt::abi::Component> entries;
        for(const Candidate & candidate : ordered)
        {
            const std::string label = std::format("{} '{}'", pt::entityKindName(candidate.kind), candidate.name);
            const auto origin_entry = co_await rpc::readOriginEntry(client, protocol, origin_hex, candidate.kind, candidate.name, tag);
            if(!origin_entry) co_return std::unexpected(std::format("reading {} failed: {}", label, origin_entry.error().message));
            if(!*origin_entry) continue;
            const std::string & address = (**origin_entry).entity_address;
            const auto entity = evmc::from_hex<chain::Address>(address);
            const auto owner_address = evmc::from_hex<chain::Address>((**origin_entry).owner);
            if(!entity || !owner_address) co_return std::unexpected(std::format("{} has a malformed entry", label));

            const auto verdict = co_await unreplayable(
                client, protocol, import.origin, candidate.kind, candidate.name, *entity, snapshot, verdicts, 0);
            if(!verdict) co_return std::unexpected(verdict.error());
            if(*verdict)
            {
                report.excluded.push_back(std::format("{} at {}: {}", label, address, **verdict));
                continue;
            }

            const auto existing = co_await rpc::readRegistryEntry(client, manifest.registry, candidate.kind, candidate.name);
            if(!existing) co_return std::unexpected(std::format("reading {} in {} failed: {}", label, manifest.registry, existing.error().message));
            if(*existing)
            {
                if(chain::normalizeHex((**existing).entity_address) == chain::normalizeHex(address)) ++report.already_registered;
                else report.excluded.push_back(std::format("{} at {}: the name maps to {} in {}",
                    label, address, (**existing).entity_address, manifest.registry));
                continue;
            }

            entries.push_back(pt::abi::Component{.dynamic = true, .data = pt::abi::encodeTuple({
                pt::abi::uintComponent(static_cast<std::uint64_t>(candidate.kind)),
                pt::abi::stringComponent(candidate.name),
                pt::abi::addressComponent(*entity),
                pt::abi::addressComponent(*owner_address),
                pt::abi::addressComponent(import.origin)})});
        }

        Deployer deployer(client, signer, manifest.chain_id, config);
        for(std::size_t first = 0; first < entries.size(); first += import.batch_size)
        {
            const std::size_t last = std::min(entries.size(), first + import.batch_size);
            const std::vector<pt::abi::Component> batch(entries.begin() + static_cast<std::ptrdiff_t>(first),
                entries.begin() + static_cast<std::ptrdiff_t>(last));
            std::vector<std::uint8_t> data = chain::constructSelector("importEntities((uint8,string,address,address,address)[])");
            const std::vector<std::uint8_t> arguments = pt::abi::encodeTuple({pt::abi::arrayComponent(batch)});
            data.insert(data.end(), arguments.begin(), arguments.end());
            const auto receipt = co_await deployer.call(*registry, std::move(data));
            if(!receipt)
            {
                co_return std::unexpected(std::format("importing entities {} to {} of {} failed after {} were imported: {}",
                    first + 1, last, entries.size(), report.imported, receipt.error()));
            }
            report.imported += last - first;
            spdlog::info("Imported {} of {} entities of {}", report.imported, entries.size(), protocol.label());
        }
        co_return report;
    }
}
