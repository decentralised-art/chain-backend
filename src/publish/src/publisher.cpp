#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>

#include <spdlog/spdlog.h>

#include "chain.hpp"
#include "eth_tx.hpp"
#include "connector.hpp"
#include "pt_reads.hpp"

#include "publisher.hpp"
#include "error.hpp"

namespace dcn::publish
{
    namespace
    {
        PublishError _upstream(std::string message, std::string tx_hash = {})
        {
            return PublishError{
                .kind = PublishError::Kind::UPSTREAM,
                .message = std::move(message),
                .tx_hash = std::move(tx_hash)};
        }

        PublishError _invalid(std::string message, std::string tx_hash = {})
        {
            return PublishError{
                .kind = PublishError::Kind::INVALID,
                .message = std::move(message),
                .tx_hash = std::move(tx_hash)};
        }

        events::EventType _addedEventType(const pt::EntityKind kind)
        {
            switch(kind)
            {
            case pt::EntityKind::CONNECTOR: return events::EventType::CONNECTOR_ADDED;
            case pt::EntityKind::TRANSFORMATION: return events::EventType::TRANSFORMATION_ADDED;
            case pt::EntityKind::CONDITION: return events::EventType::CONDITION_ADDED;
            }
            return events::EventType::TRANSFORMATION_ADDED;
        }

        // A dry run that fails: a deterministic revert, or a provider fault.
        PublishError _estimateFailure(const rpc::RpcError & error, std::string tx_hash = {})
        {
            if(error.kind == rpc::RpcError::Kind::EXECUTION)
            {
                return PublishError{
                    .kind = PublishError::Kind::REVERTED,
                    .message = error.data.empty()
                        ? std::format("publication would revert: {}", error.message)
                        : describeRevert(error.data),
                    .tx_hash = std::move(tx_hash)};
            }
            return _upstream(std::format("eth_estimateGas failed: {}", error.message), std::move(tx_hash));
        }
    }

    std::string describeRevert(const std::string & data_hex)
    {
        const auto bytes = evmc::from_hex(data_hex);
        if(!bytes || bytes->size() < 4) return "transaction reverted";

        if(const auto error = parse::decodeBytes<pt::PTDeployError>(
                std::vector<std::uint8_t>(bytes->begin(), bytes->end()));
            error && !error->message.empty())
        {
            return std::format("transaction reverted: {}", error->message);
        }

        if(const auto reason = chain::decodeRevertReason(*bytes))
        {
            return std::format("transaction reverted: {}", *reason);
        }
        return std::format("transaction reverted: {}", data_hex);
    }

    Publisher::Publisher(
        std::shared_ptr<rpc::EthClient> client,
        DeploymentManifest manifest,
        PublisherConfig config)
        : _client(std::move(client))
        , _manifest(std::move(manifest))
        , _config(config)
    {
        if(const auto parsed = evmc::from_hex<chain::Address>(_manifest.registry))
        {
            _registry_address = *parsed;
        }
    }

    const DeploymentManifest & Publisher::manifest() const
    {
        return _manifest;
    }

    const chain::Address & Publisher::registryAddress() const
    {
        return _registry_address;
    }

    asio::awaitable<std::expected<std::optional<PublishResult>, PublishError>> Publisher::findPublished(
        const pt::Publication & publication, const chain::Address & author) const
    {
        if(_registry_address == chain::Address{})
        {
            co_return std::unexpected(_upstream("no registry address is configured"));
        }

        const auto entry=co_await rpc::readRegistryEntry(*_client,_manifest.registry,publication.kind,publication.name);
        if(!entry) co_return std::unexpected(_upstream(entry.error().message));
        if(!*entry) co_return std::optional<PublishResult>{};
        const auto & recorded=**entry;
        const auto expected=chain::bytes32ToHex(publication.content_hash);
        if(recorded.content_hash != expected)
        {
            co_return std::unexpected(PublishError{.kind=PublishError::Kind::CONFLICT,
                .message=std::format("'{}' already exists on the target registry with a different identity",publication.name)});
        }
        if(evmc::from_hex<chain::Address>(recorded.author) != author)
        {
            co_return std::unexpected(PublishError{.kind=PublishError::Kind::CONFLICT,
                .message=std::format("'{}' is registered on the target registry by {}, which sent this "
                    "publication: the name is theirs there; publish under another name",publication.name,recorded.author)});
        }
        co_return std::optional<PublishResult>{PublishResult{
            .entity_address=recorded.entity_address,.author=recorded.author,.content_hash=expected,.already_published=true}};
    }

