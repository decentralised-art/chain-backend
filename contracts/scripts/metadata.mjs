#!/usr/bin/env node
import { closeSync, constants, lstatSync, openSync } from 'node:fs';
import { DatabaseSync } from 'node:sqlite';
import { parseArgs } from 'node:util';
import { id, isHexString, keccak256 } from 'ethers';
import { compile } from '../src/compile.mjs';
import { fingerprint } from '../src/journal.mjs';
import { abiOf, address, check, encode, fields, hash, integer, object, text, uint } from '../src/input.mjs';

// This command never opens an RPC connection. Keep source material out of the
// application DB and public search results, including the version event log.
const strings = [
  'db',
  'project',
  'chain-id',
  'address',
  'revision',
  'after',
  'limit',
  'evidence',
  'entry',
  'contract',
  'tx-hash',
];
function options() {
  try {
    return parseArgs({
      allowPositionals: true,
      options: {
        ...Object.fromEntries(strings.map((k) => [k, { type: 'string' }])),
        'retain-private': { type: 'boolean' },
        'show-private': { type: 'boolean' },
      },
    });
  } catch {
    console.error('Invalid CLI arguments. Use put, get, list, events or verify with explicit project scope.');
    process.exit(1);
  }
}
const { values: flags, positionals } = options();
const [command] = positionals;
const path = flags.db;
const privateKeys = ['source_url', 'sources', 'compiler_input', 'constructor_args', 'libraries', 'settings'];
const maxBytes = 2 * 1024 * 1024;

function natural(value, min = 0, max = Number.MAX_SAFE_INTEGER) {
  check(typeof value === 'string' && /^(0|[1-9]\d*)$/.test(value), 'Expected decimal integer');
  return integer(Number(value), 'number', min, max);
}

function sidecar(scope, write) {
  text(path, 'database path', 4096);
  check(path !== ':memory:' && !path.startsWith('file:'), 'Use an ordinary sidecar path');
  if (write) {
    try {
      closeSync(openSync(path, constants.O_CREAT | constants.O_EXCL | constants.O_WRONLY, 0o600));
    } catch (error) {
      if (error.code !== 'EEXIST') throw error;
    }
  }
  const file = lstatSync(path);
  check(file.isFile() && file.nlink === 1 && !(file.mode & 0o077), 'Use a private regular file (0600)');
  const db = new DatabaseSync(path, { readOnly: !write });
  try {
    db.exec('PRAGMA trusted_schema=OFF; PRAGMA busy_timeout=3000');
    if (write) db.exec('BEGIN IMMEDIATE');
    const names = db.prepare("SELECT name FROM sqlite_schema WHERE type='table'").all();
    if (write && !names.length) {
      db.exec(`CREATE TABLE metadata_scope(project TEXT NOT NULL,chain_id INTEGER NOT NULL);
        CREATE TABLE declarations(
          seq INTEGER PRIMARY KEY, address TEXT NOT NULL, revision INTEGER NOT NULL,
          version TEXT NOT NULL, block_number INTEGER NOT NULL, block_hash TEXT NOT NULL,
          code_hash TEXT NOT NULL, digest TEXT NOT NULL, evidence TEXT NOT NULL,
          detail TEXT NOT NULL, private_payload TEXT, created_at INTEGER NOT NULL,
          UNIQUE(address,revision));`);
      db.prepare('INSERT INTO metadata_scope VALUES(?,?)').run(scope.project, scope.chain_id);
    }
    check(
      db
        .prepare('SELECT 1 FROM metadata_scope WHERE project=? AND chain_id=?')
        .get(scope.project, scope.chain_id),
      'Database belongs to another project or chain'
    );
    return db;
  } catch (error) {
    db.close();
    throw error;
  }
}

