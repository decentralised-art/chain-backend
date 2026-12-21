# Operating Contracts API 0.4.0

This release runs one chain and one project per local process. Use Node.js 22.13+ and a private filesystem with SQLite WAL and locking. The server and all upstream URLs use HTTP loopback. Never expose the listener directly. The default Hardhat stack keeps its database in memory and permits local compilation of trusted development fixtures. Use disposable identities only. For the API contract see [HTTP examples](../submodule/api-spec/apis/chain/contracts/README.md).

## Start and isolate

Run `npm start` with `DCN_CONTRACTS_RPC`, `DCN_CONTRACTS_CHAIN_ID` and an absolute private `DCN_CONTRACTS_DIR`. The process binds 127.0.0.1. Use distinct OS accounts and secret stores per project. With a shared inventory the process selects exactly one project via `DCN_PROJECT`, writes under its name and takes an exclusive writer lease. Supply only the selected project's keys as environment secrets. Use separate PT and EVM accounts, including across instances. Keep the same inventory on all operator-controlled processes. The inventory cannot coordinate arbitrary wallets or unlisted instances.

Use one `DCN_CONTRACTS_DIR` across projects. The CLI pins the sorted nonsecret account and port assignment as `.dcn-wallets-CHAIN.json` there and checks it on every restart. Grant each service identity read access to that file and private access to its own project directory only. Provision the file under a trusted account before running split accounts. Change assignments only with writers stopped and outstanding PT and EVM nonces reconciled. Rotation of credentials is independent. A second host-local SQLite lease per address prevents concurrent use of the same chain and wallet by different deployments under one POSIX identity. This lock does not coordinate machines, containers with separate temporary directories, or unrelated OS users. Use a single host and one writer per sender. In combined mode list PT publisher accounts in `pt_senders` and use one PT gateway.

For disposable chain 31337 a dedicated `DCN_CONTRACTS_API_KEY` with 24–256 printable ASCII bytes allows all scopes. Replace it with scoped grants for real use. The header is `X-DCN-Contracts-Key`. Rotate by adding a new grant under another secret name, restarting, switching the client and removing the old grant on restart. The JSON structure of `DCN_PROJECTS` is shown below. This example grants only reads. Reserve all actual PT senders, use real addresses instead of the examples and provision a generated secret in `DCN_KEY_STUDIO_READ`.

```json
{
  "chain_id": 12345,
  "pt_senders": ["0x0000000000000000000000000000000000000001"],
  "projects": [{
    "project": "studio", "port": 18787,
    "senders": ["0x0000000000000000000000000000000000000002"],
    "access": [{"secret":"DCN_KEY_STUDIO_READ","scopes":["read"]}]
  }]
}
```

Scopes are `read` for GET and call/discover, `compile`, `simulate`, `follow` for follow/watch changes, `prepare`, `send`, `confirm` for confirm/status and `admin` for index writes and metrics. The optional `DCN_PT_LOCAL_URL` must point to a separate bare loopback origin with its own PT authentication.

## Chain identity and relay

For other chain IDs configure the inventory, a positive `DCN_CONTRACTS_CONFIRMATIONS`, a second distinct loopback `DCN_REFERENCE_RPC`, and `DCN_TRACE_PROFILE` containing the following fields.

| Field | Required evidence |
| --- | --- |
| format, genesis | `structLogs-v1`, lowercase genesis hash |
| block, block_hash | integer confirmed historical height and expected canonical block hash |
| tx_hash | successful transaction in that block, with a nonempty supported opcode trace |
| to, data, output | deployed target, calldata and expected return bytes from a deterministic historical call, gas 3000000 |

