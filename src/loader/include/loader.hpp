#pragma once

#include <cstddef>
#include <fstream>
#include <optional>
#include <string>

#include "native.h"
#include <asio.hpp>
#include <spdlog/spdlog.h>

#include "pt.hpp"
#include "registry.hpp"
#include "parser.hpp"
#include "evm.hpp"
#include "chain.hpp"

namespace dcn::loader
{
    /// Removes compiler scratch from the entity build directories and definitions staged but
    /// never committed, once they are an hour old: younger ones may belong to another process
    /// using the same storage. Saved definitions are untouched; what cannot be removed is logged.
    void clearStorageScratch(const std::filesystem::path & storage_path);

    /// Identifies the complete PT Solidity source tree the server deploys from. Recorded
    /// in the deployment manifest; an artifact records only the sources it compiled.
    std::string ptSourceRevision(const std::filesystem::path & pt_path);

    /// An entity bound to one publication, and the bundle bytes whose hash is the publication's
    /// content hash. Canonical bundle bytes are retained before publication.
    struct PreparedPublication
    {
        pt::Publication publication{};
        // The account that sends the publication and becomes the entity's author.
        chain::Address author{};
        // A transformation or condition: the creation code the registry deploys with CREATE2.
        std::vector<std::uint8_t> creation_code{};
        // A connector: its definition, which names dependencies by address and is therefore
        // encoded against the registry it is published to (encodeConnectorDefinition).
        std::optional<Connector> connector{};
        std::string artifact_bytes{};
        std::string content_hash{};   // publication.content_hash as hex
        std::vector<pt::ArtifactDependency> dependencies{};         // connectors only
        pt::DependencyAddresses dependency_addresses;
        std::map<chain::Address, std::vector<std::uint8_t>> dependency_code;
        std::vector<std::uint8_t> connector_implementation_code;
    };

    /// The definition an entity was created with on this server, including its Solidity
    /// source, as retained in local storage. nullopt for an unknown or invalid name.
    std::optional<TransformationRecord> loadLocalTransformation(
        const std::filesystem::path & storage_path,
        const std::string & name);
    std::optional<ConditionRecord> loadLocalCondition(
        const std::filesystem::path & storage_path,
        const std::string & name);
    std::optional<ConnectorRecord> loadLocalConnector(
        const std::filesystem::path & storage_path,
        const std::string & name);

    /// Rebuilds the publication for a stored entity without deploying it, so it can be
    /// published to a registry on another chain.
    asio::awaitable<std::expected<PreparedPublication, pt::PTDeployError>> prepareTransformationPublication(
        evm::EVM & evm,
        TransformationRecord transformation,
        const std::filesystem::path & storage_path);
    asio::awaitable<std::expected<PreparedPublication, pt::PTDeployError>> prepareConditionPublication(
        evm::EVM & evm,
        ConditionRecord condition,
        const std::filesystem::path & storage_path);
    asio::awaitable<std::expected<PreparedPublication, pt::PTDeployError>> prepareConnectorPublication(
        evm::EVM & evm,
        ConnectorRecord connector,
        const std::filesystem::path & storage_path);

    /// Deploys the entity on the local EVM. With `creation_client` it is a creation: admitted
    /// by localStorageAdmission() for its author and that client (who asked, see
    /// server::clientKey; empty when no client did), and its definition is saved. With
    /// nullopt, the entity is rebuilt from a definition already stored.
    asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> deployConnector(
        evm::EVM & evm,
        registry::Registry & registry,
        ConnectorRecord connector,
        const std::filesystem::path & storage_path,
        std::optional<std::string> creation_client = std::string{});
    asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> deployTransformation(
        evm::EVM & evm,
        registry::Registry & registry,
        TransformationRecord transformation,
        const std::filesystem::path & storage_path,
        std::optional<std::string> creation_client = std::string{});
    asio::awaitable<std::expected<chain::Address, pt::PTDeployError>> deployCondition(
        evm::EVM & evm,
        registry::Registry & registry,
        ConditionRecord condition,
        const std::filesystem::path & storage_path,
        std::optional<std::string> creation_client = std::string{});

    asio::awaitable<bool> importJsonStorageToDatabase(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::filesystem::path & storage_path);

    /// Deploys the entity on the local EVM for runtime use, together with a connector's
    /// dependencies. A local entity is built from its retained definition. A chain entity is
    /// replayed from the creation code the chain deployed it from, as projected into the
    /// registry, following archived address pins rather than current dependency names.
    /// No compiler is involved and the chain is not contacted. On failure, `failure` receives
    /// the first reason a chain entity could not be deployed, naming the entity.
    asio::awaitable<bool> ensureTransformationDeployed(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        std::string * failure = nullptr);
    asio::awaitable<bool> ensureConditionDeployed(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        std::string * failure = nullptr);
    /// Returns the address the connector is selected at for its name in the local registry.
    asio::awaitable<std::optional<chain::Address>> ensureConnectorDeployed(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::string & name,
        const std::filesystem::path & storage_path,
        std::string * failure = nullptr);


    asio::awaitable<bool> loadStoredConnectors(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::filesystem::path & storage_path);
    asio::awaitable<bool> loadStoredConditions(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::filesystem::path & storage_path);
    asio::awaitable<bool> loadStoredTransformations(
        evm::EVM & evm,
        registry::Registry & registry,
        const std::filesystem::path & storage_path);
}