    asio::awaitable<std::expected<Publisher::Build, PublishError>> Publisher::_build(
        const PublicationRequest & request) const
    {
        const pt::Publication & publication = request.publication;

        if(_registry_address == chain::Address{})
        {
            co_return std::unexpected(_upstream("no registry address is configured"));
        }
        if(publication.kind == pt::EntityKind::CONNECTOR ? !request.connector : request.creation_code.empty())
        {
            co_return std::unexpected(_invalid(publication.kind == pt::EntityKind::CONNECTOR
                ? "connector definition is missing" : "creation code is empty"));
        }
        if(!pt::isValidEntityName(publication.name))
        {
            co_return std::unexpected(_invalid("entity name is not a valid identifier"));
        }

        // A connector names its dependencies by their addresses on the target registry, so each
        // one must already be registered there as the entity the connector was built against.
        // The registry builds the connector's code from its definition; that code determines
        // the address, so the build is asked for once.
        std::vector<std::uint8_t> creation_code = request.creation_code;
        std::optional<pt::ConnectorDefinition> definition;
        if(publication.kind == pt::EntityKind::CONNECTOR)
        {
            const auto block = co_await _client->blockByTag("latest");
            if(!block) co_return std::unexpected(_upstream(block.error().message));
            if(!*block) co_return std::unexpected(_upstream("latest block is unavailable"));
            const std::string block_hash = (**block).hash;
            PublishError conflict{
                .kind = PublishError::Kind::CONFLICT,
                .message = "Dependencies are missing from, or differ on, the target registry"};
            pt::DependencyAddresses addresses;
            for(const pt::ArtifactDependency & dependency : request.dependencies)
            {
                const auto entry = co_await rpc::readRegistryEntry(
                    *_client, _manifest.registry, dependency.kind, dependency.name, block_hash);
                if(!entry)
                {
                    co_return std::unexpected(_upstream(std::format(
                        "dependency lookup for '{}' failed: {}", dependency.name, entry.error().message)));
                }
                if(!*entry)
                {
                    conflict.missing.push_back(dependency.name);
                    continue;
                }
                const auto address = evmc::from_hex<chain::Address>((*entry)->entity_address);
                if(!address || chain::normalizeHex((*entry)->content_hash) != chain::normalizeHex(dependency.content_hash))
                {
                    conflict.mismatched.push_back(dependency.name);
                    continue;
                }
                addresses.emplace(pt::DependencyKey{dependency.kind, dependency.name}, *address);
            }
            if(!conflict.missing.empty() || !conflict.mismatched.empty())
            {
                co_return std::unexpected(std::move(conflict));
            }

            if(addresses.size() != connectorDependencies(*request.connector).size())
                co_return std::unexpected(_invalid("connector dependencies are incomplete"));
            std::map<chain::Address, std::vector<std::uint8_t>> fetched_code;
            for(const auto & [key, address] : addresses)
            {
                const auto expected = request.dependency_addresses.find(key);
                if(expected == request.dependency_addresses.end())
                    co_return std::unexpected(_invalid("verified dependency code is missing"));
                const auto verified = co_await rpc::verifyEntityCode(*_client, key.first, address,
                    expected->second, request.dependency_code, block_hash, fetched_code);
                if(!verified) co_return std::unexpected(_upstream(verified.error().message));
                if(!*verified) conflict.mismatched.push_back(key.second);
            }
            if(!conflict.mismatched.empty()) co_return std::unexpected(std::move(conflict));

            auto encoded = encodeConnectorDefinition(*request.connector, addresses);
            if(!encoded) co_return std::unexpected(_invalid(encoded.error().message));
            definition = std::move(*encoded);

            const auto implementation_word = co_await _client->callAtBlock(
                _manifest.registry, chain::bytesToHex(chain::constructSelector("connectorImplementation()")), block_hash);
            if(!implementation_word)
            {
                co_return std::unexpected(_upstream(std::format(
                    "cannot read the connector implementation: {}", implementation_word.error().message)));
            }
            const auto implementation_hex = rpc::addressFromWord(*implementation_word, "connectorImplementation");
            const auto implementation = implementation_hex
                ? evmc::from_hex<chain::Address>(*implementation_hex) : std::nullopt;
            if(!implementation) co_return std::unexpected(_upstream("the registry names no connector implementation"));
            const auto code_hex = co_await _client->getCodeAtBlock(*implementation_hex, block_hash);
            if(!code_hex) co_return std::unexpected(_upstream(code_hex.error().message));
            const auto implementation_code = evmc::from_hex(*code_hex);
            if(request.connector_implementation_code.empty() || !implementation_code
               || std::vector<std::uint8_t>(implementation_code->begin(), implementation_code->end()) != request.connector_implementation_code)
                co_return std::unexpected(_invalid("the connector implementation differs from the local protocol"));

            const auto built = co_await _client->callAtBlock(*implementation_hex, chain::bytesToHex(pt::encodeConnectorBuildCall(
                _registry_address, request.author, publication, definition->bytes, definition->dependency_names)), block_hash);
            if(!built) co_return std::unexpected(_estimateFailure(built.error()));
            const auto built_bytes = evmc::from_hex(*built);
            const auto args = built_bytes ? pt::decodeConnectorBuildResult(*built_bytes) : std::nullopt;
            if(!args) co_return std::unexpected(_upstream("the connector implementation returned no clone arguments"));
            creation_code = pt::connectorCloneCode(*implementation, *args);
        }

        std::vector<std::uint8_t> calldata;
        if(definition) calldata = pt::encodePublishConnectorCall(publication, definition->bytes, definition->dependency_names);
        else calldata = pt::encodePublishCall(creation_code, publication);

        co_return Build{
            .calldata = std::move(calldata),
            .entity_address = pt::predictEntityAddress(_registry_address, publication.kind, publication.name, creation_code)};
    }

