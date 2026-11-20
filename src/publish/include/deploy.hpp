#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <asio.hpp>

#include "eth_client.hpp"
#include "manifest.hpp"
#include "signer.hpp"

namespace dcn::publish
{
    struct DeployConfig
    {
        // A provider's gas estimate is advisory; it is never authority to spend without a
        // limit of our own.
        std::uint64_t max_gas = 12'000'000;
        std::uint64_t max_fee_per_gas_wei = 200'000'000'000;   // 200 gwei
        std::uint64_t gas_limit_headroom_percent = 20;

        std::uint64_t receipt_deadline_ms = 120'000;
        std::uint64_t receipt_poll_interval_ms = 2'000;
    };

    /// Deploys an implementation of `contract` and a proxy that initializes it in its
    /// constructor, one transaction at a time, and returns `manifest` with that contract
    /// replaced by the new one and the signer as owner. The other contract is kept: it
    /// must verify against the manifest before anything is sent, and the signer must be
    /// its owner, since both proxies share one pinned upgrade owner. Deploying a registry
    /// also sets the deployment block and protocol identity; a runner can only be added
    /// to a manifest that has a registry. `manifest.chain_id` names the chain to sign for.
    /// The result is verified on chain before it is returned.
    asio::awaitable<std::expected<DeploymentManifest, std::string>> deployContract(
        const rpc::EthClient & client,
        const Signer & signer,
        PtContract contract,
        const std::filesystem::path & impl_bin,
        const std::filesystem::path & proxy_bin,
        DeploymentManifest manifest,
        DeployConfig config = {});

    /// Deploys an implementation of `contract` and points the manifest's proxy of it at
    /// that implementation with upgradeToAndCall, so its address stays the same. The live
    /// deployment must verify against the manifest before anything is sent, and the signer
    /// must be its upgrade owner. Returns the manifest pinning the new implementation. The
    /// new implementation must keep the storage layout of the one it replaces.
    /// Errors after submitting the upgrade carry the implementation and code hash needed
    /// to recover the manifest once the proxy's actual implementation is checked.
    asio::awaitable<std::expected<DeploymentManifest, std::string>> upgradeContract(
        const rpc::EthClient & client,
        const Signer & signer,
        PtContract contract,
        const std::filesystem::path & impl_bin,
        DeploymentManifest manifest,
        DeployConfig config = {});

    /// Opens publish on the manifest's registry (RegistryBase.openPublishing). One-way; the
    /// signer must own the deployment.
    asio::awaitable<std::expected<void, std::string>> openPublishing(
        const rpc::EthClient & client,
        const Signer & signer,
        const DeploymentManifest & manifest,
        DeployConfig config = {});

    struct RegistryImportConfig
    {
        chain::Address origin{};                       // the registry to import from
        std::int64_t from_block = 0;                   // first block scanned for its Added events
        std::optional<std::int64_t> snapshot_block{};  // the finalized head when unset
        std::int64_t log_batch_blocks = 10'000;
        std::size_t batch_size = 100;                  // entities per importEntities transaction
    };

    struct RegistryImportReport
    {
        std::int64_t snapshot_block = 0;
        std::size_t imported = 0;
        // Names the manifest's registry already maps to the same entity.
        std::size_t already_registered = 0;
        // One line per entity left out, with the reason.
        std::vector<std::string> excluded{};
    };

    /// Copies into the manifest's registry (RegistryBase.importEntities) every entry the
    /// registry `import.origin` of another PT protocol holds at the snapshot block, under the
    /// same kind, name, address and owner. The origin registry's protocolId() and
    /// protocolVersion() select how it is read (pt::originProtocols); an origin registry of
    /// any other protocol is refused. Candidates are the names it announced from
    /// `import.from_block` on; each is kept only when the origin registry still maps it at the
    /// snapshot. An entity is left out when it cannot be replayed exactly: its creation code
    /// cannot be recovered from its publication transaction and proven by its CREATE2 address,
    /// or, for a connector, one of the entities it pinned in its constructor cannot be,
    /// transitively. A name the manifest's registry already maps to the same entity is
    /// skipped, so the action can run again from a later snapshot before publishing opens.
    /// The signer must own the deployment.
    asio::awaitable<std::expected<RegistryImportReport, std::string>> importRegistry(
        const rpc::EthClient & client,
        const Signer & signer,
        const DeploymentManifest & manifest,
        RegistryImportConfig import,
        DeployConfig config = {});
}