Choose independent readers for the same network. Confirm endpoint capabilities and archive depth separately. The control compares chain identity, current heights and the confirmed block hash. Even temporary skew can put the service on hold. In this profile the service also compares independent trace projections, receipt identity, gas, output, frame and access evidence. Both readers must support the pinned format. Disagreement or missing execution evidence stops strict coverage. Two agreeing providers can share the same implementation defect. A single-node development run reports `evidence_source=primary`. Adding a control node requires replay of older primary-only observations. The service refuses startup on an invalid probe. After start check `GET /ready`, its flags, reasons and alerts, in addition to liveness at `GET /health`. Diagnostic reads can remain available while readiness is false. A lower height alone cannot authorize pruning a production catalogue. A disposable Hardhat reset may legitimately rewind state. Use fresh storage when changing chains.

Relay defaults off outside chain 31337. Set `DCN_RELAY=enabled` and provision distinct allowed senders to allow proposals and signed broadcasts. Set `DCN_RELAY_FILE` to an operator-controlled file for a live stop switch. Only the text `enabled` permits new work. Remove this value to block new prepare/send requests while retaining confirmation. In-flight signatures may still be used. The HTTP server accepts signed transaction bytes and never takes custody of a key. MCP signing has a separate external approval requirement.

MCP sends an `X-DCN-Project` header. The service rejects a mismatch. When working directly use a key scoped to the same project and supply this header as an additional check. On any incomplete MCP configuration startup stops. In dual mode set the PT publication chain explicitly.

Always persist an `idempotency_key` before prepare. On timeout recover via `POST /status`. Reconcile every uncertain hash before signing again. The same key with changed input conflicts. Fee replacement requires a new key and independent authorization. A simulation using `intent_id` pins the proposal and a state reference. Inclusion may occur under different state or fees. Check mining, catalogue and watcher outcomes independently.

For a missing first receipt and status `unknown`, compare both nodes and wallet state, then check the recorded hash and attempt count. An authorized operator can explicitly resend the identical signed transaction using `retry_unknown` equal to the latest attempt ordinal. The service refuses a stale attempt or different bytes. An ordinary send never retries an uncertain submission. Before signing, check `POST /status` with `preflight: true`, compare the live response with the entire stored proposal and check balances again before submitting. MCP performs this check before opening the signer. Confirmation reports role conflicts separately. Repair each with the exact `expected_hash`, `expected_version`, `action=replace`, same-role `dependency`, `abi` and `from_block`. Disabled roles retain historical intervals.

## Progress and telemetry

Set `DCN_CONTRACTS_INDEX_FROM` once before first start. Poll defaults to 5000 ms via `DCN_CONTRACTS_POLL_MS`. Durable CLI mode runs history writes on a separate worker thread with one queued job. Metadata, graph and receipt work share the main process. WAL readers use committed evidence. A lost history job returns an error. Recheck coverage and advance again. Never infer a complete range from the newest scanned block. Use strict reads, preserve cursors, and start a fresh traversal after a version change.

Use `POST /index` to advance at most 128 blocks and optionally set `retry_heavy:true`. A trace is limited to 100000 steps, 250000 on heavy retry, and 32 MiB per single ordinary RPC response. The recovery path permits 64 MiB with a 45-second deadline. Parallel small traces have an 8 MiB budget each. Missing evidence remains a gap. The profile stores writes and rollback flags, omitting full nested memory. Usage filtering counts successful incoming calls for a contract within the indexed interval. Off-chain reads and future paths are unknowable. See [private version declarations](METADATA.md) for controlled retention of author-supplied data.

Monitor `GET /metrics` and `GET /ready`. Alert on readiness loss, persistent lag, gaps, no job progress, unknown submissions older than five minutes, control disagreement or low disk. Tune `DCN_MAX_LAG` (16 blocks), `DCN_RPM` (300) and `DCN_UNITS` (3000 weighted units per minute). Admission counters are in memory. Administrative readiness and metrics share a separate budget of 60 probes per minute. Rejections carry request IDs and count toward error totals. Use `rpc_total` for service and worker traffic including the control connection. The worker reports subtotals by node on job completion. The index exposes `oldest_gap_seconds` and the worker reports cumulative `queue_wait_ms`. The queue reports waiting and active workers, elapsed milliseconds, unresolved ledger work and the oldest gap. Ledger, graph and index cycles run independently. Use the response request ID for support and the proposal ID for reconciliation. Never log headers, bodies, approval signatures, signed transactions, sources or arguments. Budget units are not monetary charges.