    asio::awaitable<std::expected<PreparedTransaction, PublishError>> Publisher::prepare(
        PublicationRequest request,
        const bool relay) const
    {
        const auto build = co_await _build(request);
        if(!build) co_return std::unexpected(build.error());

        const std::string author_hex = chain::addressToHex(request.author);
        const std::string data_hex = chain::bytesToHex(build->calldata);

        // A deterministic revert (name taken, publishing closed, identity mismatch) is
        // reported now instead of after the author paid for a failing transaction.
        const auto estimate = co_await _client->estimateGas(author_hex, _manifest.registry, data_hex);
        if(!estimate)
        {
            co_return std::unexpected(_estimateFailure(estimate.error()));
        }

        std::optional<SigningFields> signing;
        if(relay)
        {
            // The pending count includes the author's own unmined transactions, so the
            // signed transaction does not collide with one already in the mempool.
            const auto account_nonce = co_await _client->transactionCount(author_hex, rpc::BLOCK_TAG_PENDING);
            if(!account_nonce)
            {
                co_return std::unexpected(_upstream(
                    std::format("cannot read the author's account nonce: {}", account_nonce.error().message)));
            }
            const auto fees = co_await _client->feeEstimate();
            if(!fees)
            {
                co_return std::unexpected(_upstream(std::format("cannot estimate fees: {}", fees.error().message)));
            }
            signing = SigningFields{
                .nonce = *account_nonce,
                .max_fee_per_gas = fees->max_fee_per_gas,
                .max_priority_fee_per_gas = fees->max_priority_fee_per_gas};
        }

        co_return PreparedTransaction{
            .from = author_hex,
            .to = _manifest.registry,
            .data = data_hex,
            .chain_id = _manifest.chain_id,
            .gas = *estimate + (*estimate * _config.gas_limit_headroom_percent) / 100,
            .entity_address = chain::addressToHex(build->entity_address),
            .content_hash = chain::bytes32ToHex(request.publication.content_hash),
            .signing = signing
        };
    }

