# Local recovery of the EVM writer

The CLI keeps an independent SQLite mirror under `DCN_JOURNAL_DIR` with the name `.dcn-PROJECT-CHAIN.sqlite`. The default directory is `journal/` inside the configured project root. Choose a durable private directory on a separate local volume and retain it across upgrades and rollback. Use the same project, account inventory, chain, genesis, index start and confirmation depth on restart. The mirror contains private transaction inputs, proposal IDs, request keys, results, lease and retry records, catalogue and graph state. It contains no signing keys or raw signed transactions. Neither database is encrypted.

The HTTP service owns the only writer connection for these tables. Direct SQL writes and other processes that modify them are unsupported. Both files use full synchronous writes. SQLite WAL cannot guarantee a single atomic commit across separate files on host power loss. A missing, conflicting, stale or unsafe mirror stops startup. Preserve both files and investigate before restarting. Losing or rolling back both copies can erase evidence. Keep independent backup retention and compare with the wallet and the MCP submission journal.

## Rehearsal

1. While the writer is running, create a private primary snapshot with `npm run storage -- backup "$PRIMARY" "$BACKUP"`. Retain the **current** independent mirror. For a transfer to another host, stop all writers first and move the latest mirror and its associated SQLite files together.
2. Pause signing and relay. Stop both the source and destination writers. Restore to a new path with `npm run storage -- restore "$BACKUP" "$NEW_ROOT/contracts.sqlite"`. Point the new instance at the current mirror. The restore command marks the database before making it available. Do not start a copy of the snapshot directly.
3. Start with relay disabled. A newer journal restores the decision records and graph. The execution index catches up independently. Even a snapshot at the current sequence receives a new restore challenge. The hold blocks preparation and submission. A chain other than disposable 31337 requires operator reconciliation. Legacy snapshots without a journal identifier cannot pass this recovery procedure.
4. Compare wallet transactions, EVM proposal IDs, PT operations and MCP request keys with both ledgers. Reconcile uncertain hashes with the independent wallet. Wait for canonical outcomes and matching pending and latest nonce counts. Never replay a signature solely because its proposal expired. Restore MCP history with archived approvals disabled. Verify the execution index has caught up, the graph has no failed watches and the deployment catalogue is current.
5. Read the one-time challenge from the restored database with `sqlite3 -readonly "$NEW_ROOT/contracts.sqlite" 'SELECT uuid,hold,seq FROM evm_lineage;'`. For each dedicated EVM and PT sender confirm the exact current nonce. Supply a JSON object in `DCN_RESTORE_ACK` for one restart with relay still off. The following illustrates its shape. Replace every sample value with independently checked evidence. Set the two booleans only after completing both reviews.

```json
{
  "uuid": "journal UUID",
  "hold": "challenge for this restore",
  "project": "rehearsal",
  "chain_id": 12345,
  "pt_reconciled": true,
  "mcp_reconciled": true,
  "nonces": {
    "0x0000000000000000000000000000000000000001": 1,
    "0x0000000000000000000000000000000000000002": 0
  }
}
```

6. Check that `hold` is SQL NULL and remove the acknowledgment from the environment. If the hold persists, check the index, execution receipts, sender inventory, unresolved attempts and both RPC views. An acknowledgment is an operator attestation. The service cannot inspect the external approval store or PT ledger itself. Restore relay only after all checks pass and the operator authorizes resumption.

Test locally with `node --test test/recovery.test.mjs test/storage.test.mjs`. Fixtures use isolated wallets, in-process private chains and temporary databases.

## Inspect a primary when its mirror is missing or stale

Stop the writer, keep the primary and its WAL together and retain all journal files. Use the same project and pinned chain configuration. Start a diagnostic instance from the existing project directory with the following overrides.

```sh
DCN_RECOVERY_READ_ONLY=1 DCN_RELAY=disabled npm start
```

This mode copies the primary and any committed WAL pages into a private temporary directory. It checks the source owner and file type, database integrity, project, chain ID and genesis hash. It rejects a changing source or pending rollback journal. The diagnostic instance uses query-only SQLite after opening the scratch copy. It leaves the original database and mirror untouched and deletes the scratch directory on normal shutdown.

Authenticated GETs, status checks, calls, discovery and simulation remain available subject to the normal validation rules. Writes, compilation, PT forwarding, indexing and background synchronization are disabled. Readiness reports `recovery_blocked`. The copy represents the primary at the time of inspection. Recent submissions known only to a newer mirror may be missing. Do not infer permission to resubmit from a missing record. To resume writes, shut down the diagnostic instance, remove the override, recover the correct mirror and follow the reconciliation steps above.