async function declaration() {
  const parts = [];
  let size = 0;
  for await (const chunk of process.stdin) {
    size += chunk.length;
    check(size <= maxBytes, 'Metadata exceeds 2 MiB');
    parts.push(chunk);
  }
  const body = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(Buffer.concat(parts)), (_, v) => {
    check(typeof v !== 'number' || Number.isSafeInteger(v), 'Use strings for large or fractional values');
    return v;
  });
  fields(body, [
    'address',
    'previous_revision',
    'version',
    'description',
    'block_number',
    'block_hash',
    'code_hash',
    'runtime_code',
    'compiler_version',
    'artifact_hash',
    'implementation_hash',
    ...privateKeys,
  ]);
  body.address = address(body.address);
  integer(body.previous_revision, 'previous_revision');
  integer(body.block_number, 'block_number');
  body.block_hash = hash(body.block_hash, 'block_hash');
  text(body.description, 'description', 4096);
  text(body.version, 'version');
  for (const key of ['artifact_hash', 'implementation_hash'])
    if (key in body) body[key] = hash(body[key], key);
  if ('runtime_code' in body) {
    check(isHexString(body.runtime_code, true) && body.runtime_code !== '0x', 'Invalid runtime code');
    const digest = keccak256(body.runtime_code);
    if ('code_hash' in body) check(hash(body.code_hash) === digest, 'Runtime code digest mismatch');
    body.code_hash = digest;
    delete body.runtime_code;
  }
  body.code_hash = hash(body.code_hash, 'code_hash');
  check(body.code_hash !== keccak256('0x'), 'Empty runtime code');
  const keys = privateKeys.filter((k) => Object.hasOwn(body, k));
  check(!keys.length || flags['retain-private'], 'Private fields require --retain-private');
  if (['compiler_input', 'sources', 'settings', 'compiler_version'].some((k) => k in body))
    text(body.compiler_version, 'compiler_version');
  if ('source_url' in body) {
    text(body.source_url, 'source_url', 2048);
    const link = new URL(body.source_url);
    check(
      ['https:', 'ipfs:'].includes(link.protocol) &&
        link.hostname &&
        !link.username &&
        !link.password &&
        !link.search &&
        !link.hash,
      'Use HTTPS or IPFS without credentials, query or fragment'
    );
  }
  if ('constructor_args' in body)
    check(Array.isArray(body.constructor_args), 'Expected constructor argument array');
  if ('settings' in body) object(body.settings, 'settings');
  if ('compiler_input' in body) {
    check(
      !['sources', 'settings', 'libraries'].some((k) => k in body),
      'Use settings, libraries and sources inside compiler_input'
    );
    const input = object(body.compiler_input, 'compiler_input');
    text(input.language, 'language');
    object(input.sources, 'sources');
    if (input.settings !== undefined) object(input.settings, 'settings');
  }
  if ('sources' in body) {
    object(body.sources, 'sources');
    check(
      Object.values(body.sources).every((s) => typeof s === 'string'),
      'Expected source strings'
    );
  }
  if ('libraries' in body) {
    for (const libs of Object.values(object(body.libraries, 'libraries')))
      for (const location of Object.values(object(libs, 'libraries'))) address(location);
  }
  return body;
}

function evidence(chain, body) {
  if (!flags.evidence) return 'operator_supplied';
  const db = new DatabaseSync(flags.evidence, { readOnly: true });
  try {
    db.exec('PRAGMA trusted_schema=OFF; BEGIN');
    const project = db.prepare('SELECT project,chain FROM evm_project WHERE id=1').get();
    check(
      project?.project === flags.project && project.chain === chain,
      'Evidence snapshot belongs to another project or chain'
    );
    const row = db
      .prepare(
        'SELECT block_hash,code_hash FROM evm_contracts WHERE chain_id=? AND address=? AND block_number=?'
      )
      .get(chain, body.address, body.block_number);
    const anchor = db
      .prepare('SELECT hash FROM evm_history_blocks WHERE chain_id=? AND height=?')
      .get(chain, body.block_number);
    if (anchor) check(anchor.hash === body.block_hash, 'Indexed block mismatch');
    if (row) {
      check(row.block_hash === body.block_hash && row.code_hash === body.code_hash, 'Deployment mismatch');
      return 'catalogue_deployment';
    }
    check(anchor, 'No indexed block or local deployment at the supplied height');
    return 'indexed_header_only';
  } finally {
    db.close();
  }
}

function put(db, body, proof) {
  const previous = db
    .prepare('SELECT revision FROM declarations WHERE address=? ORDER BY revision DESC LIMIT 1')
    .get(body.address);
  check(
    (previous?.revision ?? 0) === body.previous_revision,
    'Revision changed. Read the latest declaration first.'
  );
  const retained = {},
    publicInfo = {};
  for (const [k, v] of Object.entries(body)) {
    if (privateKeys.includes(k)) retained[k] = v;
    else if (['description', 'compiler_version', 'artifact_hash', 'implementation_hash'].includes(k))
      publicInfo[k] = v;
  }
  const revision = body.previous_revision + 1;
  const digest = id(JSON.stringify(body));
  const result = db
    .prepare('INSERT INTO declarations VALUES(NULL,?,?,?,?,?,?,?,?,?,?,?)')
    .run(
      body.address,
      revision,
      body.version,
      body.block_number,
      body.block_hash,
      body.code_hash,
      digest,
      proof,
      JSON.stringify(publicInfo),
      Object.keys(retained).length ? JSON.stringify(retained) : null,
      Date.now()
    );
  db.exec('COMMIT');
  return { seq: result.lastInsertRowid, address: body.address, revision, digest, evidence: proof };
}

const summary = `d.seq,d.address,d.revision,d.version,d.block_number,d.block_hash,d.code_hash,d.digest,d.evidence,
  d.created_at,(d.private_payload IS NOT NULL) AS has_private`;

