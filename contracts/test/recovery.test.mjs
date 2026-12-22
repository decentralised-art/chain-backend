import test from 'node:test';
import assert from 'node:assert/strict';
import { once } from 'node:events';
import { serverFor } from '../src/server.mjs';
import { spawnSync } from 'node:child_process';
import { existsSync, readFileSync, readdirSync, mkdtempSync, renameSync, rmSync, statSync } from 'node:fs';
import { join } from 'node:path';
import { tmpdir } from 'node:os';
import { fileURLToPath } from 'node:url';
import { DatabaseSync } from 'node:sqlite';
import { Wallet, toQuantity, toBeHex } from 'ethers';
import { nodeFixture } from './node.mjs';
import { Contracts } from '../src/contracts.mjs';
import { checkProfile } from '../src/operations.mjs';
import { ExecutionIndex } from '../src/history.mjs';
import { snapshot } from '../src/storage.mjs';
import { recoverySnapshot, attachRecovery, reconcileRestore } from '../src/recovery.mjs';

const project = 'rehearsal';
const chainId = 12345;
const cli = fileURLToPath(new URL('../src/storage.mjs', import.meta.url));
const role = 'instrument';

async function fixture(t) {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-restore-'));
  const rpc = await nodeFixture(chainId);
  const wallet = Wallet.createRandom();
  const sender = wallet.address.toLowerCase();
  const pt = Wallet.createRandom().address.toLowerCase();
  await rpc('hardhat_setBalance', [sender, toQuantity(10n ** 20n)]);
  const genesisHash = (await rpc('eth_getBlockByNumber', ['0x0', false])).hash;
  const scout = Wallet.createRandom(),
    target = Wallet.createRandom().address;
  await rpc('hardhat_setBalance', [scout.address, toQuantity(10n ** 20n)]);
  await rpc('hardhat_setCode', [target, '0x602a60005260206000f3']);
  await rpc('evm_mine');
  const hash = await rpc('eth_sendRawTransaction', [
    await scout.signTransaction({
      chainId,
      to: target,
      type: 2,
      nonce: 0,
      gasLimit: 60000,
      maxFeePerGas: 10000000000n,
      maxPriorityFeePerGas: 1000000000n,
    }),
  ]);
  const receipt = await rpc('eth_getTransactionReceipt', [hash]);
  const probe = new Contracts({ rpc, dbPath: ':memory:', chainId, genesisHash, reference: rpc });
  const profileData = {
    format: 'structLogs-v1',
    genesis: genesisHash,
    block: Number(receipt.blockNumber),
    block_hash: receipt.blockHash,
    tx_hash: hash,
    to: target,
    data: '0x',
    output: await rpc('eth_call', [{ to: target }, 'latest']),
  };
  const profile = await checkProfile(probe, profileData);
  probe.close();
  const journalDir = join(dir, 'journal');
  const journal = join(journalDir, '.dcn-' + project + '-' + chainId + '.sqlite');
  const file = join(dir, 'primary.sqlite');
  const backup = join(dir, 'backup.sqlite');
  const restored = join(dir, 'restored.sqlite');
  let svc, index, release;
  function close() {
    svc?.close();
    svc = undefined;
    release?.();
    release = undefined;
  }
  function open(path = file) {
    close();
    svc = new Contracts({
      rpc,
      dbPath: path,
      chainId,
      genesisHash,
      reference: rpc,
      allowedSenders: [sender],
    });
    svc.db.exec(`CREATE TABLE IF NOT EXISTS evm_project(id INTEGER PRIMARY KEY,project,chain);
      INSERT OR IGNORE INTO evm_project VALUES(1,'rehearsal',12345)`);
    release = attachRecovery(svc, path, project, journalDir);
    svc.profileEnabled = profile.analysis;
    index = new ExecutionIndex(svc, 0);
    return svc;
  }
  t.after(() => {
    close();
    rmSync(dir, { recursive: true, force: true });
  });
  const body = {
    kind: 'deploy',
    chain_id: chainId,
    from: sender,
    bytecode: '0x600a600c600039600a6000f3602a60005260206000f3',
    name: 'Duo',
    abi: [
      {
        type: 'function',
        name: 'instrument',
        inputs: [],
        outputs: [{ type: 'address' }],
        stateMutability: 'view',
      },
    ],
    dependencies: [
      { role, getter: 'instrument()' },
      { role: 'fixed', address: toBeHex(55, 20) },
    ],
    idempotency_key: 'one-decision',
  };
  const state = { chain_id: chainId, idempotency_key: body.idempotency_key };
  async function sign(p) {
    const tx = p.transaction;
    return wallet.signTransaction({
      type: 2,
      chainId,
      data: tx.data,
      nonce: tx.nonce,
      gasLimit: tx.gas_limit,
      maxPriorityFeePerGas: tx.max_priority_fee_per_gas,
      maxFeePerGas: tx.max_fee_per_gas,
    });
  }
  function restore() {
    const out = spawnSync(process.execPath, [cli, 'restore', backup, restored], {
      encoding: 'utf8',
      env: { NODE_NO_WARNINGS: '1' },
    });
    assert.equal(out.status, 0, out.stderr);
    assert.equal(statSync(restored).mode & 0o777, 0o600);
    return open(restored);
  }
  const advance = () => index.advance({ chain_id: chainId });
  function approval(nonce) {
    const { uuid, hold } = svc.db.prepare('SELECT * FROM evm_lineage').get();
    return {
      project,
      uuid,
      hold,
      chain_id: chainId,
      pt_reconciled: true,
      mcp_reconciled: true,
      nonces: { [sender]: nonce, [pt]: 0 },
    };
  }
  const reconcile = async (ack) => {
    await reconcileRestore(svc, index, project, [sender], [pt], ack);
    return svc.recoveryBlocked;
  };
  return {
    profileData,
    dir,
    journalDir,
    genesisHash,
    open,
    close,
    restore,
    sign,
    advance,
    approval,
    reconcile,
    body,
    state,
    sender,
    pt,
    file,
    journal,
    backup,
    restored,
    rpc,
  };
}

