#include <algorithm>
#include <format>
#include <atomic>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <asio/experimental/parallel_group.hpp>
#include <spdlog/spdlog.h>

#include "registry_projector.hpp"

#include "connector.hpp"
#include "transformation.hpp"
#include "condition.hpp"
#include "publication.hpp"
#include "address.hpp"
#include "chain.hpp"
#include "format_hash.hpp"
#include "hex.hpp"
#include "async.hpp"
#include "pt_reads.hpp"
#include "artifact.hpp"
#include "registry_events.hpp"
#include "entity_source.hpp"
#include "evm.hpp"

namespace dcn::registry
{
    namespace
    {
        // Entities whose chain code one projection batch reads at once.
        constexpr std::size_t CHAIN_CODE_FETCH_CONCURRENCY = 8;

        // The row's topics in order, up to the first absent one.
        std::vector<std::string> rowTopics(const events::ChangeRecord & row)
        {
            std::vector<std::string> topics;
            for(const auto & topic : row.topics)
            {
                if(!topic.has_value()) break;
                topics.push_back(*topic);
            }
            return topics;
        }

        // The publisher and CREATE2 salt of an EntityPublished log: its owner topic, which is
        // the sender, and the salt word of its data. nullopt for any other log.
        struct PublishedCreate2
        {
            chain::Address publisher{};
            evmc::bytes32 salt{};
        };

        std::optional<PublishedCreate2> publishedCreate2(const std::vector<std::string> & topics, const std::string & data_hex)
        {
            if(topics.size() != 2 || chain::normalizeHex(topics[0]) != pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE))
            {
                return std::nullopt;
            }
            const auto owner_word = evmc::from_hex<evmc::bytes32>(topics[1]);
            const auto data = evmc::from_hex(data_hex);
            if(!owner_word || !data || data->size() < 224) return std::nullopt;
            PublishedCreate2 out{.publisher = chain::topicWordToAddress(*owner_word)};
            std::copy_n(data->data() + 192, 32, out.salt.bytes);
            return out;
        }

        bool isImported(const std::vector<std::string> & topics)
        {
            return !topics.empty() && topics[0] == pt::eventTopic(pt::ENTITY_IMPORTED_SIGNATURE);
        }

