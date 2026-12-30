#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <asio.hpp>

#include "artifact.hpp"
#include "connector.hpp"
#include "eth_client.hpp"
#include "events_ingest.hpp"
#include "publication.hpp"

#include "manifest.hpp"

namespace dcn::publish
{
    struct PublisherConfig
    {
        std::uint64_t gas_limit_headroom_percent = 20;
    };

    struct PublishError
    {
        enum class Kind : std::uint8_t
        {
            INVALID,    // the request cannot produce a valid publication
            CONFLICT,   // the target registry holds something else under this name or a dependency's
            REVERTED,   // the transaction reverts, before or after it was mined
            FORBIDDEN,  // the transaction is signed by an account other than the entity author
            PENDING,    // the transaction is not mined yet; outcome unknown
            UPSTREAM    // provider or durable storage failure
        };

        Kind kind = Kind::UPSTREAM;
        std::string message{};
        std::string tx_hash{};

        // Connector dependencies absent from, or different on, the target registry.
        std::vector<std::string> missing{};
        std::vector<std::string> mismatched{};
    };

    struct PublishResult
    {
        std::string tx_hash{};
        std::string entity_address{};
        std::int64_t block_number = 0;
        std::string author{};
        std::string content_hash{};
        // True when the registry already held this exact publication.
        bool already_published = false;
    };

    /// Everything the registry needs for one entity, built by the loader from the entity's
    /// local definition.
    struct PublicationRequest
    {
        pt::Publication publication;
        // The account that sends the publication and becomes the entity's author.
        chain::Address author{};
        // A transformation or condition: the creation code the registry deploys.
        std::vector<std::uint8_t> creation_code;
        // A connector: its definition, encoded against the target registry by prepare().
        std::optional<Connector> connector;
        std::vector<pt::ArtifactDependency> dependencies;       // connectors only
        pt::DependencyAddresses dependency_addresses;
        std::map<chain::Address, std::vector<std::uint8_t>> dependency_code;
        std::vector<std::uint8_t> connector_implementation_code;
    };

    /// What an offline signer needs beyond PreparedTransaction's fields to produce the
    /// raw type-2 transaction Publisher::send accepts. A browser wallet fills these in
    /// itself.
    struct SigningFields
    {
        std::uint64_t nonce = 0;   // the author's pending account nonce
        std::uint64_t max_fee_per_gas = 0;
        std::uint64_t max_priority_fee_per_gas = 0;
    };

    /// The transaction the author's wallet sends. The author pays for it, and the registry
    /// makes the sender the entity's author.
    struct PreparedTransaction
    {
        std::string from;
        std::string to;
        std::string data;
        std::uint64_t chain_id = 0;
        std::uint64_t gas = 0;

        std::string entity_address;   // deterministic CREATE2 address
        std::string content_hash;

        // Present when the publication was prepared for relay through send().
        std::optional<SigningFields> signing;
    };

    /// Identifies the publication a confirmation request is about.
    struct PublicationClaim
    {
        pt::EntityKind kind = pt::EntityKind::TRANSFORMATION;
        std::string name;
        chain::Address author{};
        std::string content_hash;
    };

    /// Prepares publications for the author's wallet and confirms them from the mined
    /// receipt. It holds no key: users pay for their own publications.
    class Publisher
    {
        public:
            Publisher(
                std::shared_ptr<rpc::EthClient> client,
                DeploymentManifest manifest,
                PublisherConfig config = {});

            const DeploymentManifest & manifest() const;
            const chain::Address & registryAddress() const;

            /// The registry's current answer for this name: nullopt when free, the existing
            /// publication when it is this exact one sent by `author`, CONFLICT when it is
            /// something else, or this one sent by another account, which then holds the name.
            asio::awaitable<std::expected<std::optional<PublishResult>, PublishError>> findPublished(
                const pt::Publication & publication, const chain::Address & author) const;

            /// Checks dependencies, predicts the entity's CREATE2 address, and returns the
            /// transaction to send. With `relay`, also returns the account nonce
            /// and fees an offline signer needs.
            asio::awaitable<std::expected<PreparedTransaction, PublishError>> prepare(
                PublicationRequest request,
                bool relay = false) const;

            /// Broadcasts a publication transaction the author signed offline, once it is
            /// proven to be `request.author` calling the configured registry with exactly the
            /// calldata prepare() builds for `request`, and a dry run shows it would not revert.
            /// Returns the transaction hash. A transaction the provider already holds is not an
            /// error, so a retried request is harmless. The author pays for it; the server only
            /// forwards it.
            asio::awaitable<std::expected<std::string, PublishError>> send(
                PublicationRequest request,
                std::string raw_tx) const;

            /// Looks the author's transaction up once and confirms it registered exactly this
            /// publication; PENDING while it is unmined. Repeating the call is the status
            /// operation.
            asio::awaitable<std::expected<PublishResult, PublishError>> confirm(
                PublicationClaim claim,
                std::string tx_hash) const;

        private:
            /// The registry call that publishes `request`, and the entity address it deploys to.
            struct Build
            {
                std::vector<std::uint8_t> calldata;
                chain::Address entity_address{};
            };

            /// Checks the request and a connector's dependencies on the target registry, and
            /// builds the publication call.
            asio::awaitable<std::expected<Build, PublishError>> _build(const PublicationRequest & request) const;

            std::expected<PublishResult, PublishError> _validateReceipt(
                const rpc::TransactionReceipt & receipt,
                const PublicationClaim & claim) const;

            std::shared_ptr<rpc::EthClient> _client;
            DeploymentManifest _manifest;
            PublisherConfig _config;
            events::PTEventDecoder _decoder;
            chain::Address _registry_address{};
    };

    /// Decodes PT custom errors and `Error(string)` revert bodies into something an operator can act on.
    std::string describeRevert(const std::string & data_hex);
}