test('older primary snapshot catches up to the durable journal, including queue rotation and graph decisions', async (t) => {
  const f = await fixture(t);
  const svc = f.open();
  snapshot(f.file, f.backup);
  const proposal = await svc.prepare(f.body);
  const raw_tx = await f.sign(proposal);
  const sent = await svc.send({ id: proposal.id, raw_tx });
  await svc.sync();
  const prior = svc.status(f.state);
  assert.equal(prior.status, 'mined');
  const address = prior.confirmation.contract_address;
  const rule = svc.graph.status(address).roles.find((r) => r.role === role);
  await svc.graph.change(
    { address, role, action: 'disable', expected_version: rule.version, expected_hash: rule.start_hash },
    await svc.tip()
  );
  const roles = svc.graph.status(address).roles;
  assert.equal(roles.find((r) => r.role === role).disabled, true);
  assert.equal(svc.db.prepare('SELECT count(*) n FROM guard.safe_evm_recovery').get().n, 0);
  assert.equal(svc.db.prepare('SELECT count(*) n FROM guard.safe_evm_rule_audit').get().n, 1);
  f.close();
  const svc2 = f.restore();
  assert.equal(svc2.recoveryBlocked, true);
  assert.deepEqual(svc2.status(f.state), prior);
  assert.deepEqual(svc2.graph.status(address).roles, roles);
  assert.equal(svc2.deployment(address).tx_hash, sent.tx_hash);
  assert.equal(svc2.db.prepare('SELECT count(*) n FROM evm_rule_audit').get().n, 1);
  await assert.rejects(svc2.prepare(f.body), { code: 'recovery_blocked' });
  await assert.rejects(svc2.send({ id: proposal.id, raw_tx }), { code: 'recovery_blocked' });
  await svc2.sync();
  const ack = f.approval(1);
  assert.equal(await f.reconcile(ack), true);
  assert.equal((await f.advance()).complete, true);
  assert.equal(await f.reconcile({ ...ack, pt_reconciled: false }), true);
  assert.equal(await f.reconcile({ ...ack, mcp_reconciled: false }), true);
  assert.equal(await f.reconcile({ ...ack, nonces: { [f.sender]: 1 } }), true);
  assert.equal(await f.reconcile(f.approval(2)), true);
  const restarted = f.open(f.restored);
  assert.equal(restarted.recoveryBlocked, true);
  assert.equal(await f.reconcile(ack), false);
  assert.equal((await restarted.prepare(f.body)).id, proposal.id);
  assert.equal((await restarted.send({ id: proposal.id, raw_tx })).status, 'mined');
  assert.equal(restarted.status(f.state).attempts, 1);
  const next = await restarted.prepare({ ...f.body, idempotency_key: 'second-decision' });
  assert.equal(next.transaction.nonce, 1);
  await restarted.send({ id: next.id, raw_tx: await f.sign(next) });
  await restarted.sync();
  assert.equal(restarted.list({}).total, 2);
  assert.equal(f.open(f.restored).recoveryBlocked, false);
});