        // The chain code the Added event in `row` needs: runtime code for a transformation
        // or condition, and, for an announcement of another protocol, the creation code its
        // publication transaction carries. An EntityPublished entity's creation code is
        // rebuilt from its artifact and proven by its address instead, and an imported entity
        // is read by the import itself. nullopt for any other row or an undecodable one.
        std::optional<RegistryProjector::ChainCodeFetch> chainCodeFetchFor(const events::ChangeRecord & row)
        {
            const auto registry = evmc::from_hex<chain::Address>(row.registry_address);
            if(!registry) return std::nullopt;
            RegistryProjector::ChainCodeFetch fetch{
                .source_id = row.source_id,
                .registry = *registry,
                .block_hash = row.block_hash,
                .tx_hash = row.tx_hash,
                .creation_code = true};

            // The row's runtime code hash is the one the entity's registry version records.
            const auto fill = [&](const chain::Address & entity, const bool runtime_code)
            {
                fetch.entity = entity;
                if(runtime_code && row.runtime_code_hash) fetch.runtime_code_hash = *row.runtime_code_hash;
            };

            const std::vector<std::string> topics = rowTopics(row);
            if(isImported(topics)) return std::nullopt;
            if(!topics.empty() && topics[0] == pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE))
            {
                const auto entity = evmc::from_hex<chain::Address>(row.entity_address);
                if(!entity) return std::nullopt;
                fill(*entity, true);
                fetch.creation_code = false;
                return fetch;
            }
            // Another protocol's announcement: its publish calls carry the creation code.
            fetch.protocol = topics.empty() ? nullptr : pt::originProtocolAnnouncing(topics[0]);
            fetch.creation_code = fetch.protocol != nullptr;
            if(row.event_type == events::TRANSFORMATION_ADDED_TYPE)
            {
                const auto event = pt::decodeTransformationAddedEvent(row.data_hex, topics);
                if(!event) return std::nullopt;
                fill(event->transformation_address, true);
                return fetch;
            }
            if(row.event_type == events::CONDITION_ADDED_TYPE)
            {
                const auto event = pt::decodeConditionAddedEvent(row.data_hex, topics);
                if(!event) return std::nullopt;
                fill(event->condition_address, true);
                return fetch;
            }
            if(row.event_type == events::CONNECTOR_ADDED_TYPE)
            {
                const auto event = pt::decodeConnectorAddedEvent(row.data_hex, topics);
                if(!event) return std::nullopt;
                fill(event->connector_address, false);
                return fetch;
            }
            return std::nullopt;
        }

        std::string encodeCall(const std::string & signature, const std::vector<pt::abi::Component> & arguments)
        {
            std::vector<std::uint8_t> call = chain::constructSelector(signature);
            const std::vector<std::uint8_t> encoded = pt::abi::encodeTuple(arguments);
            call.insert(call.end(), encoded.begin(), encoded.end());
            return chain::bytesToHex(call);
        }

        std::optional<std::string> bytes32FromWord(const std::string & word_hex)
        {
            const auto value = evmc::from_hex<evmc::bytes32>(word_hex);
            if(!value) return std::nullopt;
            return chain::bytes32ToHex(*value);
        }

        struct ChainEntityState
        {
            chain::Address address{};
            std::string owner;
            std::uint32_t args_count = 0;
            std::string content_hash;
            std::string metadata_hash;
            std::string runtime_code_hash;
            std::vector<std::uint8_t> runtime_code;
        };

        // The entity's runtime bytecode at the block with `block_hash`; nullopt when it cannot
        // be read or is empty.
        asio::awaitable<std::optional<std::vector<std::uint8_t>>> readRuntimeCode(
            const rpc::EthClient & client,
            const std::string & address_hex,
            const std::string & block_hash)
        {
            const auto code_hex = co_await client.getCodeAtBlock(address_hex, block_hash);
            if(!code_hex) co_return std::nullopt;
            const auto code = evmc::from_hex(*code_hex);
            if(!code || code->empty()) co_return std::nullopt;
            co_return std::vector<std::uint8_t>(code->begin(), code->end());
        }

        // A transformation or condition as the PT registry holds it at `block_hash`: the
        // fields its Added event carries. The runtime code hash is the entity's code hash,
        // which the registry checks against the publication when it deploys the entity.
        asio::awaitable<std::optional<ChainEntityState>> readChainEntity(
            const rpc::EthClient & client,
            const std::string & registry_address,
            const std::string & block_hash,
            const EntityKind kind,
            const std::string & name)
        {
            const std::vector<pt::abi::Component> entity_key{
                pt::abi::uintComponent(static_cast<std::uint64_t>(kind)),
                pt::abi::stringComponent(name)};

            // GCC 13 ICEs on braced-init temporaries inside co_await expressions, so each
            // call payload is built before it is awaited.
            const std::vector<pt::abi::Component> name_key{pt::abi::stringComponent(name)};
            const std::string address_call = encodeCall(
                "resolve(uint8,string)", entity_key);
            const std::string owner_call = encodeCall("ownerOf(uint8,string)", entity_key);
            const std::string content_call = encodeCall("contentHash()", {});
            const std::string metadata_call = encodeCall("metadataHash()", {});

            const auto address_word = co_await client.callAtBlock(registry_address, address_call, block_hash);
            const auto owner_word = co_await client.callAtBlock(registry_address, owner_call, block_hash);
            if(!address_word) co_return std::nullopt;
            const auto resolved = rpc::addressFromWord(*address_word,"resolve");
            if(!resolved || *resolved == chain::addressToHex(chain::Address{})) co_return std::nullopt;
            const auto content_word = co_await client.callAtBlock(*resolved, content_call, block_hash);
            const auto metadata_word = co_await client.callAtBlock(*resolved, metadata_call, block_hash);
            if(!address_word || !owner_word || !content_word || !metadata_word)
            {
                spdlog::error("[RegistryProjector] cannot read {} '{}' from registry {} at block {}",
                    pt::entityKindName(kind), name, registry_address, block_hash);
                co_return std::nullopt;
            }

            const auto entity_hex = rpc::addressFromWord(*address_word, "entity address");
            const auto owner_hex = rpc::addressFromWord(*owner_word, "entity owner");
            const auto content_hash = bytes32FromWord(*content_word);
            const auto metadata_hash = bytes32FromWord(*metadata_word);
            if(!entity_hex || !owner_hex || !content_hash || !metadata_hash)
            {
                spdlog::error("[RegistryProjector] registry {} returned malformed state for {} '{}'",
                    registry_address, pt::entityKindName(kind), name);
                co_return std::nullopt;
            }

            const std::string args_call = encodeCall("getArgsCount()", std::vector<pt::abi::Component>{});
            const auto args_word = co_await client.callAtBlock(*entity_hex, args_call, block_hash);
            auto runtime_code = co_await readRuntimeCode(client, *entity_hex, block_hash);
            std::optional<std::uint64_t> args_count;
            if(args_word)
            {
                if(const auto parsed = rpc::uint64FromWord(*args_word, "args count")) args_count = *parsed;
            }
            if(!args_count || *args_count > std::numeric_limits<std::uint32_t>::max() || !runtime_code)
            {
                spdlog::error("[RegistryProjector] cannot read {} '{}' at {}",
                    pt::entityKindName(kind), name, *entity_hex);
                co_return std::nullopt;
            }

            ChainEntityState state{
                .address = evmc::from_hex<chain::Address>(*entity_hex).value_or(chain::Address{}),
                .owner = *owner_hex,
                .args_count = static_cast<std::uint32_t>(*args_count),
                .content_hash = *content_hash,
                .metadata_hash = *metadata_hash,
                .runtime_code_hash = chain::bytes32ToHex(chain::keccakBytes(runtime_code->data(), runtime_code->size())),
                .runtime_code = std::move(*runtime_code)};
            co_return state;
        }
    }

    RegistryProjector::RegistryProjector(
        events::SQLiteHotStore & store,
        Registry & registry,
        const asio::strand<asio::io_context::executor_type> & write_strand,
        events::ProjectorRetryConfig retry,
        std::shared_ptr<const rpc::EthClient> chain,
        std::shared_ptr<rpc::IHttpClient> artifacts,
        evm::EVM * compiler)
        : _store(store)
        , _registry(registry)
        , _write_strand(write_strand)
        , _retry(retry)
        , _chain(std::move(chain))
        , _artifacts(std::move(artifacts))
        , _compiler(compiler)
    {
        // Load the persisted cursor so we resume from the right position after restart.
        _cursor = _registry.getMaterializationCursor();
    }

    std::string_view RegistryProjector::id() const
    {
        return events::REGISTRY_PROJECTOR_ID;
    }

    asio::awaitable<std::size_t> RegistryProjector::projectBatch(std::size_t limit, std::int64_t now_ms)
    {
        // Serialize the hot-store read on the write strand, as FeedProjector does.
        co_await async::ensureOnStrand(_write_strand);
        const auto rows = _store.readChangesSince(_cursor, limit);
        co_await _prefetchChainCode(rows);
        co_await async::ensureOnStrand(_write_strand);
        std::size_t done = 0;
        std::int64_t last_advanced_seq = _cursor;

        for(const auto & row : rows)
        {
            if(row.state != events::FINALIZED_STATE)
            {
                // Only finalized rows are materialized. observed/safe rows re-surface with
                // a strictly higher change_seq once finalized, so advancing past them here
                // is safe. A "removed" row is a reorg rollback — and a reorg can only touch
                // blocks inside the reorg window, i.e. rows that were never finalized and
                // therefore never materialized. So a removal can never strand a stale
                // registry row, and skipping it is correct.
                last_advanced_seq = row.change_seq;
                ++done;
                continue;
            }

            const bool ok = co_await _materializeOne(row);
            if(!ok)
            {
                if(row.change_seq == _failing_seq)
                {
                    ++_failure_count;
                }
                else
                {
                    _failing_seq = row.change_seq;
                    _failure_count = 1;
                }

                if(_failure_count < _retry.max_attempts)
                {
                    // Leave the cursor before this row so it is retried next pass;
                    // transient failures (e.g. busy registry DB) heal across passes.
                    break;
                }

                // Retry budget exhausted: dead-letter the row and advance past it rather
                // than wedge the pipeline (a permanently parked cursor freezes the prune
                // watermark for every projector, growing the hot store without bound).
                // The dead-letter bit exempts the row from pruning, so the raw chain
                // evidence is retained and the idle-time sweep keeps retrying it — no
                // chain event data is lost.
                co_await async::ensureOnStrand(_write_strand);
                if(!_store.markDeadLetter(
                    events::REGISTRY_DEAD_LETTER_BIT, row.source_id, row.block_hash, row.log_index))
                {
                    // The quarantine could not be made durable; advancing now would let
                    // pruning delete the row, so keep the cursor parked and retry.
                    spdlog::error("[RegistryProjector] failed to dead-letter change_seq={} — "
                        "cursor stays parked", row.change_seq);
                    break;
                }

                spdlog::error("[RegistryProjector] dead-lettered change_seq={} "
                    "(block={} log_index={} event_type='{}') after {} failed attempts; "
                    "row is retained in the hot store and retried by the sweep",
                    row.change_seq, row.block_number, row.log_index, row.event_type,
                    _failure_count);
                _failing_seq = 0;
                _failure_count = 0;
            }

            last_advanced_seq = row.change_seq;
            ++done;
        }

        if(last_advanced_seq > _cursor)
        {
            // The cursor write hops onto the Registry's own strand (inside
            // setMaterializationCursor), not the hot-store write strand, so it serializes
            // with every other registry DB access.
            //
            // Only advance the in-memory cursor once the write is durable. The prune loop
            // uses this cursor as the deletion watermark for raw source rows; advancing it
            // past an unpersisted write would let those rows be pruned before the registry
            // cursor catches up, dropping events on the floor after a restart.
            if(co_await _registry.setMaterializationCursor(last_advanced_seq))
            {
                _cursor = last_advanced_seq;
            }
            else
            {
                spdlog::error("[RegistryProjector] Failed to persist cursor seq={} — retrying next pass",
                    last_advanced_seq);
            }
        }

        // Retry dead-lettered rows only when the main changelog is drained, so the
        // sweep never competes with live projection.
        if(rows.empty())
        {
            done += co_await _sweepDeadLetters(limit, now_ms);
        }

        co_return done;
    }

    asio::awaitable<std::size_t> RegistryProjector::_sweepDeadLetters(std::size_t limit, std::int64_t now_ms)
    {
        if(now_ms - _last_sweep_ms < _retry.sweep_interval_ms)
        {
            co_return 0;
        }
        _last_sweep_ms = now_ms;

        co_await async::ensureOnStrand(_write_strand);
        const auto rows = _store.readDeadLetters(events::REGISTRY_DEAD_LETTER_BIT, limit);
        co_await _prefetchChainCode(rows);

        std::size_t resolved = 0;
        for(const auto & row : rows)
        {
            // A row reorg-removed after being dead-lettered has nothing left to
            // materialize; releasing it lets pruning take the row.
            const bool ok = (row.state != events::FINALIZED_STATE) || co_await _materializeOne(row);
            if(!ok)
            {
                // Still failing (e.g. unresolved divergence); the bit stays set, the
                // row stays retained, and the next sweep retries it.
                continue;
            }

            co_await async::ensureOnStrand(_write_strand);
            if(_store.clearDeadLetter(
                events::REGISTRY_DEAD_LETTER_BIT, row.source_id, row.block_hash, row.log_index))
            {
                spdlog::info("[RegistryProjector] dead-lettered change_seq={} resolved "
                    "(block={} log_index={} event_type='{}')",
                    row.change_seq, row.block_number, row.log_index, row.event_type);
                ++resolved;
            }
        }

        co_return resolved;
    }

    asio::awaitable<bool> RegistryProjector::_backfillDependencies(
        const EntitySource & source,
        const std::string & block_hash,
        const std::int64_t block_number,
        const Connector & connector)
    {
        if(!_chain) co_return true;

        std::set<std::pair<EntityKind, std::string>> dependencies;
        for(const auto & dimension : connector.dimensions())
        {
            for(const auto & transformation : dimension.transformations())
            {
                if(!transformation.name().empty())
                {
                    dependencies.emplace(EntityKind::TRANSFORMATION, transformation.name());
                }
            }
        }
        if(!connector.condition_name().empty())
        {
            dependencies.emplace(EntityKind::CONDITION, connector.condition_name());
        }

        // ponytail: composite and binding connectors are not back-filled; their definition
        // lives only in their event, not in readable registry state.
        for(const auto & [kind, name] : dependencies)
        {
            if(co_await _registry.hasRemoteEntity(kind, name)) continue;

            const auto state = co_await readChainEntity(*_chain, source.registry_address, block_hash, kind, name);
            if(!state) co_return false;
            if(!co_await _registry.putRuntimeCode(state->runtime_code_hash, state->runtime_code)) co_return false;
            if(!co_await _storeBackfilledCreationCode(source, kind, name, state->address, block_number)) co_return false;

            // Read from registry state rather than an event: the origin is the block it was
            // read at, with no log index.
            EntitySource dependency_source = source;
            dependency_source.content_hash = state->content_hash;
            dependency_source.metadata_hash = state->metadata_hash;
            dependency_source.runtime_code_hash = state->runtime_code_hash;
            dependency_source.log_index = -1;
            dependency_source.definition_conflict = false;

            bool added = false;
            if(kind == EntityKind::TRANSFORMATION)
            {
                TransformationRecord record;
                record.mutable_transformation()->set_name(name);
                record.mutable_transformation()->set_args_count(state->args_count);
                record.set_owner(state->owner);
                added = co_await _registry.addTransformationVersion(dependency_source, state->address, std::move(record));
            }
            else
            {
                ConditionRecord record;
                record.mutable_condition()->set_name(name);
                record.mutable_condition()->set_args_count(state->args_count);
                record.set_owner(state->owner);
                added = co_await _registry.addConditionVersion(dependency_source, state->address, std::move(record));
            }
            if(!added) co_return false;

            spdlog::info("[RegistryProjector] back-filled {} '{}' of connector '{}' from source '{}'",
                pt::entityKindName(kind), name, connector.name(), source.source_id);
        }
        co_return true;
    }

    void RegistryProjector::ChainCodeMisses::merge(ChainCodeMisses other)
    {
        runtime_code.merge(other.runtime_code);
        creation_code.merge(other.creation_code);
        no_creation_code.merge(other.no_creation_code);
    }

    asio::awaitable<bool> RegistryProjector::_storeBackfilledCreationCode(
        const EntitySource & source,
        const EntityKind kind,
        const std::string & name,
        const chain::Address & entity,
        const std::int64_t latest_block)
    {
        if(co_await _registry.hasChainCreationCode(source.source_id, entity)) co_return true;

        // A transient provider failure is retried with the connector's row; any other answer
        // is final and leaves the entity without creation code.
        const auto unrecoverable = [&](const std::string_view reason)
        {
            spdlog::warn("[RegistryProjector] the creation code of back-filled {} '{}' cannot be recovered ({}); "
                "it is kept without it and cannot be simulated", pt::entityKindName(kind), name, reason);
            return true;
        };
        const auto failed = [&](const rpc::RpcError & error)
        {
            if(!error.retryable() && error.kind != rpc::RpcError::Kind::QUOTA) return unrecoverable(error.message);
            spdlog::error("[RegistryProjector] cannot recover the creation code of back-filled {} '{}': {}",
                pt::entityKindName(kind), name, error.message);
            return false;
        };

        const auto registry = evmc::from_hex<chain::Address>(source.registry_address);
        if(!registry) co_return unrecoverable("the registry address is malformed");
        const auto location = co_await rpc::findEntityPublication(
            *_chain, source.registry_address, kind, name, entity, latest_block);
        if(!location) co_return failed(location.error());
        if(!*location) co_return unrecoverable("no matching publication event");
        const pt::OriginProtocol * protocol = (**location).topics.empty()
            ? nullptr : pt::originProtocolAnnouncing((**location).topics.front());
        if(!protocol) co_return unrecoverable("its registry's publish calls cannot be read");

        auto codes = co_await rpc::readPublishedCreationCodes(
            *_chain, *protocol, (**location).tx_hash, (**location).block_hash, *registry);
        if(!codes) co_return failed(codes.error());
        const auto code = codes->find(entity);
        if(code == codes->end()) co_return unrecoverable("its transaction carries no readable publish call");

        if(!co_await _registry.putChainCreationCode(source.source_id, entity, std::move(code->second)))
        {
            spdlog::error("[RegistryProjector] cannot store the creation code of back-filled {} '{}'",
                pt::entityKindName(kind), name);
            co_return false;
        }
        co_return true;
    }

    asio::awaitable<RegistryProjector::ChainCodeMisses> RegistryProjector::_readChainCode(const std::vector<ChainCodeFetch> & fetches)
    {
        ChainCodeMisses misses;
        for(const auto & fetch : fetches)
        {
            if(fetch.runtime_code_hash.empty()) continue;
            const std::string entity_hex = chain::addressToHex(fetch.entity);
            auto code = co_await readRuntimeCode(*_chain, entity_hex, fetch.block_hash);
            if(!code || !co_await _registry.putRuntimeCode(fetch.runtime_code_hash, std::move(*code)))
            {
                spdlog::error("[RegistryProjector] cannot read runtime code of {}", entity_hex);
                misses.runtime_code.insert(fetch.runtime_code_hash);
            }
        }

        const auto first = std::ranges::find_if(fetches, &ChainCodeFetch::creation_code);
        if(first == fetches.end()) co_return misses;
        auto codes = co_await rpc::readPublishedCreationCodes(*_chain, *first->protocol, first->tx_hash, first->block_hash, first->registry);
        if(!codes)
        {
            spdlog::error("[RegistryProjector] cannot read publication transaction {}: {}",
                first->tx_hash, codes.error().message);
        }

        for(const auto & fetch : fetches)
        {
            if(!fetch.creation_code) continue;
            const std::string entity_hex = chain::addressToHex(fetch.entity);
            if(!codes)
            {
                misses.creation_code.insert(entity_hex);
                continue;
            }
            const auto code = codes->find(fetch.entity);
            if(code == codes->end())
            {
                spdlog::warn("[RegistryProjector] transaction {} carries no readable publish call for {}; "
                    "it cannot be simulated", fetch.tx_hash, entity_hex);
                misses.no_creation_code.insert(entity_hex);
            }
            else if(!co_await _registry.putChainCreationCode(fetch.source_id, fetch.entity, std::move(code->second)))
            {
                misses.creation_code.insert(entity_hex);
            }
        }
        co_return misses;
    }

    asio::awaitable<bool> RegistryProjector::_storeChainCode(ChainCodeFetch fetch)
    {
        if(!_chain) co_return true;
        const std::string entity_hex = chain::addressToHex(fetch.entity);

        if(!fetch.runtime_code_hash.empty() && co_await _registry.hasRuntimeCode(fetch.runtime_code_hash))
        {
            fetch.runtime_code_hash.clear();
        }
        if(fetch.creation_code && (_misses.no_creation_code.contains(entity_hex)
                                   || co_await _registry.hasChainCreationCode(fetch.source_id, fetch.entity)))
        {
            fetch.creation_code = false;
        }
        if((!fetch.runtime_code_hash.empty() && _misses.runtime_code.contains(fetch.runtime_code_hash))
           || (fetch.creation_code && _misses.creation_code.contains(entity_hex)))
        {
            spdlog::error("[RegistryProjector] chain code of {} could not be read in this batch", entity_hex);
            co_return false;
        }
        if(fetch.runtime_code_hash.empty() && !fetch.creation_code) co_return true;

        // Built before the co_await: GCC 13 ICEs on braced-init temporaries inside one.
        const std::vector<ChainCodeFetch> single{std::move(fetch)};
        const ChainCodeMisses misses = co_await _readChainCode(single);
        co_return misses.runtime_code.empty() && misses.creation_code.empty();
    }

    asio::awaitable<void> RegistryProjector::_prefetchChainCode(const std::vector<events::ChangeRecord> & rows)
    {
        _misses = {};
        if(!_chain) co_return;

        // Fetches grouped by the transaction and registry that published them, in row order.
        std::vector<std::vector<ChainCodeFetch>> groups;
        std::map<std::pair<std::string, std::string>, std::size_t> group_of;
        std::set<std::string> planned;
        for(const auto & row : rows)
        {
            if(row.state != events::FINALIZED_STATE || row.source_id == events::LOCAL_SOURCE_ID) continue;
            auto fetch = chainCodeFetchFor(row);
            if(!fetch || !planned.insert(chain::addressToHex(fetch->entity)).second) continue;

            if(!fetch->runtime_code_hash.empty() && co_await _registry.hasRuntimeCode(fetch->runtime_code_hash))
            {
                fetch->runtime_code_hash.clear();
            }
            if(co_await _registry.hasChainCreationCode(fetch->source_id, fetch->entity))
            {
                fetch->creation_code = false;
            }
            if(fetch->runtime_code_hash.empty() && !fetch->creation_code) continue;

            const auto key = std::pair(chain::normalizeHex(fetch->tx_hash), chain::addressToHex(fetch->registry));
            const auto [group, added] = group_of.try_emplace(key, groups.size());
            if(added) groups.emplace_back();
            groups[group->second].push_back(std::move(*fetch));
        }
        if(groups.empty()) co_return;

        // Worker i takes groups i, i+K, i+2K...: at most K transactions are in flight and
        // the workers share only the stop flag.
        std::atomic<bool> stop{false};
        const auto executor = co_await asio::this_coro::executor;
        using Worker = decltype(asio::co_spawn(executor, _fetchChainCode({}, stop), asio::deferred));
        std::vector<Worker> workers;
        const std::size_t worker_count = std::min(CHAIN_CODE_FETCH_CONCURRENCY, groups.size());
        for(std::size_t first = 0; first < worker_count; ++first)
        {
            std::vector<std::vector<ChainCodeFetch>> share;
            for(std::size_t i = first; i < groups.size(); i += worker_count) share.push_back(groups[i]);
            workers.push_back(asio::co_spawn(executor, _fetchChainCode(std::move(share), stop), asio::deferred));
        }

        auto [order, exceptions, misses] = co_await asio::experimental::make_parallel_group(std::move(workers))
            .async_wait(asio::experimental::wait_for_all(), asio::use_awaitable);
        (void)order;
        for(std::size_t i = 0; i < misses.size(); ++i)
        {
            // A worker that failed outright leaves its rows to their own reads in order.
            if(exceptions[i]) continue;
            _misses.merge(std::move(misses[i]));
        }
    }

    asio::awaitable<RegistryProjector::ChainCodeMisses> RegistryProjector::_fetchChainCode(
        std::vector<std::vector<ChainCodeFetch>> groups,
        std::atomic<bool> & stop)
    {
        ChainCodeMisses misses;
        for(const auto & group : groups)
        {
            if(stop) break;
            ChainCodeMisses read = co_await _readChainCode(group);
            if(!read.runtime_code.empty() || !read.creation_code.empty()) stop = true;
            misses.merge(std::move(read));
        }
        co_return misses;
    }

    asio::awaitable<bool> RegistryProjector::_hydratePublication(const events::ChangeRecord & row, unsigned depth)
    {
        if(depth > 32 || !row.content_hash || !row.runtime_code_hash || !row.metadata_hash || !row.entity_kind) co_return false;
        auto bytes = co_await _registry.getArtifact(*row.content_hash);
        if(!bytes && _artifacts)
        {
            std::string target = _artifacts->endpoint().target;
            if(!target.empty() && target.back() == '/') target.pop_back();
            const auto response = co_await _artifacts->request("GET",target + "/artifact/" + *row.content_hash,{});
            if(response && response->status == 200 && response->body.size() <= pt::MAX_ARTIFACT_BYTES)
                bytes = response->body;
        }
        if(!bytes || pt::artifactContentHash(*bytes) != *row.content_hash) co_return false;
        const auto bundle = pt::decodeArtifactBundle(*bytes);
        if(!bundle || bundle->kind != *row.entity_kind || bundle->name != row.name
           || bundle->metadata_hash != *row.metadata_hash || bundle->runtime_code_hash != *row.runtime_code_hash) co_return false;

        std::optional<ConnectorRecord> connector;
        std::optional<TransformationRecord> transformation;
        std::optional<ConditionRecord> condition;
        std::optional<pt::EntitySolidity> generated;
        std::string regenerated;
        if(bundle->kind == EntityKind::CONNECTOR)
        {
            const auto parsed = parse::parseFromJson<ConnectorRecord>(bundle->definition.dump(),parse::use_protobuf);
            if(!parsed || parsed->connector().name() != row.name) co_return false;
            connector = *parsed;
            const auto code = constructConnectorSolidityCode(connector->connector());
            if(!code) co_return false;
            regenerated = *code;
        }
        else if(bundle->kind == EntityKind::TRANSFORMATION)
        {
            const auto parsed = parse::parseFromJson<TransformationRecord>(bundle->definition.dump(),parse::use_protobuf);
            if(!parsed || parsed->transformation().name() != row.name || parsed->transformation().sol_src() != bundle->sol_src) co_return false;
            transformation = *parsed;
            const auto code = constructTransformationSolidityCode(transformation->transformation());
            if(!code) co_return false;
            generated = *code;
            regenerated = code->code;
        }
        else
        {
            const auto parsed = parse::parseFromJson<ConditionRecord>(bundle->definition.dump(),parse::use_protobuf);
            if(!parsed || parsed->condition().name() != row.name || parsed->condition().sol_src() != bundle->sol_src) co_return false;
            condition = *parsed;
            const auto code = constructConditionSolidityCode(condition->condition());
            if(!code) co_return false;
            generated = *code;
            regenerated = code->code;
        }
        if(regenerated != bundle->generated_solidity || pt::artifactImports(regenerated) != bundle->imports) co_return false;
        std::set<std::pair<EntityKind,std::string>> expected_dependencies;
        if(connector)
        {
            for(const auto & dimension : connector->connector().dimensions())
            {
                if(!dimension.composite().empty()) expected_dependencies.emplace(EntityKind::CONNECTOR,dimension.composite());
                for(const auto & [slot,name] : dimension.bindings())
                {
                    (void)slot;
                    if(!name.empty()) expected_dependencies.emplace(EntityKind::CONNECTOR,name);
                }
                for(const auto & transform : dimension.transformations())
                    expected_dependencies.emplace(EntityKind::TRANSFORMATION,transform.name());
            }
            if(!connector->connector().condition_name().empty())
                expected_dependencies.emplace(EntityKind::CONDITION,connector->connector().condition_name());
        }
        if(expected_dependencies.size() != bundle->dependencies.size()) co_return false;
        for(const auto & dependency : bundle->dependencies)
            if(!expected_dependencies.contains({dependency.kind,dependency.name})) co_return false;
        const bool local = row.source_id == events::LOCAL_SOURCE_ID;
        const auto entity = evmc::from_hex<chain::Address>(row.entity_address);
        EntitySource source{.source_id=row.source_id,.chain_namespace=row.chain_namespace,.chain_id=row.chain_id,
            .registry_address=row.registry_address,.content_hash=*row.content_hash,.metadata_hash=*row.metadata_hash,
            .runtime_code_hash=*row.runtime_code_hash,.block_hash=row.block_hash,.log_index=row.log_index};
        if(!local)
        {
            if(!_chain || !_compiler || !entity || bundle->solc_version != _compiler->solcVersion()
               || bundle->evm_version != evm::SOLC_SETTINGS.evm_version || !bundle->optimizer || !bundle->via_ir
               || bundle->optimizer_runs != evm::SOLC_SETTINGS.optimizer_runs) co_return false;
            const auto compiled = connector
                ? _compiler->connectorContract()
                : co_await _compiler->compileSource(row.name + ".sol",regenerated,row.name,
                    _compiler->getPTOutPath() / "artifact-replay",generated.has_value());
            if(!compiled || pt::artifactSourcesRevision(compiled->sources,row.name+".sol") != bundle->pt_revision
               || chain::bytes32ToHex(chain::keccakBytes(compiled->runtime_code)) != bundle->runtime_code_hash
               || chain::bytes32ToHex(chain::keccakBytes(compiled->creation_code)) != bundle->creation_code_hash) co_return false;
            if(generated)
            {
                if(!pt::checkEntityContract(bundle->kind,row.name,*generated,compiled->ast)) co_return false;
            }
            const auto deployed = co_await readRuntimeCode(*_chain,row.entity_address,row.block_hash);
            if(!deployed || chain::bytes32ToHex(chain::keccakBytes(*deployed)) != bundle->runtime_code_hash) co_return false;
            if(!co_await _registry.putRuntimeCode(bundle->runtime_code_hash,*deployed)) co_return false;
            auto expected_init = compiled->creation_code;
            const auto registry_address = evmc::from_hex<chain::Address>(row.registry_address);
            const auto content = evmc::from_hex<evmc::bytes32>(*row.content_hash);
            const auto metadata = evmc::from_hex<evmc::bytes32>(*row.metadata_hash);
            if(!registry_address || !content || !metadata) co_return false;
            if(connector)
            {
                const auto definition = encodeConnectorDefinition(connector->connector(), bundle->dependencies);
                if(!definition) co_return false;
                const auto arguments = pt::abi::encodeTuple({pt::abi::addressComponent(*registry_address),
                    pt::abi::bytes32Component(*content), pt::abi::bytes32Component(*metadata), *definition});
                expected_init.insert(expected_init.end(), arguments.begin(), arguments.end());
            }
            else
            {
                expected_init.insert(expected_init.end(),content->bytes,content->bytes+32);
                expected_init.insert(expected_init.end(),metadata->bytes,metadata->bytes+32);
            }
            // The CREATE2 address commits to the creation code, so the code rebuilt from the
            // artifact is the code the chain ran exactly when it yields the entity's address
            // with the publication's sender and salt. No transaction is read, so a publication
            // sent through any relay is covered.
            const auto create2 = publishedCreate2(rowTopics(row), row.data_hex);
            if(!create2) co_return false;
            const pt::Publication publication{.kind = bundle->kind, .name = row.name,
                .content_hash = *content, .metadata_hash = *metadata, .salt = create2->salt};
            if(pt::predictEntityAddress(*registry_address, publication, create2->publisher, expected_init) != *entity)
            {
                spdlog::error("[RegistryProjector] the artifact of {} '{}' does not rebuild the creation code deployed at {}",
                    pt::entityKindName(bundle->kind), row.name, row.entity_address);
                co_return false;
            }
            if(!co_await _registry.hasChainCreationCode(row.source_id, *entity)
               && !co_await _registry.putChainCreationCode(row.source_id, *entity, expected_init)) co_return false;
            for(const auto & dependency : bundle->dependencies)
            {
                const auto key = std::vector<pt::abi::Component>{pt::abi::uintComponent(static_cast<unsigned>(dependency.kind)),pt::abi::stringComponent(dependency.name)};
                const auto resolved = co_await _chain->callAtBlock(row.registry_address,encodeCall("resolve(uint8,string)",key),row.block_hash);
                const auto owner = co_await _chain->callAtBlock(row.registry_address,encodeCall("ownerOf(uint8,string)",key),row.block_hash);
                if(!resolved || !owner) co_return false;
                const auto dependency_address = rpc::addressFromWord(*resolved,"resolve");
                const auto dependency_owner = rpc::addressFromWord(*owner,"ownerOf");
                if(!dependency_address || !dependency_owner) co_return false;
                const auto dependency_content = co_await _chain->callAtBlock(*dependency_address,encodeCall("contentHash()",{}),row.block_hash);
                const auto dependency_metadata = co_await _chain->callAtBlock(*dependency_address,encodeCall("metadataHash()",{}),row.block_hash);
                const auto runtime = co_await readRuntimeCode(*_chain,*dependency_address,row.block_hash);
                if(!dependency_content || chain::normalizeHex(*dependency_content) != dependency.content_hash || !dependency_metadata || !runtime) co_return false;
                const auto execution = co_await _chain->callAtBlock(row.registry_address, encodeCall("executionHash(uint8,string)",key),row.block_hash);
                if(!execution || chain::normalizeHex(*execution) != dependency.execution_hash) co_return false;
                if(const auto existing = co_await _registry.getEntityLocation(dependency.kind,dependency.name);
                    existing && existing->source.source_id == row.source_id && existing->source.content_hash == dependency.content_hash) continue;
                // The dependency is hydrated from its own publication log, which carries the
                // sender and salt its creation code is proven with.
                const auto dependency_entity = evmc::from_hex<chain::Address>(*dependency_address);
                if(!dependency_entity) co_return false;
                const auto location = co_await rpc::findEntityPublication(
                    *_chain, row.registry_address, dependency.kind, dependency.name, *dependency_entity, row.block_number);
                if(!location || !*location || (**location).topics.size() > 4)
                {
                    spdlog::error("[RegistryProjector] cannot locate the publication of {} '{}'",
                        pt::entityKindName(dependency.kind), dependency.name);
                    co_return false;
                }
                auto child = row;
                child.block_hash=(**location).block_hash;
                child.block_number=(**location).block_number;
                child.tx_hash=(**location).tx_hash;
                child.log_index=(**location).log_index;
                child.data_hex=(**location).data_hex;
                child.topics={};
                for(std::size_t i = 0; i < (**location).topics.size(); ++i) child.topics[i]=(**location).topics[i];
                child.name=dependency.name;
                child.entity_kind=dependency.kind;
                child.entity_address=*dependency_address;
                child.owner=*dependency_owner;
                child.content_hash=dependency.content_hash;
                child.metadata_hash=chain::normalizeHex(*dependency_metadata);
                child.runtime_code_hash=chain::bytes32ToHex(chain::keccakBytes(*runtime));
                if(!co_await _hydratePublication(child,depth+1)) co_return false;
            }
        }
        if(!co_await _registry.putArtifact(*row.content_hash,*bytes)) co_return false;
        if(local && co_await _registry.hasLocalEntity(bundle->kind,row.name))
            co_return co_await _registry.updateLocalVersionHashes(bundle->kind,row.name,source);
        const auto address = local ? chain::Address{} : *entity;
        if(connector)
        {
            connector->set_owner(row.owner);
            co_return co_await _registry.addConnectorVersion(source,address,std::move(*connector),std::nullopt);
        }
        if(transformation)
        {
            transformation->set_owner(row.owner);
            co_return co_await _registry.addTransformationVersion(source,address,std::move(*transformation));
        }
        condition->set_owner(row.owner);
        co_return co_await _registry.addConditionVersion(source,address,std::move(*condition));
    }

    asio::awaitable<bool> RegistryProjector::_recordOriginEntity(
        const std::string & source_id,
        const pt::OriginProtocol & protocol,
        const chain::Address & origin,
        const EntityKind kind,
        const std::string & name,
        const chain::Address & entity,
        const std::int64_t block,
        const unsigned depth)
    {
        if(depth > 32) co_return false;
        if(co_await _registry.getOriginEntity(source_id, entity)) co_return true;

        const std::string label = std::format("{} '{}' at {} ({})",
            pt::entityKindName(kind), name, chain::addressToHex(entity), protocol.label());
        const auto recovered = co_await rpc::recoverOriginPublication(*_chain, protocol, origin, kind, name, entity, block);
        if(!recovered)
        {
            spdlog::error("[RegistryProjector] cannot recover the publication of {}: {}", label, recovered.error().message);
            co_return false;
        }
        if(!*recovered)
        {
            spdlog::error("[RegistryProjector] the publication of {} is not found in {}", label, chain::addressToHex(origin));
            co_return false;
        }
        const rpc::OriginPublication & publication = **recovered;

        const std::string runtime_code_hash = chain::bytes32ToHex(chain::keccakBytes(publication.runtime_code));
        if(!co_await _registry.putRuntimeCode(runtime_code_hash, publication.runtime_code)) co_return false;
        if(publication.creation_code)
        {
            if(!co_await _registry.putChainCreationCode(source_id, entity, *publication.creation_code)) co_return false;
        }
        else
        {
            spdlog::warn("[RegistryProjector] the creation code of {} cannot be recovered from its publication "
                "transaction (a relay that builds the call on chain); it cannot be simulated", label);
        }

        OriginEntity record{.kind = kind, .name = name, .address = entity, .origin = origin,
            .protocol_id = protocol.protocolId(), .protocol_version = protocol.protocol_version,
            .runtime_code_hash = runtime_code_hash};
        if(kind == EntityKind::CONNECTOR)
        {
            const auto announced = protocol.connectorDefinition(publication.location.data_hex, publication.location.topics);
            if(!announced)
            {
                spdlog::error("[RegistryProjector] the definition of {} cannot be decoded from its announcement", label);
                co_return false;
            }
            const ConnectorRecord & definition = *announced;
            const auto pins = co_await rpc::readConnectorPins(*_chain, protocol, entity, definition.connector(), block);
            if(!pins)
            {
                spdlog::error("[RegistryProjector] cannot read the pins of {}: {}", label, pins.error().message);
                co_return false;
            }
            for(const pt::DependencyPin & pin : *pins)
            {
                if(!co_await _recordOriginEntity(source_id, protocol, origin, pin.kind, pin.name, pin.address, block, depth + 1))
                {
                    co_return false;
                }
            }
            if(!co_await _registry.putDependencyPins(source_id, entity, *pins)) co_return false;
            auto serialized = parse::parseToJson(definition, parse::use_protobuf);
            if(!serialized) co_return false;
            record.definition = std::move(*serialized);
        }
        // Recorded last: a recorded entity has its code and, for a connector, its pins.
        co_return co_await _registry.putOriginEntity(source_id, record);
    }

    asio::awaitable<std::optional<absl::flat_hash_map<std::string, Connector>>> RegistryProjector::_pinnedConnectors(
        const std::string & source_id,
        const chain::Address & connector)
    {
        absl::flat_hash_map<std::string, Connector> connectors;
        std::set<chain::Address> visited{connector};
        std::vector<chain::Address> pending{connector};
        while(!pending.empty())
        {
            const chain::Address current = pending.back();
            pending.pop_back();
            const auto pins = co_await _registry.getDependencyPins(source_id, current);
            if(!pins) co_return std::nullopt;
            for(const pt::DependencyPin & pin : *pins)
            {
                if(pin.kind != EntityKind::CONNECTOR || !visited.insert(pin.address).second) continue;
                const auto entity = co_await _registry.getOriginEntity(source_id, pin.address);
                if(!entity) co_return std::nullopt;
                const auto record = parse::parseFromJson<ConnectorRecord>(entity->definition, parse::use_protobuf);
                if(!record) co_return std::nullopt;
                // ponytail: the graph resolves connectors by name, so two pinned connectors
                // sharing a name in one graph cannot be told apart; key the graph by address if
                // an origin connector ever needs it.
                if(!connectors.try_emplace(pin.name, record->connector()).second)
                {
                    spdlog::error("[RegistryProjector] connector {} pins two connectors named '{}'",
                        chain::addressToHex(connector), pin.name);
                    co_return std::nullopt;
                }
                pending.push_back(pin.address);
            }
        }
        co_return connectors;
    }

    asio::awaitable<bool> RegistryProjector::_materializeImport(const events::ChangeRecord & row)
    {
        if(row.source_id == events::LOCAL_SOURCE_ID) co_return true;

        const auto data = evmc::from_hex(row.data_hex);
        const auto origin = data ? chain::readAddressWord(data->data(), data->size(), 128) : std::nullopt;
        const auto entity = evmc::from_hex<chain::Address>(row.entity_address);
        if(!_chain || !origin || !entity || !row.entity_kind)
        {
            spdlog::error("[RegistryProjector] cannot materialize the import of '{}' at block={} log_index={}",
                row.name, row.block_number, row.log_index);
            co_return false;
        }
        const EntityKind kind = *row.entity_kind;
        const std::string origin_hex = chain::addressToHex(*origin);
        if(!_origin_protocols.contains(origin_hex))
        {
            const auto identified = co_await rpc::identifyOriginProtocol(*_chain, origin_hex);
            if(!identified)
            {
                spdlog::error("[RegistryProjector] cannot materialize the import of '{}': {}", row.name, identified.error());
                co_return false;
            }
            _origin_protocols[origin_hex] = *identified;
        }
        const pt::OriginProtocol & protocol = *_origin_protocols.at(origin_hex);
        if(!co_await _recordOriginEntity(row.source_id, protocol, *origin, kind, row.name, *entity, row.block_number)) co_return false;
        const auto recorded = co_await _registry.getOriginEntity(row.source_id, *entity);
        if(!recorded) co_return false;

        const auto content_word = co_await _chain->callAtBlock(row.entity_address, encodeCall("contentHash()", {}), row.block_hash);
        const auto metadata_word = co_await _chain->callAtBlock(row.entity_address, encodeCall("metadataHash()", {}), row.block_hash);
        const auto content_hash = content_word ? bytes32FromWord(*content_word) : std::nullopt;
        const auto metadata_hash = metadata_word ? bytes32FromWord(*metadata_word) : std::nullopt;
        if(!content_hash || !metadata_hash)
        {
            spdlog::error("[RegistryProjector] cannot read the identity of imported {} '{}'", pt::entityKindName(kind), row.name);
            co_return false;
        }

        const EntitySource source{
            .source_id = row.source_id,
            .chain_namespace = row.chain_namespace,
            .chain_id = row.chain_id,
            .registry_address = row.registry_address,
            .content_hash = *content_hash,
            .metadata_hash = *metadata_hash,
            .runtime_code_hash = recorded->runtime_code_hash,
            .block_hash = row.block_hash,
            .log_index = row.log_index};

        if(kind == EntityKind::CONNECTOR)
        {
            auto record = parse::parseFromJson<ConnectorRecord>(recorded->definition, parse::use_protobuf);
            const auto format_word = co_await _chain->callAtBlock(row.entity_address, encodeCall("getFormatHash()", {}), row.block_hash);
            const auto format_hash = format_word ? evmc::from_hex<evmc::bytes32>(*format_word) : std::nullopt;
            auto pinned = co_await _pinnedConnectors(row.source_id, *entity);
            if(!record || !format_hash || !pinned)
            {
                spdlog::error("[RegistryProjector] cannot build the record of imported connector '{}'", row.name);
                co_return false;
            }
            record->set_owner(row.owner);
            co_return co_await _registry.addConnectorVersion(source, *entity, std::move(*record), *format_hash, std::move(*pinned));
        }

        const auto args_word = co_await _chain->callAtBlock(row.entity_address, encodeCall("getArgsCount()", {}), row.block_hash);
        const auto args_count = args_word
            ? rpc::uint64FromWord(*args_word, "getArgsCount")
            : std::expected<std::uint64_t, rpc::RpcError>(std::unexpected(args_word.error()));
        if(!args_count || *args_count > std::numeric_limits<std::uint32_t>::max())
        {
            spdlog::error("[RegistryProjector] cannot read the argument count of imported {} '{}'", pt::entityKindName(kind), row.name);
            co_return false;
        }
        if(kind == EntityKind::TRANSFORMATION)
        {
            TransformationRecord record;
            record.mutable_transformation()->set_name(row.name);
            record.mutable_transformation()->set_args_count(static_cast<std::uint32_t>(*args_count));
            record.set_owner(row.owner);
            co_return co_await _registry.addTransformationVersion(source, *entity, std::move(record));
        }
        ConditionRecord record;
        record.mutable_condition()->set_name(row.name);
        record.mutable_condition()->set_args_count(static_cast<std::uint32_t>(*args_count));
        record.set_owner(row.owner);
        co_return co_await _registry.addConditionVersion(source, *entity, std::move(record));
    }

    asio::awaitable<bool> RegistryProjector::_materializeOne(const events::ChangeRecord & row)
    {
        const std::vector<std::string> topics = rowTopics(row);
        if(!topics.empty() && topics[0] == pt::eventTopic(pt::ENTITY_PUBLISHED_SIGNATURE))
            co_return co_await _hydratePublication(row);
        if(isImported(topics)) co_return co_await _materializeImport(row);

        // Chain versions are canonical: a remote event is written even when a local
        // version of the same name is already resolved, and the difference is recorded.
        // Local events keep the strict equality check that guards the
        // POST-then-project path.
        const bool local_source = row.source_id == events::LOCAL_SOURCE_ID;

        EntitySource source{
            .source_id = row.source_id,
            .chain_namespace = row.chain_namespace,
            .chain_id = row.chain_id,
            .registry_address = row.registry_address,
            .content_hash = row.content_hash.value_or(""),
            .metadata_hash = row.metadata_hash.value_or(""),
            .runtime_code_hash = row.runtime_code_hash.value_or(""),
            .block_hash = row.block_hash,
            .log_index = row.log_index
        };
        const auto materializedAddress = [&row](const chain::Address & decoded)
        {
            if(row.entity_address == events::EPHEMERAL_ENTITY_ADDRESS) return chain::Address{};
            return evmc::from_hex<chain::Address>(row.entity_address).value_or(decoded);
        };

        // A chain version whose content differs from the version currently resolved for
        // the name. Recorded for operators; the chain version still takes precedence.
        const auto definitionConflict = [&](const EntityKind kind, const std::string & name) -> asio::awaitable<bool>
        {
            if(local_source) co_return false;
            const auto existing = co_await _registry.getEntityLocation(kind, name);
            co_return existing
                && ((!existing->source.content_hash.empty() && existing->source.content_hash != source.content_hash)
                    || (!existing->source.metadata_hash.empty() && existing->source.metadata_hash != source.metadata_hash));
        };

        const auto kindFromEvent = [](const std::string_view event_type) -> std::optional<EntityKind>
        {
            if(event_type == events::CONNECTOR_REMOVED_TYPE) return EntityKind::CONNECTOR;
            if(event_type == events::TRANSFORMATION_REMOVED_TYPE) return EntityKind::TRANSFORMATION;
            if(event_type == events::CONDITION_REMOVED_TYPE) return EntityKind::CONDITION;
            return std::nullopt;
        };

        if(const auto kind = kindFromEvent(row.event_type))
        {
            co_return co_await _registry.removeEntityVersion(*kind, row.source_id, row.name);
        }

        if(row.event_type == events::ENTITY_OWNER_CHANGED_TYPE)
        {
            if(!row.entity_kind || !row.old_owner) co_return false;
            const EntityKind kind = *row.entity_kind;
            const auto old_owner = evmc::from_hex<chain::Address>(*row.old_owner);
            const auto new_owner = evmc::from_hex<chain::Address>(row.owner);
            if(!old_owner || !new_owner) co_return false;
            co_return co_await _registry.changeEntityOwner(
                kind, row.source_id, row.name, *old_owner, *new_owner);
        }

        // ---- transformation_added ----
        if(row.event_type == events::TRANSFORMATION_ADDED_TYPE)
        {
            const auto event = pt::decodeTransformationAddedEvent(row.data_hex, topics);
            if(!event)
            {
                spdlog::error("[RegistryProjector] Undecodable transformation_added at block={} log_index={} — "
                    "will retry, then poison-skip",
                    row.block_number, row.log_index);
                co_return false;
            }

            if(const auto existing = co_await _registry.getTransformationRecordHandle(event->name))
            {
                source.definition_conflict = co_await definitionConflict(EntityKind::TRANSFORMATION, event->name);
                const TransformationRecord & rec = **existing;
                const bool diverges = rec.transformation().args_count() != event->args_count
                    || chain::normalizeHex(rec.owner()) != chain::addressToHex(event->owner);
                if(local_source)
                {
                    if(diverges)
                    {
                        spdlog::error("[RegistryProjector] transformation '{}' diverges from chain "
                            "(existing owner={} args={}, chain owner={} args={}) — will retry, then poison-skip",
                            event->name, rec.owner(), rec.transformation().args_count(),
                            chain::addressToHex(event->owner), event->args_count);
                        co_return false;
                    }
                    // Already present with the same definition; a rebuild may have changed its code.
                    co_return co_await _registry.updateLocalVersionHashes(EntityKind::TRANSFORMATION, event->name, source);
                }
                if(diverges)
                {
                    spdlog::warn("[RegistryProjector] transformation '{}' on source '{}' differs from the "
                        "resolved version (resolved owner={} args={}, chain owner={} args={}); "
                        "the chain version takes precedence",
                        event->name, row.source_id, rec.owner(), rec.transformation().args_count(),
                        chain::addressToHex(event->owner), event->args_count);
                }
            }

            const std::optional<ChainCodeFetch> chain_code = local_source ? std::nullopt : chainCodeFetchFor(row);
            if(chain_code && !co_await _storeChainCode(*chain_code))
            {
                co_return false;
            }

            TransformationRecord record;
            record.mutable_transformation()->set_name(event->name);
            record.mutable_transformation()->set_args_count(event->args_count);
            record.set_owner(chain::addressToHex(event->owner));

            co_return co_await _registry.addTransformationVersion(
                source, materializedAddress(event->transformation_address), std::move(record));
        }

        // ---- condition_added ----
        if(row.event_type == events::CONDITION_ADDED_TYPE)
        {
            const auto event = pt::decodeConditionAddedEvent(row.data_hex, topics);
            if(!event)
            {
                spdlog::error("[RegistryProjector] Undecodable condition_added at block={} log_index={} — "
                    "will retry, then poison-skip",
                    row.block_number, row.log_index);
                co_return false;
            }

            if(const auto existing = co_await _registry.getConditionRecordHandle(event->name))
            {
                source.definition_conflict = co_await definitionConflict(EntityKind::CONDITION, event->name);
                const ConditionRecord & rec = **existing;
                const bool diverges = rec.condition().args_count() != event->args_count
                    || chain::normalizeHex(rec.owner()) != chain::addressToHex(event->owner);
                if(local_source)
                {
                    if(diverges)
                    {
                        spdlog::error("[RegistryProjector] condition '{}' diverges from chain "
                            "(existing owner={} args={}, chain owner={} args={}) — will retry, then poison-skip",
                            event->name, rec.owner(), rec.condition().args_count(),
                            chain::addressToHex(event->owner), event->args_count);
                        co_return false;
                    }
                    // Already present with the same definition; a rebuild may have changed its code.
                    co_return co_await _registry.updateLocalVersionHashes(EntityKind::CONDITION, event->name, source);
                }
                if(diverges)
                {
                    spdlog::warn("[RegistryProjector] condition '{}' on source '{}' differs from the "
                        "resolved version (resolved owner={} args={}, chain owner={} args={}); "
                        "the chain version takes precedence",
                        event->name, row.source_id, rec.owner(), rec.condition().args_count(),
                        chain::addressToHex(event->owner), event->args_count);
                }
            }

            const std::optional<ChainCodeFetch> chain_code = local_source ? std::nullopt : chainCodeFetchFor(row);
            if(chain_code && !co_await _storeChainCode(*chain_code))
            {
                co_return false;
            }

            ConditionRecord record;
            record.mutable_condition()->set_name(event->name);
            record.mutable_condition()->set_args_count(event->args_count);
            record.set_owner(chain::addressToHex(event->owner));

            co_return co_await _registry.addConditionVersion(
                source, materializedAddress(event->condition_address), std::move(record));
        }

        // ---- connector_added ----
        if(row.event_type == events::CONNECTOR_ADDED_TYPE)
        {
            const auto event = pt::decodeConnectorAddedEvent(row.data_hex, topics);
            if(!event)
            {
                spdlog::error("[RegistryProjector] Undecodable connector_added at block={} log_index={} — "
                    "will retry, then poison-skip",
                    row.block_number, row.log_index);
                co_return false;
            }

            if(const auto existing = co_await _registry.getConnectorRecordHandle(event->name))
            {
                source.definition_conflict = co_await definitionConflict(EntityKind::CONNECTOR, event->name);
                const ConnectorRecord & rec = **existing;
                const bool diverges = chain::normalizeHex(rec.owner()) != chain::addressToHex(event->owner);
                if(local_source)
                {
                    if(diverges)
                    {
                        spdlog::error("[RegistryProjector] connector '{}' diverges from chain "
                            "(existing owner={}, chain owner={}) — will retry, then poison-skip",
                            event->name, rec.owner(), chain::addressToHex(event->owner));
                        co_return false;
                    }
                    // Already present with the same definition; a rebuild may have changed its code.
                    co_return co_await _registry.updateLocalVersionHashes(EntityKind::CONNECTOR, event->name, source);
                }
                if(diverges)
                {
                    spdlog::warn("[RegistryProjector] connector '{}' on source '{}' differs from the "
                        "resolved version (resolved owner={}, chain owner={}); "
                        "the chain version takes precedence",
                        event->name, row.source_id, rec.owner(), chain::addressToHex(event->owner));
                }
            }

            // Pass the chain-emitted format hash so the registry refuses to store a locally-recomputed
            // hash that disagrees with the chain (keeps POST response/event and registry GET/feed in sync).
            // The PT contract emits a keccak-derived (never all-zero) hash; an all-zero word means the
            // log carried none, so let the registry fall back to its locally computed hash.
            std::optional<evmc::bytes32> expected_format_hash;
            if(!chain::equalBytes32(event->format_hash, evmc::bytes32{}))
            {
                expected_format_hash = event->format_hash;
            }

            ConnectorRecord record = pt::buildConnectorRecordFromEvent(*event);
            const std::optional<ChainCodeFetch> chain_code = local_source ? std::nullopt : chainCodeFetchFor(row);
            if(!local_source && !co_await _backfillDependencies(source, row.block_hash, row.block_number, record.connector()))
            {
                co_return false;
            }
            if(chain_code && !co_await _storeChainCode(*chain_code))
            {
                co_return false;
            }
            co_return co_await _registry.addConnectorVersion(
                source, materializedAddress(event->connector_address), std::move(record), expected_format_hash);
        }

        // Unknown event type — cannot be materialized; the error log records the row
        // before projectBatch's retry budget poison-skips it.
        spdlog::error("[RegistryProjector] Unknown event_type='{}' at block={} log_index={} — will retry, then poison-skip",
            row.event_type, row.block_number, row.log_index);
        co_return false;
    }
}
