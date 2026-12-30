#include <format>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

// Before any header reaching abseil through protobuf, so abseil's templates are defined with
// C4702 off (see absl_containers.hpp).
#include "absl_containers.hpp"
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
#include "artifact.hpp"
#include "entity_source.hpp"
#include "evm.hpp"

namespace dcn::registry
{
    namespace
    {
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
            if(!ok && _defer_dead_letters.load(std::memory_order_acquire))
            {
                _failing_seq = 0;
                _failure_count = 0;
                break;
            }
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

    asio::awaitable<bool> RegistryProjector::_materializeOne(const events::ChangeRecord & row)
    {
        if(!row.content_hash || !row.entity_kind) co_return false;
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
        if(!bundle || bundle->kind != *row.entity_kind || bundle->name != row.name) co_return false;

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
            if(!validateConnector(connector->connector())) co_return false;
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
        std::shared_ptr<const chain::ResolvedScalarEntries> verified_scalars;
        EntitySource source{.source_id=row.source_id,.chain_namespace=row.chain_namespace,.chain_id=row.chain_id,
            .registry_address=row.registry_address,.content_hash=*row.content_hash,
            .block_hash=row.block_hash,.log_index=row.log_index};
        if(!local)
        {
            if(!_chain || !_compiler || !entity || bundle->solc_version != _compiler->solcVersion()
               || bundle->evm_version != evm::SOLC_SETTINGS.evm_version || !bundle->optimizer || !bundle->via_ir
               || bundle->optimizer_runs != evm::SOLC_SETTINGS.optimizer_runs
               || bundle->cbor_metadata != evm::SOLC_SETTINGS.cbor_metadata) co_return false;
            const auto compiled = connector
                ? _compiler->connectorContract()
                : co_await _compiler->compileSource(row.name + ".sol",regenerated,row.name,
                    _compiler->getPTOutPath() / "artifact-replay",generated.has_value());
            if(!compiled || pt::artifactSourcesRevision(compiled->sources, row.name + ".sol") != bundle->pt_revision)
                co_return false;
            if(generated)
            {
                if(!pt::checkEntityContract(bundle->kind,row.name,*generated,compiled->ast)) co_return false;
            }
            const auto registry_address = evmc::from_hex<chain::Address>(row.registry_address);
            const auto content = evmc::from_hex<evmc::bytes32>(*row.content_hash);
            const auto author = evmc::from_hex<chain::Address>(row.author);
            if(!registry_address || !content || !author) co_return false;
            const pt::Publication publication{.kind = bundle->kind, .name = row.name, .content_hash = *content};

            // The publication is proven before any dependency is read, from what it carries alone:
            // a connector's clone, implementation and pins, then the CREATE2 address.
            std::vector<std::uint8_t> creation_code;
            std::optional<pt::ConnectorClone> clone;
            if(connector)
            {
                const auto clone_runtime = co_await readRuntimeCode(*_chain, row.entity_address, row.block_hash);
                if(!clone_runtime) co_return false;
                clone = pt::decodeConnectorClone(*clone_runtime);
                if(!clone || clone->dependencies.size() != bundle->dependencies.size()) co_return false;

                // The implementation runs this server's ConnectorBase; an address proven once is
                // archived with the local creation code, which replay deploys.
                const auto implementation = co_await _registry.getChainEntity(row.source_id, clone->implementation);
                if(!implementation || implementation->creation_code != compiled->creation_code)
                {
                    const std::string implementation_hex = chain::addressToHex(clone->implementation);
                    const auto implementation_code = co_await readRuntimeCode(*_chain, implementation_hex, row.block_hash);
                    if(implementation_code != compiled->runtime_code)
                    {
                        std::string implementation_hash = "none";
                        if(implementation_code) implementation_hash = chain::bytes32ToHex(chain::keccakBytes(*implementation_code));
                        spdlog::error("[RegistryProjector] connector '{}' clones {}, whose code (hash {}) is not this server's "
                            "ConnectorBase (hash {}): the server's solc or PT sources differ from the deployment's",
                            row.name, implementation_hex,
                            implementation_hash,
                            chain::bytes32ToHex(chain::keccakBytes(compiled->runtime_code)));
                        co_return false;
                    }
                    if(!co_await _registry.putChainCreationCode(row.source_id, clone->implementation, compiled->creation_code))
                        co_return false;
                }

                // Pin i is the artifact's dependency i: the definition lists dependencies in one order.
                pt::DependencyAddresses addresses;
                for(std::size_t i = 0; i < bundle->dependencies.size(); ++i)
                {
                    const auto & dependency = bundle->dependencies[i];
                    if(clone->dependencies[i].first != dependency.kind) co_return false;
                    addresses.emplace(pt::DependencyKey{dependency.kind, dependency.name}, clone->dependencies[i].second);
                }

                // Rebuilding with no registry keeps validation independent of mutable name lookups.
                const auto definition = encodeConnectorDefinition(connector->connector(), addresses);
                if(!definition) co_return false;
                const auto built = co_await _chain->callAtBlock(chain::addressToHex(clone->implementation),
                    chain::bytesToHex(pt::encodeConnectorBuildCall(
                        chain::Address{}, *author, publication, definition->bytes, definition->dependency_names)),
                    row.block_hash);
                const auto built_bytes = built ? evmc::from_hex(*built) : std::nullopt;
                const auto args = built_bytes ? pt::decodeConnectorBuildResult(*built_bytes) : std::nullopt;
                if(!args) co_return false;
                creation_code = pt::connectorCloneCode(clone->implementation, *args);
                if(std::vector<std::uint8_t>(creation_code.begin() + pt::CLONE_CREATION_PREFIX, creation_code.end()) != *clone_runtime)
                    co_return false;
            }
            else
            {
                creation_code = compiled->creation_code;
                creation_code.insert(creation_code.end(), content->bytes, content->bytes + 32);
            }

            // The CREATE2 address commits to the creation code, so the code rebuilt from the
            // artifact is the code the chain ran exactly when it yields the entity's address under
            // the publication's name. No transaction is read, so a publication sent through any
            // relay is covered.
            if(pt::predictEntityAddress(*registry_address, bundle->kind, row.name, creation_code) != *entity)
            {
                spdlog::error("[RegistryProjector] the artifact of {} '{}' does not rebuild the code deployed at {}",
                    pt::entityKindName(bundle->kind), row.name, row.entity_address);
                co_return false;
            }

            if(connector)
            {
                // Each pin is an entity this projector verified earlier, with the content hash the
                // artifact names. Dependencies are published, and so projected, before dependents.
                absl::flat_hash_map<std::string, std::shared_ptr<const chain::ResolvedScalarEntries>> child_scalars;
                for(std::size_t i = 0; i < bundle->dependencies.size(); ++i)
                {
                    const auto & dependency = bundle->dependencies[i];
                    const chain::Address & pinned = clone->dependencies[i].second;
                    const auto archived = co_await _registry.getChainEntity(row.source_id, pinned);
                    if(!archived)
                    {
                        spdlog::error("[RegistryProjector] connector '{}' depends on {} '{}' at {}, which is not projected: "
                            "its publication failed to project (see the dead-lettered rows) or came before the block "
                            "ingestion started from",
                            row.name, pt::entityKindName(dependency.kind), dependency.name, chain::addressToHex(pinned));
                        co_return false;
                    }
                    if(archived->content_hash != dependency.content_hash
                       || (dependency.kind == EntityKind::CONNECTOR && !archived->scalars))
                    {
                        spdlog::error("[RegistryProjector] connector '{}' pins {} '{}' at {}, published with content {} rather than {}",
                            row.name, pt::entityKindName(dependency.kind), dependency.name, chain::addressToHex(pinned),
                            archived->content_hash, dependency.content_hash);
                        co_return false;
                    }
                    if(dependency.kind == EntityKind::CONNECTOR) child_scalars.emplace(dependency.name, archived->scalars);
                }
                auto resolved = resolveConnectorScalars(connector->connector(), child_scalars);
                if(!resolved) co_return false;
                verified_scalars = std::make_shared<const chain::ResolvedScalarEntries>(std::move(*resolved));
            }
            else
            {
                // The runtime the creation code deployed is kept under the content hash, which
                // determines it.
                const auto deployed = co_await readRuntimeCode(*_chain,row.entity_address,row.block_hash);
                if(!deployed || !co_await _registry.putRuntimeCode(*row.content_hash,*deployed)) co_return false;
            }
            // The creation code is kept under the entity for replay, with what dependents check.
            if(!co_await _registry.putChainEntity(row.source_id, *entity, ChainEntity{
                   .creation_code = std::move(creation_code), .content_hash = *row.content_hash, .scalars = verified_scalars}))
                co_return false;
        }
        if(!co_await _registry.putArtifact(*row.content_hash,*bytes)) co_return false;
        // A chain version whose content differs from the version currently resolved for the name
        // is recorded for operators; the chain version still takes precedence.
        if(!local)
        {
            const auto existing = co_await _registry.getEntityLocation(bundle->kind,row.name);
            source.definition_conflict = existing
                && !existing->source.content_hash.empty() && existing->source.content_hash != source.content_hash;
        }
        if(local && co_await _registry.hasLocalEntity(bundle->kind,row.name))
            co_return co_await _registry.updateLocalVersionHashes(bundle->kind,row.name,source);
        const auto address = local ? chain::Address{} : *entity;
        if(connector)
        {
            connector->set_author(row.author);
            co_return co_await _registry.addConnectorVersion(source,address,std::move(*connector),std::nullopt,verified_scalars);
        }
        if(transformation)
        {
            transformation->set_author(row.author);
            co_return co_await _registry.addTransformationVersion(source,address,std::move(*transformation));
        }
        condition->set_author(row.author);
        co_return co_await _registry.addConditionVersion(source,address,std::move(*condition));
    }
}