test('restore of the latest snapshot still requires a one-use reconciliation decision', async (t) => {
  const f = await fixture(t);
  const svc = f.open();
  await svc.sync();
  await f.advance();
  snapshot(f.file, f.backup);
  const seq = svc.db.prepare('SELECT seq FROM evm_lineage').get().seq;
  f.close();
  const restored = f.restore();
  assert.equal(restored.db.prepare('SELECT seq FROM evm_lineage').get().seq, seq);
  assert.equal(restored.recoveryBlocked, true);
  const ack = f.approval(0);
  assert.ok(ack.hold);
  assert.equal(await f.reconcile({ ...ack, hold: 'different restore' }), true);
  assert.equal(await f.reconcile(ack), false);
  assert.equal(f.open(f.restored).recoveryBlocked, false);
});

test('missing and older independent journals cannot start the writer', async (t) => {
  const f = await fixture(t);
  const svc = f.open();
  await svc.prepare(f.body);
  f.close();
  renameSync(f.journal, f.journal + '.moved');
  assert.throws(() => f.open(), /Missing or conflicting/);
  renameSync(f.journal + '.moved', f.journal);
  const guard = new DatabaseSync(f.journal);
  guard.exec('UPDATE safe_state SET seq=0');
  guard.close();
  assert.throws(() => f.open(), /stale/);
});

test('restoring an uncertain attempt cannot authorize a second relay', async (t) => {
  const f = await fixture(t);
  const svc = f.open();
  snapshot(f.file, f.backup);
  const p = await svc.prepare(f.body);
  const raw_tx = await f.sign(p);
  svc.rpc = async (m, q) => {
    if (m === 'eth_sendRawTransaction') throw Object.assign(Error('upstream interrupted'), { status: 502 });
    return f.rpc(m, q);
  };
  await assert.rejects(svc.send({ id: p.id, raw_tx }), { status: 502 });
  await svc.syncLedger();
  f.close();
  const restored = f.restore();
  await restored.sync();
  await f.advance();
  assert.equal(restored.status(f.state).status, 'unknown');
  assert.equal(await f.reconcile(f.approval(0)), true);
  await assert.rejects(restored.send({ id: p.id, raw_tx, retry_unknown: 1 }), { code: 'recovery_blocked' });
  assert.equal(await f.rpc('eth_blockNumber'), '0x2');
  await f.rpc('eth_sendRawTransaction', [raw_tx]);
  await restored.sync();
  await f.advance();
  assert.equal(restored.status(f.state).status, 'mined');
  assert.equal(await f.reconcile(f.approval(1)), false);
});

