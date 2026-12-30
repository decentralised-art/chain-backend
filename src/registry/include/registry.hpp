#pragma once

#include <cstdint>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl_containers.hpp"
#include <spdlog/spdlog.h>

#include "async.hpp"
#include "pt.hpp"
#include "address.hpp"
#include "format_hash.hpp"
#include "registry_store.hpp"
#include "sqlite_registry_store.hpp"
#include "sqlite/wal_store.hpp"

namespace dcn::registry
{
    using ScalarLabel = dcn::chain::ScalarLabel;

    template<typename KeyT, typename ValueT>
    struct LruCache
    {
        struct Entry
        {
            ValueT value;
            typename std::list<KeyT>::iterator order_it;
        };

        const char * name = "unnamed-cache";
        std::size_t capacity = 0;
        std::list<KeyT> order;
        absl::flat_hash_map<KeyT, Entry> entries;
    };

    class Registry : public storage::sqlite::IWalStore
    {
        public:
            Registry() = delete;
            Registry(asio::io_context & io_context, std::string sqlite_path = ":memory:");

            Registry(const Registry&) = delete;
            Registry& operator=(const Registry&) = delete;

            ~Registry() = default;

            // Selects the remote deployment visible alongside local entities and clears
            // cached resolutions. Stored versions of other deployments are retained.
            asio::awaitable<bool> selectRemoteSource(std::string source_id);

            // expected_format_hash, when set, is the chain-emitted format hash. The registry is a
            // mirror of chain state, so a locally-recomputed hash that disagrees with the chain is a
            // divergence: addConnector refuses rather than storing a hash the POST response/event
            // never carried.
            asio::awaitable<bool> addConnector(chain::Address address, ConnectorRecord connector,
                std::optional<evmc::bytes32> expected_format_hash = std::nullopt);
            // verified_scalars describes a chain connector's proven immutable graph, independently
            // of the dependency versions currently selected by name.
            asio::awaitable<bool> addConnectorVersion(
                EntitySource source,
                chain::Address address,
                ConnectorRecord connector,
                std::optional<evmc::bytes32> expected_format_hash = std::nullopt,
                std::shared_ptr<const chain::ResolvedScalarEntries> verified_scalars = nullptr);
            asio::awaitable<bool> addConnectorsBatch(
                std::vector<std::pair<chain::Address, ConnectorRecord>> connectors,
                bool all_or_nothing = true);

            // Deterministically compute a connector's composite-aware format hash from its
            // definition, without persisting it. Resolves composite dimensions against
            // already-registered connectors; returns nullopt if resolution/validation fails.
            asio::awaitable<std::optional<evmc::bytes32>> computeConnectorFormatHash(Connector connector) const;

            asio::awaitable<std::optional<ConnectorRecordHandle>> getConnectorRecordHandle(
                const std::string & name) const;

            asio::awaitable<bool> hasConnector(const std::string & name) const;

            asio::awaitable<std::optional<evmc::bytes32>> getFormatHash(const std::string& name) const;

            asio::awaitable<std::size_t> getFormatConnectorNamesCount(const evmc::bytes32 & format_hash) const;

            asio::awaitable<NameCursorPage> getFormatConnectorNamesCursor(
                const evmc::bytes32 & format_hash,
                const std::optional<NameCursor> & after,
                std::size_t limit) const;

            asio::awaitable<std::size_t> getFormatsCount() const;

            asio::awaitable<NameCursorPage> getFormatsCursor(
                const std::optional<evmc::bytes32> & after,
                std::size_t limit) const;

            asio::awaitable<std::optional<std::vector<ScalarLabel>>> getScalarLabelsByFormatHash(const evmc::bytes32 & format_hash) const;

            asio::awaitable<bool> addTransformation(chain::Address address, TransformationRecord transformation);
            asio::awaitable<bool> addTransformationVersion(
                EntitySource source,
                chain::Address address,
                TransformationRecord transformation);
            asio::awaitable<bool> addTransformationsBatch(
                std::vector<std::pair<chain::Address, TransformationRecord>> transformations,
                bool all_or_nothing = true);

            asio::awaitable<std::optional<TransformationRecordHandle>> getTransformationRecordHandle(
                const std::string & name) const;

            asio::awaitable<bool> hasTransformation(const std::string & name) const;

            asio::awaitable<bool> addCondition(chain::Address address, ConditionRecord condition);
            asio::awaitable<bool> addConditionVersion(
                EntitySource source,
                chain::Address address,
                ConditionRecord condition);

