import test from 'node:test';
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { chmodSync, mkdtempSync, symlinkSync, rmSync, statSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { DatabaseSync } from 'node:sqlite';
import { keccak256, toBeHex } from 'ethers';

const cli = fileURLToPath(new URL('../scripts/metadata.mjs', import.meta.url));
const addr = toBeHex(123, 20);
const initial = {
  address: addr,
  previous_revision: 0,
  version: '1.0',
  block_number: 10,
  block_hash: toBeHex(10, 32),
  runtime_code: '0x60005f55',
  description: 'Factory-created instrument',
};
function fixture(t) {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-metadata-'));
  t.after(() => rmSync(dir, { recursive: true, force: true }));
  const db = join(dir, 'private.sqlite');
  const scope = { project: 'ensemble', chain: '31337' };
  function run(command, options = [], body, expected = true) {
    const args = [
      cli,
      command,
      '--db',
      db,
      '--project',
      scope.project,
      '--chain-id',
      scope.chain,
      ...options,
    ];
    const out = spawnSync(process.execPath, args, {
      encoding: 'utf8',
      input: JSON.stringify(body),
      env: { NODE_NO_WARNINGS: '1' },
    });
    assert.equal(out.status, expected ? 0 : 1, out.stderr);
    if (expected) return JSON.parse(out.stdout);
    assert.equal(out.stdout, '');
    assert.doesNotMatch(out.stderr, /SECRET/);
    return out.stderr;
  }
  return { run, scope, db, dir };
}

test('operator declarations require consent, redact retained data and preserve old and new version evidence', (t) => {
  const { run, scope, db } = fixture(t);
  const input = {
    language: 'Solidity',
    sources: { 'X.sol': { content: '// SECRET' } },
    settings: { optimizer: { enabled: true }, libraries: { 'X.sol': { L: addr } } },
  };
  const declaration = {
    ...initial,
    compiler_version: '0.8.30',
    compiler_input: input,
    constructor_args: ['123456789012345678901'],
  };
  assert.match(run('put', [], declaration, false), /retain-private/);
  const first = run('put', ['--retain-private'], declaration);
  assert.equal(first.status, 'operator_declared');
  assert.equal(first.evidence, 'operator_supplied');
  assert.equal(statSync(db).mode & 0o777, 0o600);
  assert.equal(first.revision, 1);
  assert.doesNotMatch(JSON.stringify(first), /SECRET/);
  const get = ['--address', addr];
  const visible = run('get', get);
  assert.equal(visible.compiler_version, declaration.compiler_version);
  assert.equal(visible.private, undefined);
  assert.equal(visible.code_hash, keccak256(initial.runtime_code));
  assert.match(run('put', [], initial, false), /Revision changed/);
  const second = run('put', [], {
    ...initial,
    previous_revision: 1,
    version: '2.0',
    block_number: 15,
    block_hash: toBeHex(15, 32),
    runtime_code: '0x00',
  });
  assert.equal(run('get', get).revision, 2);
  assert.deepEqual(run('get', [...get, '--revision', '1', '--show-private']).private.compiler_input, input);
  const events = run('events', ['--after', String(first.seq)]);
  assert.equal(events.items.length, 1);
  const event = events.items[0];
  assert.equal(event.old_version, '1.0');
  assert.equal(event.version, '2.0');
  assert.equal(event.old_block_hash, initial.block_hash);
  assert.equal(event.block_number, 15);
  assert.equal(event.digest, second.digest);
  assert.equal(event.old_digest, first.digest);
  assert.equal(event.old_code_hash, visible.code_hash);
  assert.equal(event.code_hash, keccak256('0x00'));
  const all = run('list', get);
  assert.equal(all.items.length, 2);
  assert.doesNotMatch(JSON.stringify([events, all, visible]), /SECRET/);
  run('events', ['--show-private'], undefined, false);
  scope.project = 'other';
  run('list', [], undefined, false);
  scope.project = 'ensemble';
  scope.chain = '1';
  run('put', [], { ...initial, previous_revision: 2 }, false);
});

test('read-only evidence distinguishes deployment from indexed header and refuses mismatched anchors', (t) => {
  const { run, dir } = fixture(t);
  const path = join(dir, 'snapshot.sqlite');
  const proof = new DatabaseSync(path);
  proof.exec(`CREATE TABLE evm_contracts(chain_id,address,block_number,block_hash,code_hash);
    CREATE TABLE evm_project(id,project,chain);
    INSERT INTO evm_project VALUES(1,'another',31337);
    CREATE TABLE evm_history_blocks(chain_id,height,hash);`);
  proof
    .prepare('INSERT INTO evm_contracts VALUES(?,?,?,?,?)')
    .run(31337, addr, 10, initial.block_hash, keccak256(initial.runtime_code));
  proof.prepare('INSERT INTO evm_history_blocks VALUES(?,?,?)').run(31337, 10, initial.block_hash);
  const options = ['--evidence', path];
  run('put', options, initial, false);
  proof.exec("UPDATE evm_project SET project='ensemble'");
  proof.close();
  run('put', options, { ...initial, block_hash: toBeHex(99, 32) }, false);
  run('put', options, { ...initial, runtime_code: '0x00' }, false);
  run('put', options, { ...initial, code_hash: toBeHex(333, 32) }, false);
  assert.equal(run('put', options, initial).evidence, 'catalogue_deployment');
  const external = { ...initial, address: toBeHex(456, 20), source_url: 'ipfs://source/X.sol' };
  run('put', options, external, false);
  const retain = [...options, '--retain-private'];
  run('put', retain, { ...external, source_url: 'https://SECRET@example.invalid/code' }, false);
  assert.equal(run('put', retain, external).evidence, 'indexed_header_only');
  const reopened = new DatabaseSync(path, { readOnly: true });
  assert.equal(reopened.prepare("SELECT count(*) n FROM sqlite_schema WHERE type='table'").get().n, 3);
  reopened.close();
});

test('raw source bundle, library links and database paths require explicit private handling', (t) => {
  const { run, db, dir } = fixture(t);
  const fields = {
    sources: { 'X.sol': '// SECRET' },
    settings: { optimizer: { enabled: true } },
    libraries: { 'X.sol': { L: addr } },
  };
  const item = { ...initial, ...fields, compiler_version: '0.8.30' };
  const retain = ['--retain-private'];
  run('put', [], item, false);
  run('put', retain, { ...item, compiler_version: undefined }, false);
  run('put', retain, { ...item, constructor_args: [2 ** 60] }, false);
  run('put', retain, { ...item, libraries: { 'X.sol': { L: 'SECRET' } } }, false);
  run('put', retain, item);
  const get = ['--address', addr, '--show-private'];
  assert.deepEqual(run('get', get).private, fields);
  chmodSync(db, 0o644);
  run('get', get, undefined, false);
  chmodSync(db, 0o600);
  const link = join(dir, 'link.sqlite');
  symlinkSync(db, link);
  run('get', [...get, '--db', link], undefined, false);
  run('put', retain, { ...item, previous_revision: 1, SECRET: true }, false);
});