test('read-only diagnostics use a separate copy including committed WAL pages and verify ownership', async (t) => {
  const f = await fixture(t);
  const svc = f.open();
  const p = await svc.prepare(f.body);
  const config = { project, chainId, genesisHash: f.genesisHash, dbPath: f.file, relay: false };
  assert.ok(statSync(f.file + '-wal').size > 0);
  const copy = recoverySnapshot(config);
  try {
    const reader = new DatabaseSync(copy.dbPath, { readOnly: true });
    try {
      assert.equal(reader.prepare('SELECT id FROM evm_intents').get().id, p.id);
    } finally {
      reader.close();
    }
  } finally {
    copy.release();
  }
  assert.equal(existsSync(copy.dbPath), false);
  for (const mismatch of [{ project: 'other' }, { chainId: 31337 }, { genesisHash: toBeHex(0, 32) }])
    assert.throws(() => recoverySnapshot({ ...config, ...mismatch }), /mismatch/);
  assert.throws(() => recoverySnapshot({ ...config, relay: true }), /disabled relay/);
});

test('missing journal can be inspected with relay off without changing the primary or opening a writer', async (t) => {
  const f = await fixture(t);
  const svc = f.open();
  const p = await svc.prepare(f.body);
  const raw_tx = await f.sign(p);
  const sent = await svc.send({ id: p.id, raw_tx });
  await svc.sync();
  await f.advance();
  f.close();
  renameSync(f.journal, f.journal + '.moved');
  const original = readFileSync(f.file);
  const names = readdirSync(f.dir).sort();
  const key = Wallet.createRandom().address;
  const cfg = {
    recoveryReadOnly: true,
    chainId,
    project,
    key,
    dbPath: f.file,
    journalDir: f.journalDir,
    rpc: f.rpc,
    reference: f.rpc,
    profile: f.profileData,
    relay: false,
    compiler: 'container',
    interval: 1,
  };
  await assert.rejects(serverFor({ ...cfg, relay: true }), /disabled relay/);
  const app = await serverFor(cfg);
  const scratch = app.svc.db.prepare('PRAGMA database_list').get().file;
  try {
    assert.notEqual(scratch, f.file);
    assert.equal(app.svc.db.prepare('PRAGMA query_only').get().query_only, 1);
    assert.throws(() => app.svc.db.exec('DELETE FROM evm_intents'), /readonly/);
    app.server.listen(0, '127.0.0.1');
    await once(app.server, 'listening');
    const base = 'http://127.0.0.1:' + app.server.address().port + '/chain/contracts/';
    async function request(path, body, expected = 200) {
      const res = await fetch(base + path, {
        method: body ? 'POST' : 'GET',
        headers: { 'X-DCN-Contracts-Key': key, 'Content-Type': 'application/json' },
        body: body ? JSON.stringify(body) : undefined,
      });
      const result = await res.json();
      assert.equal(res.status, expected, JSON.stringify(result).slice(0, 200));
      return result;
    }
    assert.equal((await request('status', f.state)).tx_hash, sent.tx_hash);
    assert.equal((await request('deployments?chain_id=12345')).total, 1);
    const ready = await request('ready');
    assert.equal(ready.ready, false);
    assert.ok(ready.alerts.includes('recovery_blocked'));
    for (const route of ['prepare', 'send', 'index', 'follow', 'watch', 'confirm', 'compile']) {
      assert.equal((await request(route, {}, 503)).code, 'recovery_read_only');
    }
    assert.equal(await f.rpc('eth_blockNumber'), '0x3');
  } finally {
    await app.close();
  }
  assert.equal(existsSync(scratch), false);
  assert.equal(existsSync(f.journal), false);
  assert.deepEqual(readFileSync(f.file), original);
  assert.deepEqual(readdirSync(f.dir).sort(), names);
});