    asio::awaitable<std::expected<std::string, PublishError>> Publisher::send(
        PublicationRequest request,
        std::string raw_tx) const
    {
        if(_registry_address == chain::Address{})
        {
            co_return std::unexpected(_upstream("no registry address is configured"));
        }

        const auto signed_tx = decodeSignedTransaction(raw_tx);
        if(!signed_tx)
        {
            co_return std::unexpected(_invalid(std::format("'raw_tx' is not accepted: {}", signed_tx.error())));
        }
        const Transaction & transaction = signed_tx->transaction;
        const std::string & tx_hash = signed_tx->tx_hash;

        // The server forwards only the author's own publication: never someone else's
        // transaction, and never an arbitrary call it would be relaying for free.
        if(signed_tx->sender != request.author)
        {
            co_return std::unexpected(PublishError{
                .kind = PublishError::Kind::FORBIDDEN,
                .message = "the transaction is signed by an account other than the entity author",
                .tx_hash = tx_hash});
        }
        if(transaction.chain_id != _manifest.chain_id)
        {
            co_return std::unexpected(_invalid(std::format(
                "the transaction is for chain {}, the registry is on chain {}", transaction.chain_id, _manifest.chain_id),
                tx_hash));
        }
        if(transaction.to != _registry_address)
        {
            co_return std::unexpected(_invalid("the transaction does not call the configured registry", tx_hash));
        }
        if(transaction.value != 0)
        {
            co_return std::unexpected(_invalid("a publication transaction transfers no value", tx_hash));
        }

        // The call must be exactly the one prepare() builds for this publication: the
        // publication tuple, and the creation code or connector definition, byte for byte.
        const auto build = co_await _build(request);
        if(!build)
        {
            PublishError error = build.error();
            error.tx_hash = tx_hash;
            co_return std::unexpected(std::move(error));
        }
        if(transaction.data != build->calldata)
        {
            co_return std::unexpected(_invalid(
                "the transaction is not the publication this server prepares for the entity; prepare it again", tx_hash));
        }

        // A mined revert still costs the author gas, so a failing dry run stops here.
        const std::string author_hex = chain::addressToHex(request.author);
        const auto estimate = co_await _client->estimateGas(
            author_hex, _manifest.registry, chain::bytesToHex(transaction.data));
        if(!estimate)
        {
            co_return std::unexpected(_estimateFailure(estimate.error(), tx_hash));
        }
        if(*estimate > transaction.gas_limit)
        {
            co_return std::unexpected(_invalid(std::format(
                "gas limit {} is below the {} the publication needs", transaction.gas_limit, *estimate), tx_hash));
        }

        const auto sent = co_await _client->sendRawTransaction(raw_tx);
        if(sent)
        {
            co_return tx_hash;
        }

        const rpc::RpcError & error = sent.error();
        if(rpc::isAlreadyKnown(error))
        {
            co_return tx_hash;
        }
        if(rpc::mentions(error, "nonce too low"))
        {
            // Also what a retry reports once the first attempt was mined.
            const auto receipt = co_await _client->transactionReceipt(tx_hash);
            if(receipt && *receipt)
            {
                co_return tx_hash;
            }
            co_return std::unexpected(PublishError{
                .kind = PublishError::Kind::CONFLICT,
                .message = "the account nonce is already used; prepare the publication again",
                .tx_hash = tx_hash});
        }
        if(rpc::mentions(error, "replacement transaction underpriced"))
        {
            co_return std::unexpected(PublishError{
                .kind = PublishError::Kind::CONFLICT,
                .message = "another transaction with this account nonce is pending; prepare the publication again",
                .tx_hash = tx_hash});
        }
        if(rpc::mentions(error, "insufficient funds"))
        {
            co_return std::unexpected(_invalid("the author's account cannot pay for this transaction", tx_hash));
        }
        if(error.kind == rpc::RpcError::Kind::EXECUTION)
        {
            co_return std::unexpected(_invalid(
                std::format("the provider refused the transaction: {}", error.message), tx_hash));
        }
        co_return std::unexpected(_upstream(
            std::format("eth_sendRawTransaction failed: {}", error.message), tx_hash));
    }

    std::expected<PublishResult, PublishError> Publisher::_validateReceipt(
        const rpc::TransactionReceipt & receipt,
        const PublicationClaim & claim) const
    {
        const events::EventType expected_type = _addedEventType(claim.kind);

        std::optional<events::DecodedEvent> matched;
        for(const auto & log_json : receipt.logs)
        {
            const auto raw = parse::parseRawLog(log_json, 0, _manifest.chain_id);
            if(!raw) continue;

            // Only the configured registry can register an entity; a log from any other
            // address in the same transaction is not evidence of a registration.
            if(raw->address != _manifest.registry) continue;

            const auto decoded = _decoder.decode(*raw);
            if(!decoded || decoded->event_type != expected_type) continue;

            if(matched)
            {
                return std::unexpected(_invalid("receipt carries more than one registry event", receipt.tx_hash));
            }
            matched = *decoded;
        }

        if(!matched)
        {
            return std::unexpected(_invalid("transaction did not register a publication", receipt.tx_hash));
        }

        if(matched->name != claim.name || matched->author != chain::addressToHex(claim.author)
           || matched->content_hash.value_or("") != claim.content_hash)
        {
            return std::unexpected(_invalid("transaction registered a different publication", receipt.tx_hash));
        }

        return PublishResult{
            .tx_hash = receipt.tx_hash,
            .entity_address = matched->entity_address,
            .block_number = receipt.block_number,
            .author = matched->author,
            .content_hash = claim.content_hash
        };
    }

    asio::awaitable<std::expected<PublishResult, PublishError>> Publisher::confirm(
        PublicationClaim claim,
        std::string tx_hash) const
    {
        tx_hash = chain::normalizeHex(std::move(tx_hash));
        if(!chain::isBytes32Hex(tx_hash))
        {
            co_return std::unexpected(_invalid("'tx_hash' is not a transaction hash"));
        }

        const auto receipt = co_await _client->transactionReceipt(tx_hash);
        if(!receipt)
        {
            co_return std::unexpected(_upstream(
                std::format("receipt lookup failed: {}", receipt.error().message), tx_hash));
        }
        if(!*receipt)
        {
            co_return std::unexpected(PublishError{
                .kind = PublishError::Kind::PENDING,
                .message = "the transaction is not mined yet",
                .tx_hash = tx_hash});
        }

        if(!(*receipt)->success)
        {
            co_return std::unexpected(PublishError{
                .kind = PublishError::Kind::REVERTED,
                .message = "transaction reverted",
                .tx_hash = tx_hash});
        }

        co_return _validateReceipt(**receipt, claim);
    }
}
