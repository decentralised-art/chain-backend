# Local contract declarations

A project administrator can record a versioned description for any EVM address, including a factory deployment. Run this CLI inside `contracts/` with Node 22.13 or later. It reads JSON from standard input and writes a dedicated SQLite file. It never contacts a node, fetches a link, signs a message or publishes data. The HTTP catalogue and ABI resolver do not consume these records.

Use a private directory outside the repository. The CLI creates the file with mode `0600` and binds it to one project and chain. Anyone who can read the file can read retained source material. Keep the directory, backups and command output private. The database is unencrypted.

## Local example

These fixture values illustrate the file format. Substitute the actual block, address and code for your declaration.

```sh
store=$(mktemp -d)
metadata() {
  node scripts/metadata.mjs "$@" --db "$store/metadata.sqlite" --project ensemble --chain-id 31337
}
metadata put <<'JSON'
{
  "address": "0x0000000000000000000000000000000000000123",
  "previous_revision": 0,
  "version": "1.0",
  "description": "First performance instrument",
  "block_number": 10,
  "block_hash": "0x1111111111111111111111111111111111111111111111111111111111111111",
  "runtime_code": "0x60005f55"
}
JSON
metadata list --limit 20
metadata get --address 0x0000000000000000000000000000000000000123 --revision 1
metadata events --after 0
```

Use `previous_revision` from the last successful write to this address, starting at zero. Each write supplies a complete snapshot. The CLI checks the prior revision under a write lock. Omitting `--revision` reads the latest submission. Both `list` and `events` accept `--address`, `--limit` (1–100) and `--after` with the last `seq`. Events show previous fields under `old_` and current fields without a prefix. They follow submission order. A reorg requires a new declaration with the corrected anchor.

## Evidence and retention

Use the current service snapshot for the same project and chain. Evidence files must contain its matching `evm_project` record.

Each result carries `operator_declared`. The operator claims no authorship or control by recording a deployment. Supply the Keccak-256 `code_hash` of runtime bytecode or `runtime_code` to compute it locally. The CLI stores only the resulting code digest. Optional fields include `implementation_hash` for a proxy, `artifact_hash` and `compiler_version`.

Use `metadata put --evidence /path/to/project-snapshot.sqlite < declaration.json` to compare an offline copy of this project's contracts database in read-only mode. An exact match on a registered deployment at its creation block gives `catalogue_deployment`. For other addresses or heights, `indexed_header_only` confirms the block hash alone. Missing or conflicting evidence fails the write. Without a snapshot the anchor is `operator_supplied`. These checks cannot establish chain finality, current proxy implementation or reproducibility from source.

Only with the author's consent, use `metadata put --retain-private < private-declaration.json`. The private fields are optional.

- `compiler_input` holds Standard JSON including language, sources and settings. Alternatively use `sources` mapping paths to strings, `settings` and `libraries` mapping source paths to library names and addresses. Include `compiler_version` for source or compiler input.
- `constructor_args` is an array. Encode large integers as decimal strings.
- `source_url` accepts HTTPS or IPFS without credentials, query or fragment.

The input limit is 2 MiB. Private fields appear only in `get --address ADDRESS --show-private`. Leave secrets out of public fields such as description and version. Retained revisions remain in the file after later updates. The declaration digest covers the normalized JSON in field order and provides no signature or tamper resistance.

Run `node --test test/metadata.test.mjs` to exercise the CLI with temporary files.