function read(db) {
  const target = flags.address === undefined ? null : address(flags.address);
  if (command === 'get' || command === 'verify') {
    check(target, 'Specify --address');
    const rev = flags.revision === undefined ? null : natural(flags.revision, 1);
    const columns =
      summary + ',d.detail' + (flags['show-private'] || command === 'verify' ? ',d.private_payload' : '');
    const row = db
      .prepare(
        'SELECT ' +
          columns +
          ` FROM declarations d WHERE d.address=? AND (? IS NULL OR d.revision=?)
      ORDER BY d.revision DESC LIMIT 1`
      )
      .get(target, rev, rev);
    check(row, 'Metadata not found');
    const { detail, private_payload, ...publicRow } = row;
    return {
      ...publicRow,
      ...JSON.parse(detail),
      ...(private_payload ? { private: JSON.parse(private_payload) } : {}),
    };
  }

  const events = command === 'events';
  const columns = events
    ? `,p.revision old_revision,p.version old_version,p.block_number old_block_number,
      p.block_hash old_block_hash,p.code_hash old_code_hash,p.digest old_digest,
      json_extract(p.detail,'$.implementation_hash') old_implementation_hash,
      json_extract(d.detail,'$.implementation_hash') implementation_hash,
      json_extract(p.detail,'$.artifact_hash') old_artifact_hash,
      json_extract(d.detail,'$.artifact_hash') artifact_hash`
    : ',d.detail';
  const join = events ? ' LEFT JOIN declarations p ON p.address=d.address AND p.revision=d.revision-1 ' : '';
  const items = db
    .prepare(
      'SELECT ' +
        summary +
        columns +
        ' FROM declarations d ' +
        join +
        ' WHERE d.seq>? AND (? IS NULL OR d.address=?) ORDER BY d.seq LIMIT ?'
    )
    .all(natural(flags.after ?? '0'), target, target, natural(flags.limit ?? '50', 1, 100))
    .map(({ detail, ...row }) => (detail ? { ...row, ...JSON.parse(detail) } : row));
  return { items };
}

function buildRequest(declaration) {
  const bundle = declaration.private;
  check(bundle && declaration.compiler_version, 'No retained compiler input for this revision');
  const input = bundle.compiler_input;
  let sources = bundle.sources;
  if (input) {
    fields(input, ['language', 'sources', 'settings']);
    check(input.language === 'Solidity', 'Expected Solidity source');
    sources = Object.fromEntries(
      Object.entries(input.sources).map(([name, item]) => {
        fields(item, ['content']);
        return [name, item.content];
      })
    );
  }
  check(sources, 'Missing retained source content');
  const settings = input?.settings ?? bundle.settings ?? {};
  fields(settings, ['optimizer', 'evmVersion', 'viaIR', 'libraries', 'outputSelection']);
  if (settings.optimizer !== undefined) fields(settings.optimizer, ['enabled', 'runs']);
  check(!(settings.libraries && bundle.libraries), 'Use one library mapping');
  return {
    entry: flags.entry,
    contract: flags.contract,
    compiler: declaration.compiler_version,
    sources,
    libraries: settings.libraries ?? bundle.libraries,
    optimizer: settings.optimizer?.enabled,
    runs: settings.optimizer?.runs,
    via_ir: settings.viaIR,
    evm_version: settings.evmVersion,
  };
}

function deploymentEvidence(scope, declaration) {
  const tx = hash(flags['tx-hash'], 'tx-hash');
  text(flags.evidence, 'evidence path', 4096);
  const db = new DatabaseSync(flags.evidence, { readOnly: true });
  try {
    db.exec('PRAGMA trusted_schema=OFF; BEGIN');
    const project = db.prepare('SELECT project,chain FROM evm_project WHERE id=1').get();
    check(
      project?.project === scope.project && project.chain === scope.chain_id,
      'Evidence project mismatch'
    );
    const row = db
      .prepare(
        `SELECT b.hash,t.tx_hash,t.data,t.value,t.return_data,c.body,c.sender
      FROM evm_executions t JOIN evm_history_blocks b USING(chain_id,height)
      JOIN evm_created c USING(chain_id,height,tx_index)
      WHERE t.chain_id=? AND t.height=? AND t.tx_hash=? AND t.success=1 AND c.step=0 AND c.target=?
      AND NOT EXISTS(SELECT 1 FROM evm_history_gaps g WHERE g.chain_id=t.chain_id AND g.height=t.height)`
      )
      .get(scope.chain_id, declaration.block_number, tx, declaration.address);
    check(row && row.hash === declaration.block_hash, 'Missing matching indexed top-level creation');
    const frame = JSON.parse(row.body);
    check(
      frame.op === 'CREATE' &&
        frame.success === true &&
        !frame.reverted &&
        frame.to === declaration.address &&
        frame.from === row.sender &&
        frame.step === 0 &&
        Array.isArray(frame.path) &&
        !frame.path.length,
      'Creation frame mismatch'
    );
    check(
      isHexString(row.return_data, true) &&
        row.return_data !== '0x' &&
        keccak256(row.return_data) === declaration.code_hash,
      'Indexed runtime mismatch'
    );
    const local = db
      .prepare(
        `SELECT tx_hash,block_hash,code_hash,abi FROM evm_contracts
      WHERE chain_id=? AND address=? AND block_number=?`
      )
      .get(scope.chain_id, declaration.address, declaration.block_number);
    if (local)
      check(
        local.tx_hash === tx && local.block_hash === row.hash && local.code_hash === declaration.code_hash,
        'Catalogue evidence mismatch'
      );
    return { ...row, abi: local && JSON.parse(local.abi) };
  } finally {
    db.close();
  }
}

