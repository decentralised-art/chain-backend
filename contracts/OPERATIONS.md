# Operating Contracts API 0.3.0

This release runs one chain and one project per local process. Use Node.js 22.13+ and a private filesystem with SQLite WAL and locking. The server and all upstream URLs use HTTP loopback. Never expose the listener directly. The default Hardhat stack keeps its database in memory and permits local compilation of trusted development fixtures. Use disposable identities only. For the API contract see [HTTP examples](../submodule/api-spec/apis/chain/contracts/README.md).

## Start and isolate

Run `npm start` with `DCN_CONTRACTS_RPC`, `DCN_CONTRACTS_CHAIN_ID` and an absolute private `DCN_CONTRACTS_DIR`. The process binds 127.0.0.1. Use distinct OS accounts and secret stores per project. With a shared inventory the process selects exactly one project via `DCN_PROJECT`, writes under its name and takes an exclusive writer lease. Supply only the selected project's keys as environment secrets. Use separate PT and EVM accounts, including across instances. Keep the same inventory on all operator-controlled processes. The inventory cannot coordinate arbitrary wallets or unlisted instances.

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

Choose independent readers for the same network. Confirm endpoint capabilities and archive depth separately. The control checks block hashes and chain identity. It cannot certify every trace. The service refuses startup on an invalid probe. After start check `GET /ready`, its flags, reasons and alerts, in addition to liveness at `GET /health`. Diagnostic reads can remain available while readiness is false. A lower height alone cannot authorize pruning a production catalogue. A disposable Hardhat reset may legitimately rewind state. Use fresh storage when changing chains.

Relay defaults off outside chain 31337. Set `DCN_RELAY=enabled` and provision distinct allowed senders to allow proposals and signed broadcasts. Set `DCN_RELAY_FILE` to an operator-controlled file for a live stop switch. Only the text `enabled` permits new work. Remove this value to block new prepare/send requests while retaining confirmation. In-flight signatures may still be used. The HTTP server accepts signed transaction bytes and never takes custody of a key. MCP signing has a separate external approval requirement.

Always persist an `idempotency_key` before prepare. On timeout recover via `POST /status`. Reconcile every uncertain hash before signing again. The same key with changed input conflicts. Fee replacement requires a new key and independent authorization. A simulation using `intent_id` pins the proposal and a state reference. Inclusion may occur under different state or fees. Check mining, catalogue and watcher outcomes independently.

## Progress and telemetry

Set `DCN_CONTRACTS_INDEX_FROM` once before first start. Poll defaults to 5000 ms via `DCN_CONTRACTS_POLL_MS`. Durable CLI mode runs history writes on a separate worker thread with one queued job. Metadata, graph and receipt work share the main process. WAL readers use committed evidence. A lost history job returns an error. Recheck coverage and advance again. Never infer a complete range from the newest scanned block. Use strict reads, preserve cursors, and start a fresh traversal after a version change.

Use `POST /index` to advance at most 128 blocks and optionally set `retry_heavy:true`. A trace is limited to 100000 steps, 250000 on heavy retry, and 32 MiB for either RPC response. Missing evidence remains a gap. The profile stores writes and rollback flags, omitting full nested memory. Usage filtering counts successful incoming calls for a contract within the indexed interval. Off-chain reads and future paths are unknowable. See [private version declarations](METADATA.md) for controlled retention of author-supplied data.

Monitor `GET /metrics` and `GET /ready`. Alert on readiness loss, persistent lag, gaps, no job progress, unknown submissions older than five minutes, control disagreement or low disk. Tune `DCN_MAX_LAG` (16 blocks), `DCN_RPM` (300) and `DCN_UNITS` (3000 weighted units per minute). Admission counters are in memory. Worker RPC totals are separate. Use the response request ID for support and the proposal ID for reconciliation. Never log headers, bodies, approval signatures, signed transactions, sources or arguments. Budget units are not monetary charges.

## Compiler

The CLI defaults to `DCN_COMPILER=off`. Prefer client-side compilation. `local` is restricted to development chain 31337. For an isolated worker, build `Dockerfile.compiler` using an approved digest-pinned Node 22 Alpine BASE and locked packages in a dedicated build environment. Set `DCN_COMPILER=container` and `DCN_COMPILER_IMAGE` to the installed image ID `sha256:<64 lowercase hex characters>`. Runtime forbids pulling images, network, host mounts and privileges and limits execution, memory, processes and CPU. Keep the service account and its runtime isolated from production credentials. Test runtime denial, cancellation and restart on the target host before enabling this mode. The service stores compile digests and never publishes sources. The client can retain private artifacts.

## Recovery and release

1. Disable new submissions. Stop MCP writers. Record outstanding approvals, reservations, hashes and the latest chain anchors.
2. Run `npm run storage -- backup /absolute/contracts.sqlite /private/new-snapshot.sqlite`. Verify and encrypt the snapshot on operator-controlled storage. Back up the independent metadata database with its writer stopped and follow the MCP backup guide for private files.
3. Run `npm run storage -- restore /private/new-snapshot.sqlite /new/project/contracts.sqlite`. The parent must exist. Restore refuses an existing file. Only one owner may write. Use private permissions and identical chain identity, project, confirmation depth and index start.
4. Start with relay off. Recheck every transaction since the snapshot against the wallet, the latest durable journal and chain. Rebuild trace gaps and check watcher anchors. Keep signing paused on uncertainty. A rollback must preserve the latest journal. Never restore active approvals or send the same proposal automatically.
5. The backend workflow tests and packages Git-tracked sources. It never deploys. Run `npm test`, `npm run test:replay` and `npm run test:soak -- 90` on a disposable host. The last two use synthetic local chains. A soak duration of 259200 seconds exercises three days in that fixture. Independently validate the selected network's real workloads and deployment runtime before any release.