            asio::awaitable<std::optional<EntityLocation>> getEntityLocation(EntityKind kind, const std::string & name) const;
            asio::awaitable<bool> hasRemoteEntity(EntityKind kind, const std::string & name) const;
            asio::awaitable<bool> hasLocalEntity(EntityKind kind, const std::string & name) const;
            // A local entity rebuilt with other code, e.g. by another compiler, keeps its
            // definition; its local version takes the content hash of its latest event.
            asio::awaitable<bool> updateLocalVersionHashes(EntityKind kind, std::string name, EntitySource source);

            // Runtime code never changes under its content hash, so reads are served from memory
            // once the code has been read or stored.
            asio::awaitable<bool> putArtifact(std::string content_hash, std::string bytes);
            asio::awaitable<std::optional<std::string>> getArtifact(std::string content_hash) const;
            asio::awaitable<bool> putRuntimeCode(std::string content_hash, std::vector<std::uint8_t> code);
            asio::awaitable<std::optional<std::vector<std::uint8_t>>> getRuntimeCode(std::string content_hash) const;

            // The creation code the chain deployed `entity` of `source_id` from.
            asio::awaitable<bool> putChainCreationCode(std::string source_id, chain::Address entity, std::vector<std::uint8_t> code);
            // A chain entity the projector verified; dependent connectors are verified against it.
            asio::awaitable<bool> putChainEntity(std::string source_id, chain::Address entity, ChainEntity archived);
            asio::awaitable<std::optional<ChainEntity>> getChainEntity(std::string source_id, chain::Address entity) const;
            asio::awaitable<std::optional<std::vector<std::uint8_t>>> getChainCreationCode(
                std::string source_id, chain::Address entity) const;
            asio::awaitable<bool> hasChainCreationCode(std::string source_id, chain::Address entity) const;

            asio::awaitable<bool> addConditionsBatch(
                std::vector<std::pair<chain::Address, ConditionRecord>> conditions,
                bool all_or_nothing = true);

            asio::awaitable<std::optional<ConditionRecordHandle>> getConditionRecordHandle(
                const std::string & name) const;

            asio::awaitable<bool> hasCondition(const std::string & name) const;

            asio::awaitable<NameCursorPage> getAuthoredConnectorsCursor(
                const chain::Address & author,
                const std::optional<NameCursor> & after,
                std::size_t limit) const;

            asio::awaitable<NameCursorPage> getAuthoredTransformationsCursor(
                const chain::Address & author,
                const std::optional<NameCursor> & after,
                std::size_t limit) const;

            asio::awaitable<NameCursorPage> getAuthoredConditionsCursor(
                const chain::Address & author,
                const std::optional<NameCursor> & after,
                std::size_t limit) const;

            asio::awaitable<std::size_t> getAccountsCount() const;

            asio::awaitable<NameCursorPage> getAccountsCursor(
                const std::optional<chain::Address> & after,
                std::size_t limit) const;

            asio::awaitable<storage::sqlite::WalCheckpointStats> checkpointWal(storage::sqlite::WalCheckpointMode mode) const override;

            // Materialization cursor, authored by RegistryProjector. getMaterializationCursor
            // is synchronous because it is read once at construction (pre-start, single
            // threaded). setMaterializationCursor runs on the Registry strand so the cursor
            // write serializes with every other access to the registry DB.
            std::int64_t getMaterializationCursor() const;
            asio::awaitable<bool> setMaterializationCursor(std::int64_t seq);

        private:
            static constexpr std::size_t kHotCacheCapacity = 1024;
            // Runtime code is up to 24 KiB per entry on EIP-170 chains.
            static constexpr std::size_t kRuntimeCodeCacheCapacity = 256;

            asio::strand<asio::io_context::executor_type> _strand;
            std::unique_ptr<IRegistryStore> _store;
            mutable LruCache<std::string, std::optional<ConnectorRecordHandle>> _connector_record_cache;
            mutable LruCache<std::string, std::optional<evmc::bytes32>> _format_hash_cache;
            mutable LruCache<std::string, std::optional<TransformationRecordHandle>> _transformation_record_cache;
            mutable LruCache<std::string, std::optional<ConditionRecordHandle>> _condition_record_cache;
            mutable LruCache<std::string, std::shared_ptr<const std::vector<std::uint8_t>>> _runtime_code_cache;
    };
}