// A creation trace records the resolved immutable values. Match every byte
// outside the compiler's slots and require equal values at repeated slots.
function matchTemplate(built, runtime) {
  const template = Buffer.from(built.runtime_template.slice(2), 'hex');
  const actual = Buffer.from(runtime.slice(2), 'hex');
  check(template.length === actual.length, 'Runtime length mismatch');
  const groups = Object.values(built.immutable_references);
  for (const refs of groups) {
    let value;
    for (const { start, length } of refs) {
      integer(start, 'immutable start', 0, actual.length - 1);
      integer(length, 'immutable length', 1, actual.length - start);
      const slot = actual.subarray(start, start + length);
      check(!value || value.equals(slot), 'Inconsistent immutable slots');
      value = slot;
      slot.copy(template, start);
    }
  }
  check(template.equals(actual), 'Runtime template mismatch');
  return groups.length;
}

async function verifyDeployment(scope, declaration) {
  const execution = deploymentEvidence(scope, declaration);
  const request = buildRequest(declaration);
  const built = await compile(request, { immutableReferences: true });
  check(
    !declaration.artifact_hash || declaration.artifact_hash === built.artifact_hash,
    'Artifact digest mismatch'
  );
  const args = encode(
    abiOf(built.abi),
    null,
    declaration.private.constructor_args ?? [],
    uint(execution.value),
    true
  );
  const initcode = built.bytecode + args.data.slice(2);
  check(execution.data === initcode, 'Creation input differs from compiler output and encoded constructor');
  const immutable_fields = matchTemplate(built, execution.return_data);
  const matches = execution.abi ? fingerprint(execution.abi) === fingerprint(built.abi) : null;
  if (matches === false && execution.abi.length) check(false, 'Declared ABI differs from reproduced ABI');
  return {
    status: 'deployment_reproduced',
    address: declaration.address,
    revision: declaration.revision,
    block_number: declaration.block_number,
    block_hash: declaration.block_hash,
    tx_hash: execution.tx_hash,
    compiler: built.compiler,
    artifact_hash: built.artifact_hash,
    initcode_hash: keccak256(initcode),
    code_hash: declaration.code_hash,
    immutable_fields,
    abi_digest: fingerprint(built.abi),
    catalogue_abi_matches: matches,
  };
}

async function main() {
  check(
    positionals.length === 1 && ['put', 'get', 'list', 'events', 'verify'].includes(command),
    'Expected put, get, list, events or verify'
  );
  const write = command === 'put';
  const extra = write
    ? ['retain-private', 'evidence']
    : command === 'verify'
    ? ['address', 'revision', 'entry', 'contract', 'tx-hash', 'evidence']
    : command === 'get'
    ? ['address', 'revision', 'show-private']
    : ['address', 'limit', 'after'];
  fields(flags, ['db', 'project', 'chain-id', ...extra]);
  const scope = { project: text(flags.project, 'project'), chain_id: natural(flags['chain-id'], 1) };
  const body = write ? await declaration() : null;
  const proof = write ? evidence(scope.chain_id, body) : null;
  const db = sidecar(scope, write);
  try {
    if (command === 'verify') {
      const result = await verifyDeployment(scope, read(db));
      console.log(JSON.stringify({ ...scope, ...result }));
      return;
    }
    const result = write ? put(db, body, proof) : read(db);
    console.log(JSON.stringify({ ...scope, status: 'operator_declared', ...result }));
  } finally {
    db.close();
  }
}

main().catch((error) => {
  // Validation messages are controlled here. Never echo parser diagnostics,
  // URLs, database errors or source bytes to logs.
  console.error(
    error.status === 400 && !error.message.startsWith('Unknown field')
      ? error.message
      : 'Invalid metadata input or unavailable private database'
  );
  process.exitCode = 1;
});