To include operator-supplied descriptions in `/creations`, point `DCN_METADATA_DB` at the matching private project sidecar. The listener exposes version, revision, digest and description for a matching indexed creation block. Treat descriptions as untrusted text. Keep source material out of them. Use `scripts/metadata.mjs verify` for offline reproduction of supported top-level creations.

## Compiler

The CLI defaults to `DCN_COMPILER=off`. Prefer client-side compilation. `local` is restricted to development chain 31337. For an isolated worker, build `Dockerfile.compiler` using an approved digest-pinned Node 22 Alpine BASE and locked packages in a dedicated build environment. Set `DCN_COMPILER=container` and `DCN_COMPILER_IMAGE` to the installed image ID `sha256:<64 lowercase hex characters>`. Runtime forbids pulling images, network, host mounts and privileges and limits execution, memory, processes and CPU. Keep the service account and its runtime isolated from production credentials. Test runtime denial, cancellation and restart on the target host before enabling this mode. The service stores compile digests and never publishes sources. The client can retain private artifacts.

Container startup compiles a probe with every configured compiler before listening. The Docker endpoint is fixed to the local Unix socket. Use `node scripts/test-compiler-container.mjs` with the installed pinned image to compare artifacts, interrupt a job and retry. A trusted fixture can exercise this command on a host with a local Docker daemon. HTTP compile inputs are transient. Worker logs are disabled, errors are reduced to diagnostic identifiers, and the database keeps only compiler identifiers and digests for compilation. Stored proposals, deployment bytecode, calldata and results remain private until the project and all its retained backups are retired. MCP stores compiled artifacts and optionally private inputs. Configure retention and deletion for those files separately.

## Recovery and release

Follow the [recovery procedure](RECOVERY.md). Keep the latest mirror on an independent durable path configured with `DCN_JOURNAL_DIR`. Version 0.4 rechecks receipt-only legacy coverage. Plan for reindexing after migration. Keep the 0.3 snapshot separate and never open migrated storage with the old writer.

1. Disable new submissions. Stop MCP writers. Record outstanding approvals, reservations, hashes and the latest chain anchors.
2. Run `npm run storage -- backup /absolute/contracts.sqlite /private/new-snapshot.sqlite`. Verify and encrypt the snapshot on operator-controlled storage. Back up the independent metadata database with its writer stopped and follow the MCP backup guide for private files.
3. Run `npm run storage -- restore /private/new-snapshot.sqlite /new/project/contracts.sqlite`. The parent must exist. Restore refuses an existing file. Only one owner may write. Use private permissions and identical chain identity, project, confirmation depth and index start.
4. Start with relay off. Recheck every transaction since the snapshot against the wallet, the latest durable journal and chain. Rebuild trace gaps and check watcher anchors. Keep signing paused on uncertainty. A rollback must preserve the latest journal. Never restore active approvals or send the same proposal automatically.
5. The backend workflow tests and packages Git-tracked sources. It never deploys. Run `npm test`, `npm run test:replay` and `npm run test:soak -- 90` on a disposable host. The last two use synthetic local chains. A soak duration of 259200 seconds exercises three days in that fixture. Independently validate the selected network's real workloads and deployment runtime before any release.

## Selective execution analysis in the native C++ server

Leave `DCN_CONTRACTS_TRACE_ADDRESSES` unset for the existing exhaustive history. To enable selection, start a new isolated history database with a JSON array of 1–256 unique EVM addresses. For example, to follow WETH and USDT activity on Ethereum mainnet, set

```sh
export DCN_CONTRACTS_TRACE_ADDRESSES='["0xc02aaa39b223fe8d0a0e5c4f27ead9083c756cc2","0xdac17f958d2ee523a2206206994597c13d831ec7"]'
export DCN_CONTRACTS_TRACE_BATCH=8
```

The mode, normalized address set and evidence profile are pinned. A different scope requires a separate database and reindex. The batch limit is adjustable from 1 to 128 transactions per pass. Public networks still require the normal startup trace profile, reference RPC, confirmations and project inventory. Keep both RPCs capable of tracing. Selection does not change PT, event retention or event filtering.

The scanner stores every transaction receipt summary. It queues a transaction once when its direct target, the address of a successful top-level creation or a receipt log emitter matches. This relies on the RPC providing complete logs. Internal calls without a matching log or top-level match can be missed. A verified trace includes the entire selected execution. A reorg removes its queue entry and observations along with the orphaned block.

Full transaction blocks and block receipt batches have a 32 MiB response limit. Ordinary responses retain the 4 MiB limit. Oversized or unavailable batches can still require individual receipt reads. The durable trace queue retries independently of block ingestion. Unavailable trace methods (-32601 or -32004) pause tracing for 60 seconds. Other trace failures back off from 5 seconds to 1 hour per transaction. An administrator can use POST /index with retry_heavy set to true to retry early with the higher trace budget. Keep an eye on queue size and processing time. A slow trace provider can still delay the next scan.

GET /index reports receipt progress separately from selection.through and selection.complete. Global complete remains false, and exhaustive indexed_through, block_hash and frame/access coverage are null. Filtered results support positive evidence only. Strict completeness and negative usage searches are rejected. An unknown usage flag is null. GET /execution with receipt_only=true exposes trace_state and trace_error. Without receipt_only an unselected transaction returns HTTP 409 trace_not_selected and an unresolved one returns HTTP 409 trace_pending.

Monitor trace_queue in /metrics and the selected_trace_failed and selected_trace_pending alerts in /ready. The retry_after_ms field is an absolute Unix time in milliseconds for the whole queue, or zero. Pending or failed entries prevent a healthy readiness result even when the receipt and event indexes follow the chain. Budget persistent storage for receipt summaries and all selected entries as well as verified observations.

## Geth live calls in the native C++ server

From the repository root, build the pinned Geth v1.17.11 with the DCN hooks, then test them on a peerless development chain. Use Go 1.25 or newer and Python 3 on POSIX. The first build may download modules. The development test needs a short, fresh path for Unix IPC.

```sh
root="$PWD"
mkdir -p "$root/build-agent"
(
  cd contracts/geth-live || exit 1
  sh build-geth.sh "$root/build-agent/geth-dcn"
  go build -mod=readonly -o "$root/build-agent/dcn-geth-replay" ./cmd/replay
  go test ./...
  python3 -B -m unittest test_ship.py
)
(
  cd "$(mktemp -d /tmp/dcn.XXXXXXXX)" || exit 1
  python3 "$root/contracts/geth-live/test_dev.py" dev --binary "$root/build-agent/geth-dcn"
)
```

For Ethereum mainnet, add these flags to the existing execution client's launch arguments when running `build-agent/geth-dcn` with its consensus client. Use an absolute, private spool directory (mode 0700) for this network and source.

```sh
--vmtrace dcn --vmtrace.jsonconfig '{"chain_id":1,"dir":"/private/dcn/live"}'
```

Start the C++ backend with a fresh project database, the usual inventory, two independent loopback RPCs and positive confirmations. Set `DCN_CONTRACTS_INDEX_FROM` to the first height you will actually capture. To collect receipts without debug RPC trace probes, set these variables before starting the server.

```sh
export DCN_CONTRACTS_CHAIN_ID=1 DCN_RELAY=off
unset DCN_CONTRACTS_TRACE_ADDRESSES
export DCN_TRACE_PROFILE='{"format":"receipts-v1","genesis":"0xd4e56740f876aef8c010b86a40d5f56745a118d0906a34e69aec8c0db1cb8fa3"}'
```

Give only the shipper an admin credential via `DCN_LIVE_KEY`. From the repository root, set `PORT` to the local listener port and run

```sh
python3 contracts/geth-live/ship.py --spool /private/dcn/live --project "$DCN_PROJECT" --port "$PORT"
```

Add `--once` for one pass. Exit 2 means work remains pending, for example until the receipts arrive. Inspect `orphaned/` and `rejected/` on errors. Imports are idempotent. Requeue a newly canonical block by moving its file back into the inbox. Rotate archived files in `sent/` and monitor Geth for `DCN trace not published`. Reports exceeding 2 MiB leave a gap.

Check `GET /chain/contracts/ready` with admin access. Under `receipts-v1`, expect `capabilities.analysis=false`, `capabilities.live_calls=true` and null probes. The alert `live_calls_incomplete` indicates missing live coverage. With read access query `GET /chain/contracts/live-calls?chain_id=1&height=HEIGHT` and inspect each source's `block_complete`. Address queries support `direction=in` and `direction=out`. These frames carry `operator_reported` evidence. Receipt checks cannot verify internal calls or establish the absence of a dependency.

For a separate read-only mainnet replay, run `build-agent/dcn-geth-replay -rpc "$RPC" -height "$HEIGHT" -prefix 1 -out /private/dcn/replay` against an RPC with the required historical state. Use `-prefix 0` for a whole block within the read budget. Ship the replay spool separately. Even a complete `geth_replay` report cannot satisfy `geth_live` readiness.

Use `-receipt-rpc "$RECEIPT_RPC"` if another provider supplies block receipts. For a complete block add `-validate-block` to collect state proofs and rerun the block in Geth's in-memory `ProcessBlock`. This checks the state and receipt roots and compares the registered live tracer to the replay before publishing. The result remains labelled `geth_replay`. When deleting a storage slot needs an extra trie node, the tool can fetch post-state proofs and recheck up to eight missing nodes using Geth. Missing historical proofs or other unavailable nodes can prevent validation. Failed checks publish no report. This test assumes the supplied parent header and cannot substitute for a synchronized consensus client.

The Geth hook records transaction calls and creations, plus SELFDESTRUCT frames. It skips system calls and does not record storage reads or per-opcode state. It writes one file synchronously per block. Benchmark block processing, disk use, archive rotation, missed block recovery and reorgs on the intended node before enabling it continuously.

## On-demand traces in the native C++ server

This mode is opt-in. Use a separate project directory for sparse queries. Keep the existing inventory, local HTTP RPC bridges, project key and independent reference from the native setup. Use a primary that supports Parity-style trace methods. The reference checks block identity and transaction order. It does not need tracing support.

The following Ethereum settings illustrate the test configuration. The CU weights are examples. Replace them with conservative prices for your providers, including the fallback cost for unlisted methods. Both endpoints share the same price table.

```sh
export DCN_CONTRACTS_CHAIN_ID=1 DCN_CONTRACTS_CONFIRMATIONS=2
export DCN_CONTRACTS_ON_DEMAND=1 DCN_RELAY=off DCN_CONTRACTS_EVENTS=0
export DCN_TRACE_PROFILE='{"format":"receipts-v1","genesis":"0xd4e56740f876aef8c010b86a40d5f56745a118d0906a34e69aec8c0db1cb8fa3"}'
export DCN_RPC_BUDGET='{"daily_cu":15000,"monthly_cu":50000,"default_cu":100,"methods":{"eth_chainId":0,"eth_getBlockByNumber":20,"trace_block":20,"trace_filter":40}}'
```

The native server pauses its contracts and event polling, skips startup synchronization and requires relay to be off. Existing PT services have separate RPC settings. Use `GET /chain/contracts/health` for liveness and `GET /chain/contracts/metrics` with admin access for local usage. Calling `/ready` consumes RPC units to verify the chain and the confirmed tip. Readiness in this mode does not certify trace support or historical coverage. Monitor `demand` and `rpc_budget` in the metrics response.

### Populate a scope, then serve local pages

Use your loopback port and inventory credentials. The POST requires follow or admin permission. The GET requires read permission. Example requests use a single address and three historical mainnet blocks.

```sh
base="http://127.0.0.1:${PORT}/chain/contracts"
curl -sS -H "X-DCN-Project: $DCN_PROJECT" -H "X-DCN-Contracts-Key: $FOLLOW_KEY" \
  -H 'Content-Type: application/json' --data '{"chain_id":1,"from_block":26679958,"to_block":26679960,"address":"0x1642634c8cb1c9f1b84c9a1a08534f8c3f4e89f8","limit":50}' "$base/demand"
curl -sS -H "X-DCN-Project: $DCN_PROJECT" -H "X-DCN-Contracts-Key: $READ_KEY" \
  "$base/demand?chain_id=1&from_block=26679958&to_block=26679960&address=0x1642634c8cb1c9f1b84c9a1a08534f8c3f4e89f8&limit=50"
```

- A POST with `{"chain_id":1,"height":26679958}` requests `trace_block`. Add an address to default to `trace_filter` with `direction=in` for recipients or `direction=out` for senders. Use `method` to require one source. A range requires an address. The optional `tx_hash` filter runs locally.
- The newest matching snapshot wins by default. A block can answer a single-height address query. A filtered scope cannot answer a whole-block query. A POST checks both providers even on a hit. Set `refresh:true` to replace the snapshot. A changed end hash invalidates cached scopes ending at that height and later. There is no background revalidation.
- A GET reads SQLite with zero RPC calls, reports `checked:false` and returns 404 on a miss. Append `cursor=<next_cursor>` with the original filters to advance. HTTP 409 with `stale_cursor` means the snapshot expired. Start again from the first page. An empty result can be cached.
- A range covers 1–2048 inclusive heights, with up to 64 matching heights and 10,000 filtered traces. Provider pages request 100 entries. A block allows up to 65,536 frames within the response and storage limits. The client page size of 1–500 only affects local output. Narrow a scope on 413. Unsupported upstream methods can return 503 `trace_unavailable`. There is no automatic conversion to a more expensive full scan.
- Entries are provider observations. `complete:false` means an absent call cannot establish non-use. Missing parent context may yield `reverted:null`. The two providers check the chain, end block and matched transaction lists. Internal calls, omissions and trace paths remain provider-specific. Never merge paths across sources. Sparse reads do not advance contiguous history, event, or Geth coverage.
- Use `POST /chain/contracts/watch-refresh` with `chain_id` and `address` to refresh existing follow rules explicitly. It requires follow or admin access and a configured budget. Inspect the returned role cursors. This operation is separate from looking up observed calls.

### Cost and storage boundaries

Set `DCN_DEMAND_CACHE_SCOPES` to 1–100000 (default 512). The oldest snapshots are evicted on insertion, also subject to 500000 stored frames. SQLite stores filtered and full snapshots separately, so frame totals may include duplicates. Monitor free space and WAL growth.

A writable project can also enable `DCN_RPC_BUDGET` without enabling demand-only mode. The shared ledger in `rpc-budget.sqlite` accounts for the native universal contracts providers including reference, event standbys and indexing. It reserves a method price before dispatch, including attempts that fail. Coalesced reads are charged once. Local rejections do not consume CU. Day and calendar month boundaries are UTC. A request may have spent some units before the next dispatch is denied with HTTP 429 `rpc_budget_exceeded`. A zero-priced method can still run. Local API request and concurrency limits remain independent.

Back up the ledger with the project. Removing it loses the counters. These caps use configured estimates and cover this project only. Upstream retries outside the server, vendor-specific byte or time charges, other projects and PT traffic need their own controls. For a strict monetary ceiling also configure limits with the provider. During on-demand snapshot recovery omit the writable budget setting and set `DCN_RECOVERY_READ_ONLY=1`. Only local health, metrics and cached demand reads are available.
