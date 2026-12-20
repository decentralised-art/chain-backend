import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { Wallet, toQuantity, toBeHex } from 'ethers';
import { nodeFixture, chainId } from './node.mjs';
import { compile } from '../src/compile.mjs';
import { Contracts } from '../src/contracts.mjs';

const B = toBeHex(100, 20);
const C = toBeHex(200, 20);
const { abi, bytecode } = await compile({
  entry: 'Controller.sol',
  contract: 'Controller',
  sources: {
    'Controller.sol': `// SPDX-License-Identifier: MIT
pragma solidity ^0.8.26;
contract Controller {
    address public current;
    event Chosen(address indexed target);
    constructor(address first) { current = first; emit Chosen(first); }
    function select(address next) external { current = next; }
}`,
  },
});
const combined = { role: 'current', getter: 'current()', event: 'Chosen(address)', field: 'target' };
const creation = {
  kind: 'deploy',
  name: 'Controller',
  abi,
  bytecode,
  args: [B],
  dependencies: [combined, { role: 'declared', address: C }],
};

async function fixture(t, options = {}) {
  const rpc = await nodeFixture();
  const wallet = Wallet.createRandom();
  await rpc('hardhat_setBalance', [wallet.address, toQuantity(10n ** 20n)]);
  const dir = mkdtempSync(join(tmpdir(), 'dcn-ledger-'));
  const services = new Set();
  function open() {
    const svc = new Contracts({ rpc, dbPath: join(dir, 'ledger.sqlite'), chainId, ...options });
    services.add(svc);
    return svc;
  }
  let service = open();
  t.after(() => {
    for (const svc of services) svc.close();
    rmSync(dir, { recursive: true, force: true });
  });
  const prepare = (body = creation, svc = service) =>
    svc.prepare({ chain_id: chainId, from: wallet.address, ...body });
  async function sign({ transaction: tx }, override = {}) {
    return wallet.signTransaction({
      type: tx.type,
      chainId: tx.chain_id,
      to: tx.to,
      data: tx.data,
      nonce: tx.nonce,
      gasLimit: tx.gas_limit,
      maxFeePerGas: tx.max_fee_per_gas,
      maxPriorityFeePerGas: tx.max_priority_fee_per_gas,
      value: tx.value,
      ...override,
    });
  }
  async function relay(proposal) {
    return service.send({ id: proposal.id, raw_tx: await sign(proposal) });
  }
  async function outside(proposal, override = {}) {
    const raw = await sign(proposal, override);
    const tx_hash = await rpc('eth_sendRawTransaction', [raw]);
    return { tx_hash, id: proposal.id };
  }
  async function deploy() {
    const p = await prepare();
    return service.confirm(await outside(p));
  }
  function reopen() {
    service.close();
    services.delete(service);
    return (service = open());
  }
  return { rpc, wallet, prepare, sign, relay, outside, deploy, service, reopen, open };
}

const outgoing = (service, owner) => service.graph.query(owner, { history: true }).edges;
const incoming = (service, target) => service.graph.query(target, { direction: 'in', history: true }).edges;

test('event-backed getters detect silent B → C → B after restart and discard the removed suffix', async (t) => {
  const { rpc, prepare, outside, deploy, reopen } = await fixture(t);
  const { contract_address: to } = await deploy();
  const point = await rpc('evm_snapshot');
  for (const next of [C, B]) {
    const change = await prepare({ kind: 'write', to, abi, method: 'select', args: [next] });
    const { tx_hash } = await outside(change);
    assert.deepEqual((await rpc('eth_getTransactionReceipt', [tx_hash])).logs, []);
  }
  const service = reopen();
  const history = () =>
    outgoing(service, to)
      .filter((row) => row.role === 'current')
      .map((row) => [row.block_number, row.to]);
  assert.equal((await service.sync()).failed, 0);
  assert.deepEqual(history(), [
    [1, B],
    [2, C],
    [3, B],
  ]);
  assert.equal(service.graph.status(to).roles[0].indexed_through, 3);
  assert.equal(await rpc('evm_revert', [point]), true);
  assert.equal((await service.sync()).failed, 0);
  assert.deepEqual(history(), [[1, B]]);
  assert.equal(service.graph.status(to).roles[0].indexed_through, 1);
});

test('catalogue and dynamic/static graph recover re-inclusion from durable orphan tracking', async (t) => {
  const { rpc, prepare, outside, service, reopen } = await fixture(t);
  const p = await prepare();
  const before = await rpc('evm_snapshot');
  const sent = await outside(p);
  const first = await service.confirm(sent);
  const to = first.contract_address;
  await service.sync();
  assert.equal(first.block_number, 1);
  assert.equal(outgoing(service, to).length, 2);
  assert.equal(await rpc('evm_revert', [before]), true);
  await service.sync();
  assert.equal(service.list({}).total, 0);
  assert.throws(() => service.deployment(to), { status: 404 });
  assert.deepEqual(outgoing(service, to), []);
  assert.deepEqual(incoming(service, C), []);
  assert.equal(service.graph.status(to).tracked, 0);

  const restarted = reopen();
  await rpc('evm_mine');
  assert.deepEqual(await outside(p), sent);
  await restarted.sync();
  assert.equal(restarted.list({}).total, 1);
  const current = restarted.deployment(to);
  assert.equal(current.block_number, 2);
  assert.notEqual(current.block_hash, first.block_hash);
  assert.deepEqual(
    incoming(restarted, B).map((e) => [e.block_number, e.source]),
    [[2, 'event']],
  );
  assert.deepEqual(
    incoming(restarted, C).map((e) => [e.block_number, e.source]),
    [[2, 'declared']],
  );
  for (const row of outgoing(restarted, to)) assert.equal(row.block_hash, current.block_hash);
  const again = await restarted.confirm(sent);
  assert.equal(again.block_hash, current.block_hash);
  assert.equal(outgoing(restarted, to).length, 2);
});

test('repeat confirmation reconciles changed deployment blocks without a polling tick', async (t) => {
  const { rpc, prepare, outside, service } = await fixture(t);
  const p = await prepare();
  const point = await rpc('evm_snapshot');
  const sent = await outside(p);
  const receipt = await rpc('eth_getTransactionReceipt', [sent.tx_hash]);
  // A role registered by a reader before confirmation must follow the confirmed deployment.
  await service.follow({
    chain_id: chainId,
    address: receipt.contractAddress,
    from_block: 1,
    abi,
    dependencies: [combined],
  });
  const first = await service.confirm(sent);
  await rpc('evm_revert', [point]);
  await rpc('evm_mine');
  await outside(p);
  const second = await service.confirm(sent);
  await service.sync();
  assert.equal(second.block_number, first.block_number + 1);
  assert.equal(service.deployment(first.contract_address).block_hash, second.block_hash);
  assert.deepEqual(
    outgoing(service, first.contract_address).map((e) => e.block_number),
    [2, 2],
  );
  assert.equal(service.graph.status(first.contract_address).roles[0].from_block, 2);
});

test('a different transaction creating code at the same address never inherits publication metadata', async (t) => {
  const { rpc, prepare, outside, service } = await fixture(t);
  const p = await prepare();
  const before = await rpc('evm_snapshot');
  const sent = await outside(p);
  const first = await service.confirm(sent);
  await rpc('evm_revert', [before]);
  const replacement = await outside(p, { data: '0x600a600c600039600a6000f3602a60005260206000f3' });
  const receipt = await rpc('eth_getTransactionReceipt', [replacement.tx_hash]);
  assert.equal(receipt.contractAddress, first.contract_address);
  assert.notEqual(replacement.tx_hash, sent.tx_hash);
  await service.sync();
  assert.equal(service.list({}).total, 0);
  assert.deepEqual(outgoing(service, first.contract_address), []);
  assert.equal((await service.confirm(sent)).status, 'replaced');
});

test('nonce leases survive restart, are sender scoped and enforce submission order', async (t) => {
  const { prepare, relay, service, open, reopen, rpc } = await fixture(t);
  const peer = open();
  const ordered = (await Promise.all([prepare(), prepare({ ...creation, args: [C] }, peer)])).sort(
    (a, b) => a.transaction.nonce - b.transaction.nonce,
  );
  assert.deepEqual(
    ordered.map((p) => p.transaction.nonce),
    [0, 1],
  );
  const other = Wallet.createRandom();
  await rpc('hardhat_setBalance', [other.address, toQuantity(10n ** 20n)]);
  assert.equal((await prepare({ ...creation, from: other.address })).transaction.nonce, 0);
  await assert.rejects(relay(ordered[1]), { status: 409, code: 'nonce_gap' });
  assert.equal(service.intent(ordered[1].id).tx_hash, null);
  reopen();
  assert.equal((await prepare()).transaction.nonce, 2);
  const first = await relay(ordered[0]);
  assert.deepEqual(await relay(ordered[0]), first);
  await relay(ordered[1]);
  assert.equal(await rpc('eth_blockNumber'), '0x2');
});

test('nonce allocation fills expired gaps and refuses conflicting external transactions', async (t) => {
  const { prepare, service, outside, relay } = await fixture(t);
  const p = await prepare();
  const next = await prepare();
  assert.equal(next.transaction.nonce, 1);
  service.db.prepare('UPDATE evm_intents SET expires_at=0 WHERE id=?').run(p.id);
  await assert.rejects(relay(p), { status: 409, code: 'expired' });
  const available = await prepare();
  assert.equal(available.transaction.nonce, 0);
  await outside(available, { gasLimit: 2000000 });
  await assert.rejects(relay(available), { status: 409, code: 'nonce_used' });
  assert.equal((await prepare()).transaction.nonce, 2);
  await relay(next);
});

test('opening a database with sampled combined roles rebuilds just those histories once', async (t) => {
  const { deploy, service, reopen, outside, prepare } = await fixture(t);
  const { contract_address: to } = await deploy();
  for (const next of [C, B]) {
    const change = await prepare({ kind: 'write', to, abi, method: 'select', args: [next] });
    await outside(change);
  }
  await service.sync();
  const tracker = service.graph.status(to).roles[0];
  assert.equal(tracker.indexed_through, 3);
  service.db.exec(`
    DROP TABLE evm_graph_migrations;
    DELETE FROM evm_dependency_edges WHERE role='current' AND start_block>1;
    UPDATE evm_dependency_edges SET end_block=NULL WHERE role='current';
  `);
  const migrated = reopen();
  assert.equal(migrated.graph.status(to).roles[0].indexed_through, null);
  assert.deepEqual(
    outgoing(migrated, to).map((e) => e.role),
    ['declared'],
  );
  await migrated.sync();
  const second = reopen();
  assert.equal(second.graph.status(to).roles[0].indexed_through, 3);
  assert.deepEqual(
    outgoing(second, to)
      .filter((e) => e.role === 'current')
      .map((e) => e.to),
    [B, C, B],
  );
});

test('same chain ID with a different genesis cannot advance an existing ledger or issue a lease', async (t) => {
  const { rpc, wallet } = await fixture(t);
  const genesisHash = (await rpc('eth_getBlockByNumber', ['0x0', false])).hash;
  let changed = false;
  const provider = async (method, params) => {
    const value = await rpc(method, params);
    if (changed && method === 'eth_getBlockByNumber' && params[0] === '0x0')
      return { ...value, hash: toBeHex(42, 32) };
    return value;
  };
  const guarded = new Contracts({ rpc: provider, dbPath: ':memory:', chainId, genesisHash });
  t.after(() => guarded.close());
  await guarded.sync();
  changed = true;
  const error = { status: 409, code: 'index_identity' };
  await assert.rejects(guarded.sync(), error);
  await assert.rejects(guarded.prepare({ ...creation, from: wallet.address, chain_id: chainId }), error);
  assert.equal(guarded.db.prepare('SELECT count(*) n FROM evm_intents').get().n, 0);
});

test('idempotent reservations survive reordered JSON, simultaneous workers, lost replies and expiry', async (t) => {
  const { prepare, open, reopen, service, rpc, sign } = await fixture(t);
  const idempotency_key = 'same-request-785';
  const keyed = { ...creation, idempotency_key };
  const [p, other] = await Promise.all([
    prepare(keyed),
    prepare(Object.fromEntries(Object.entries(keyed).reverse()), open()),
  ]);
  assert.deepEqual(p, other);
  const snapshot = service.status({ chain_id: chainId, idempotency_key });
  assert.equal(snapshot.status, 'prepared');
  assert.deepEqual(snapshot.proposal, p);
  assert.throws(() => service.status({ chain_id: chainId, idempotency_key, id: p.id }), { status: 400 });
  await assert.rejects(prepare({ ...keyed, args: [C] }), { status: 409, code: 'idempotency_conflict' });
  await assert.rejects(prepare({ ...keyed, idempotency_key: 'foo' }), { status: 400 });
  const resumed = reopen();
  await rpc('evm_mine');
  assert.deepEqual(await prepare(keyed), p);
  const raw = await sign(p);
  const tx_hash = await rpc('eth_sendRawTransaction', [raw]);
  resumed.db.prepare('UPDATE evm_intents SET expires_at=1 WHERE id=?').run(p.id);
  assert.equal(resumed.status({ chain_id: chainId, id: p.id }).status, 'expired');
  assert.equal((await prepare()).transaction.nonce, 1);
  assert.equal((await resumed.confirm({ id: p.id, tx_hash })).status, 'mined');
  assert.equal(resumed.status({ chain_id: chainId, idempotency_key }).confirmation.tx_hash, tx_hash);
});

test('after timeout the durable journal resolves an accepted submission without another relay', async (t) => {
  const { service, rpc, reopen, sign, prepare } = await fixture(t);
  const proposal = await prepare();
  const raw_tx = await sign(proposal);
  const state = { id: proposal.id, chain_id: chainId };
  let sent = 0;
  service.rpc = async (method, params) => {
    const value = await rpc(method, params);
    if (method === 'eth_sendRawTransaction') {
      sent++;
      throw Object.assign(Error('lost reply'), { status: 502 });
    }
    return value;
  };
  await assert.rejects(service.send({ id: proposal.id, raw_tx }), { status: 502 });
  const prior = service.status(state);
  assert.equal(prior.status, 'unknown');
  assert.equal(prior.attempts, 1);
  const resumed = reopen();
  assert.equal(resumed.status(state).status, 'unknown');
  await resumed.syncLedger();
  const resolved = resumed.status(state);
  assert.equal(sent, 1);
  assert.equal(resolved.status, 'mined');
  assert.equal(resolved.attempts, 1);
  assert.equal(resolved.tx_hash, prior.tx_hash);
  assert.equal(resumed.list({}).total, 1);
  assert.equal(resolved.confirmation.catalogue_status, 'registered');
});

test('uncertain handoff cannot cause silent resubmission or expired nonce reuse', async (t) => {
  const { service, rpc, reopen, sign, prepare } = await fixture(t);
  const p = await prepare();
  const raw_tx = await sign(p);
  service.rpc = async (m, args) => {
    if (m === 'eth_sendRawTransaction') throw Object.assign(Error('connection interrupted'), { status: 502 });
    return rpc(m, args);
  };
  await assert.rejects(service.send({ id: p.id, raw_tx }), { status: 502 });
  const resumed = reopen();
  await resumed.syncLedger();
  await assert.rejects(resumed.send({ id: p.id, raw_tx }), { code: 'submission_recorded' });
  resumed.db.prepare('UPDATE evm_intents SET expires_at=1 WHERE id=?').run(p.id);
  await assert.rejects(prepare(), { code: 'unresolved_nonce' });
  assert.equal(resumed.status({ chain_id: chainId, id: p.id }).status, 'unknown');
  assert.equal(await rpc('eth_blockNumber'), '0x0');
});

test('concurrent identical submissions use one claim and one real relay', async (t) => {
  const { prepare, service, rpc, sign } = await fixture(t);
  const p = await prepare();
  const raw_tx = await sign(p);
  let count = 0;
  service.rpc = async (m, args) => {
    if (m === 'eth_sendRawTransaction') count++;
    return rpc(m, args);
  };
  const submit = () => service.send({ id: p.id, raw_tx });
  const [a, b] = await Promise.all([submit(), submit()]);
  assert.deepEqual(a, b);
  assert.equal(count, 1);
  await service.syncLedger();
  assert.equal(service.status({ chain_id: chainId, id: p.id }).attempts, 1);
});

test('registration conflict and empty deployment code are independent of chain success', async (t) => {
  const { prepare, relay, service, rpc } = await fixture(t);
  const first = await prepare();
  const sent = await relay(first);
  const addr = (await rpc('eth_getTransactionReceipt', [sent.tx_hash])).contractAddress;
  await rpc('evm_mine');
  await service.follow({ chain_id: chainId, address: addr, abi, dependencies: [combined], from_block: 2 });
  const request = { id: first.id, tx_hash: sent.tx_hash };
  const confirmed = await service.confirm(request);
  assert.equal(confirmed.status, 'mined');
  assert.equal(confirmed.catalogue_status, 'registered');
  assert.equal(confirmed.observation_status, 'conflict');
  assert.deepEqual(confirmed.warnings, ['role_conflict']);
  assert.deepEqual(await service.confirm(request), confirmed);
  assert.equal(service.deployment(addr).tx_hash, sent.tx_hash);
  assert.equal(service.graph.status(addr).roles[0].from_block, 2);
  const second = await prepare({ kind: 'deploy', name: 'Single use', abi: [], bytecode: '0x00' });
  const empty = await relay(second);
  const outcome = await service.confirm({ id: second.id, tx_hash: empty.tx_hash });
  assert.equal(outcome.status, 'mined');
  assert.equal(outcome.catalogue_status, 'empty_code');
  assert.ok(outcome.contract_address);
  assert.ok(Number(outcome.gas_used) > 0);
  assert.deepEqual(outcome.warnings, ['empty_runtime']);
  assert.equal(service.list({}).total, 1);
});

test('receipt checkpoint remains available if runtime read failed, next worker retries enrichment', async (t) => {
  const { service, prepare, relay, rpc, reopen } = await fixture(t);
  const p = await prepare();
  const sent = await relay(p);
  service.rpc = (method, args) =>
    method === 'eth_getCode'
      ? Promise.reject(Object.assign(Error('offline'), { status: 502 }))
      : rpc(method, args);
  const result = await service.confirm({ id: p.id, tx_hash: sent.tx_hash });
  assert.equal(result.status, 'mined');
  assert.equal(result.catalogue_status, 'failed');
  const retry = reopen();
  assert.equal(retry.status({ chain_id: chainId, id: p.id }).confirmation.catalogue_status, 'failed');
  await retry.syncLedger();
  assert.equal(retry.status({ chain_id: chainId, id: p.id }).confirmation.catalogue_status, 'registered');
  assert.equal(retry.list({}).total, 1);
});

test('included and replaced statuses distinguish depth and canonical nonce consumption', async (t) => {
  const { service, prepare, sign, relay, rpc } = await fixture(t, { confirmations: 1 });
  const p = await prepare();
  const sent = await relay(p);
  const state = { chain_id: chainId, id: p.id };
  await service.syncLedger();
  assert.equal(service.status(state).status, 'included');
  assert.equal(service.list({}).total, 0);
  await rpc('evm_mine');
  await service.syncLedger();
  assert.equal(service.status(state).status, 'mined');
  const next = await prepare();
  await rpc('evm_setAutomine', [false]);
  const prior = await relay(next);
  const replacement = await sign(next, {
    maxFeePerGas: 2n * BigInt(next.transaction.max_fee_per_gas),
    maxPriorityFeePerGas: 2n * BigInt(next.transaction.max_priority_fee_per_gas),
  });
  const newHash = await rpc('eth_sendRawTransaction', [replacement]);
  await rpc('evm_mine');
  await rpc('evm_mine');
  assert.equal((await rpc('eth_getTransactionReceipt', [newHash])).status, '0x1');
  await service.syncLedger();
  assert.equal(service.status({ chain_id: chainId, id: next.id }).status, 'replaced');
  assert.equal((await service.confirm({ id: next.id, tx_hash: prior.tx_hash })).status, 'replaced');
  await assert.rejects(service.confirm({ id: next.id, tx_hash: newHash }), { code: 'intent_conflict' });
});

test('project sender allowlist applies before reserving or relaying even after a policy change', async (t) => {
  const { rpc, service, prepare, sign, wallet } = await fixture(t);
  const allowed = new Contracts({ rpc, dbPath: ':memory:', chainId, allowedSenders: [wallet.address] });
  const blocked = new Contracts({
    rpc,
    dbPath: service.db.prepare('PRAGMA database_list').get().file,
    chainId,
    allowedSenders: [],
  });
  t.after(() => {
    allowed.close();
    blocked.close();
  });
  await assert.rejects(prepare(creation, blocked), { status: 403, code: 'sender_not_allowed' });
  await assert.rejects(prepare({ ...creation, from: Wallet.createRandom().address }, allowed), {
    status: 403,
  });
  assert.equal((await prepare(creation, allowed)).transaction.nonce, 0);
  const p = await prepare();
  await assert.rejects(blocked.send({ id: p.id, raw_tx: await sign(p) }), {
    status: 403,
    code: 'sender_not_allowed',
  });
  assert.equal(await rpc('eth_blockNumber'), '0x0');
});

test('pending receipt check never performs historical getter reads', async (t) => {
  const rpc0 = await nodeFixture(),
    wallet = Wallet.createRandom();
  const genesisHash = (await rpc0('eth_getBlockByNumber', ['0x0', false])).hash;
  let calls = [];
  const rpc = async (method, params) => {
    calls.push(method);
    if (method === 'eth_call') throw Error('unrelated graph work');
    return rpc0(method, params);
  };
  const svc = new Contracts({ chainId, rpc, genesisHash, dbPath: ':memory:' });
  t.after(() => svc.close());
  await rpc('hardhat_setBalance', [wallet.address, toQuantity(10n ** 20n)]);
  await rpc('evm_setAutomine', [false]);
  const p = await svc.prepare({ chain_id: chainId, from: wallet.address, ...creation });
  const tx = p.transaction;
  const raw_tx = await wallet.signTransaction({
    type: 2,
    chainId,
    gasLimit: tx.gas_limit,
    maxFeePerGas: tx.max_fee_per_gas,
    maxPriorityFeePerGas: tx.max_priority_fee_per_gas,
    nonce: tx.nonce,
    data: tx.data,
  });
  const { tx_hash } = await svc.send({ id: p.id, raw_tx });
  for (const n of [0, 32, 128]) {
    for (let i = 0; i < n; i++)
      svc.graph.register(toBeHex(500 + i, 20), abi, [combined], { number: 0, hash: genesisHash });
    calls = [];
    assert.equal((await svc.confirm({ id: p.id, tx_hash })).status, 'pending');
    assert.deepEqual(calls, [
      'eth_chainId',
      'eth_getBlockByNumber',
      'eth_blockNumber',
      'eth_getTransactionReceipt',
      'eth_getTransactionByHash',
    ]);
  }
});

test('fee replacement is a new intent requiring fresh approval and identical contents', async (t) => {
  const { rpc, service, prepare, relay, sign } = await fixture(t);
  const original = await prepare();
  const intent = { ...creation, replace_id: original.id, idempotency_key: 'replace.proposal.1' };
  await assert.rejects(prepare(intent), { code: 'not_pending' });
  await rpc('evm_setAutomine', [false]);
  const first = await relay(original);
  await assert.rejects(prepare({ ...intent, args: [C] }), { code: 'replacement_mismatch' });
  const replacement = await prepare(intent);
  assert.notEqual(replacement.id, original.id);
  assert.equal(replacement.transaction.nonce, original.transaction.nonce);
  assert.ok(BigInt(replacement.transaction.max_fee_per_gas) > BigInt(original.transaction.max_fee_per_gas));
  assert.deepEqual(await prepare(intent), replacement);
  await assert.rejects(prepare({ ...intent, idempotency_key: 'replace.proposal.2' }), {
    code: 'replacement_exists',
  });
  await assert.rejects(service.send({ id: replacement.id, raw_tx: await sign(original) }), {
    code: 'transaction_mismatch',
  });
  const last = await relay(replacement);
  assert.notEqual(last.tx_hash, first.tx_hash);
  await rpc('evm_mine');
  await service.syncLedger();
  assert.equal(service.status({ chain_id: chainId, id: original.id }).status, 'replaced');
  assert.equal(service.status({ chain_id: chainId, id: replacement.id }).status, 'mined');
  assert.equal(service.list({}).total, 1);
});

test('local artifact binding checks creation bytes and ABI separately from immutable runtime', async (t) => {
  const { prepare, relay, service, reopen } = await fixture(t);
  const artifact = await compile({
    entry: 'Voice.sol',
    contract: 'Voice',
    sources: {
      'Voice.sol':
        'pragma solidity ^0.8.26; contract Voice { uint public immutable pitch; constructor(uint n) { pitch=n; } }',
    },
  });
  service.rememberCompilation(artifact);
  const active = reopen();
  const body = {
    kind: 'deploy',
    name: 'Voice',
    args: [60],
    abi: artifact.abi,
    bytecode: artifact.bytecode,
    artifact_hash: artifact.artifact_hash,
  };
  await assert.rejects(prepare({ ...body, bytecode: body.bytecode + '00' }), { code: 'artifact_mismatch' });
  await assert.rejects(prepare({ ...body, abi: body.abi.filter((f) => f.type !== 'function') }), {
    code: 'artifact_mismatch',
  });
  const p = await prepare(body);
  const { tx_hash } = await relay(p);
  const mined = await active.confirm({ id: p.id, tx_hash });
  const provenance = active.deployment(mined.contract_address).provenance;
  assert.equal(provenance.compiler, artifact.compiler);
  assert.equal(provenance.artifact_hash, artifact.artifact_hash);
  assert.equal(provenance.artifact_status, 'compiled');
  assert.equal(provenance.runtime_template_matches, false);
  assert.equal(provenance.owner_role, 'deployer');
  assert.equal(
    (await active.call({ chain_id: chainId, to: mined.contract_address, method: 'pitch' })).result[0],
    60n,
  );
});

test('historical ABI selection verifies the catalogue anchor and ERC-1967 implementation', async (t) => {
  const { rpc, service, prepare, relay } = await fixture(t);
  const { discover } = await import('../src/discover.mjs');
  const slot = '0x360894a13ba1a3210667c828492db98dca3e2076cc3735a920a3ca505d382bbc';
  await rpc('hardhat_setCode', [B, '0x600160005260206000f3']);
  await rpc('hardhat_setCode', [C, '0x600260005260206000f3']);
  const proxy = await compile({
    entry: 'Forward.sol',
    contract: 'Forward',
    sources: {
      'Forward.sol':
        'pragma solidity ^0.8.26; contract Forward { constructor(address source){ assembly{sstore(' +
        slot +
        ',source)} } fallback() external { assembly { let impl:=sload(' +
        slot +
        ') let ok:=delegatecall(gas(),impl,0,0,0,32) if iszero(ok) { revert(0,0) } return(0,32) } } }',
    },
  });
  const typed = [
    ...proxy.abi,
    { type: 'function', name: 'pitch', inputs: [], outputs: [{ type: 'uint256' }], stateMutability: 'view' },
  ];
  const p = await prepare({
    kind: 'deploy',
    name: 'Forward',
    bytecode: proxy.bytecode,
    abi: typed,
    args: [B],
  });
  const { tx_hash } = await relay(p);
  const deployed = await service.confirm({ id: p.id, tx_hash });
  const target = deployed.contract_address;
  assert.equal(service.deployment(target).provenance.implementation, B);
  const body = { chain_id: chainId, to: target, method: 'pitch' };
  assert.equal((await service.call(body)).result[0], 1n);
  await rpc('evm_mine');
  await rpc('hardhat_setStorageAt', [target, slot, toBeHex(C, 32)]);
  await rpc('evm_mine');
  await assert.rejects(service.call(body), { code: 'abi_version_unknown' });
  assert.equal((await service.call({ ...body, abi: typed })).result[0], 2n);
  assert.equal((await service.call({ ...body, block: deployed.block_number })).result[0], 1n);
  const report = await discover(service, { chain_id: chainId, address: target });
  assert.ok(report.unresolved.some((s) => s.includes('Catalogue ABI skipped')));
  const record = service.deployment(target);
  await assert.rejects(service.assertCatalogueABI(record, { number: 0, hash: toBeHex(0, 32) }, '0x00'), {
    code: 'abi_version_unknown',
  });
});

test('a shorter RPC report cannot erase a catalogue if the latest header disagrees', async (t) => {
  const { rpc, service, deploy } = await fixture(t);
  const deployment = await deploy();
  service.rpc = (method, args) => (method === 'eth_blockNumber' ? '0x0' : rpc(method, args));
  await assert.rejects(service.syncLedger(), { code: 'inconsistent_tip' });
  assert.equal(service.deployment(deployment.contract_address).tx_hash, deployment.tx_hash);
});

test('opening a pre-journal ledger picks up a bound hash without replaying signed bytes', async (t) => {
  const { service, prepare, relay, reopen, rpc } = await fixture(t);
  const p = await prepare();
  const sent = await relay(p);
  service.db.exec(
    'DROP TABLE evm_recovery; DROP TABLE evm_outcomes; DROP TABLE evm_attempts; DROP TABLE evm_anchors',
  );
  const resumed = reopen();
  await resumed.syncLedger();
  const state = resumed.status({ chain_id: chainId, id: p.id });
  assert.equal(state.status, 'mined');
  assert.equal(state.tx_hash, sent.tx_hash);
  assert.equal(state.attempts, 0);
  assert.equal(await rpc('eth_blockNumber'), '0x1');
});

test('confirmation of a newer receipt does not hide a changed previous branch', async (t) => {
  const { service, prepare, relay, sign, rpc } = await fixture(t);
  const p = await prepare();
  const snap = await rpc('evm_snapshot');
  const sent = await relay(p);
  await service.syncLedger();
  await service.syncLedger();
  await rpc('evm_revert', [snap]);
  const replacement = await sign(p, { data: '0x600a600c600039600a6000f3602a60005260206000f3' });
  await rpc('eth_sendRawTransaction', [replacement]);
  const next = await prepare();
  const submitted = await relay(next);
  await service.confirm({ id: next.id, tx_hash: submitted.tx_hash });
  await service.syncLedger();
  assert.equal(service.list({}).total, 1);
  assert.equal(service.status({ chain_id: chainId, id: sent.id }).status, 'replaced');
});

test('lost request recovers the exact signed bytes after expiry, once per attempt', async (t) => {
  const { service, rpc, reopen, prepare, sign } = await fixture(t);
  const keyed = { ...creation, idempotency_key: 'recover.exact' };
  const p = await prepare(keyed);
  const body = { id: p.id, raw_tx: await sign(p) };
  const state = { chain_id: chainId, id: p.id };
  await assert.rejects(service.send({ ...body, retry_unknown: 1 }), { code: 'retry_conflict' });
  service.rpc = async (m, q) => {
    if (m === 'eth_sendRawTransaction') throw Object.assign(Error('no response'), { status: 502 });
    return rpc(m, q);
  };
  await assert.rejects(service.send(body), { status: 502 });
  await assert.rejects(prepare(), { code: 'unresolved_nonce' });
  assert.deepEqual(await prepare(keyed), p);
  const svc = reopen();
  svc.db.prepare('UPDATE evm_intents SET expires_at=1 WHERE id=?').run(p.id);
  await assert.rejects(svc.send({ ...body, retry_unknown: true }), { status: 400 });
  await assert.rejects(svc.send({ ...body, retry_unknown: 2 }), { code: 'retry_conflict' });
  await assert.rejects(svc.send({ ...body, raw_tx: await sign(p, { value: 1 }), retry_unknown: 1 }), {
    code: 'transaction_mismatch',
  });
  let relayed = 0;
  svc.rpc = async (m, q) => {
    if (m === 'eth_sendRawTransaction') {
      assert.equal(q[0], body.raw_tx);
      if (++relayed === 1) throw Object.assign(Error('no response'), { status: 502 });
    }
    return rpc(m, q);
  };
  await assert.rejects(svc.send({ ...body, retry_unknown: 1 }), { status: 502 });
  await assert.rejects(svc.send({ ...body, retry_unknown: 1 }), { code: 'retry_conflict' });
  const retry = () => svc.send({ ...body, retry_unknown: 2 });
  const [a, b] = await Promise.all([retry(), retry()]);
  assert.deepEqual(a, b);
  await svc.syncLedger();
  assert.equal((await svc.send(body)).status, 'mined');
  assert.equal((await retry()).status, 'mined');
  assert.equal(svc.status(state).attempts, 3);
  assert.equal(relayed, 2);
  assert.equal(await rpc('eth_blockNumber'), '0x1');
  assert.equal((await prepare()).transaction.nonce, 1);
});

test('insufficient funds before relay and explicit rejection never manufacture transport uncertainty', async (t) => {
  const { service, prepare, relay, wallet, rpc } = await fixture(t);
  const p = await prepare();
  const state = { chain_id: chainId, id: p.id };
  await rpc('hardhat_setBalance', [wallet.address, '0x0']);
  await assert.rejects(relay(p), { code: 'insufficient_funds' });
  assert.equal(service.status(state).attempts, 0);
  assert.equal(service.status(state).status, 'prepared');
  await rpc('hardhat_setBalance', [wallet.address, toQuantity(10n ** 20n)]);
  service.rpc = async (m, q) => {
    if (m === 'eth_sendRawTransaction')
      throw Object.assign(Error('insufficient funds for gas * price + value'), { code: 'rpc_rejected' });
    return rpc(m, q);
  };
  await assert.rejects(relay(p), { code: 'insufficient_funds' });
  assert.equal(service.status(state).attempts, 1);
  assert.equal(service.status(state).status, 'prepared');
  service.rpc = rpc;
  await relay(p);
  assert.equal(service.status(state).attempts, 2);
  await service.syncLedger();
  assert.equal(service.status(state).status, 'mined');
});

test('a coherent but lower head cannot demote or erase a receipt or reactivate a disabled rule', async (t) => {
  const { service, rpc, prepare, outside } = await fixture(t, { confirmations: 1 });
  service.genesisHash = (await rpc('eth_getBlockByNumber', ['0x0', false])).hash;
  service.reference = rpc;
  const sent = await outside(await prepare());
  const before = await rpc('eth_getBlockByNumber', ['latest', false]);
  await rpc('evm_mine');
  const first = await service.confirm(sent);
  const address = first.contract_address;
  const role = service.graph.status(address).roles.find((r) => r.role === combined.role);
  await service.graph.change(
    {
      address,
      role: combined.role,
      expected_hash: before.hash,
      expected_version: role.version,
      action: 'disable',
    },
    await service.tip(),
  );
  service.rpc = (m, q) =>
    m === 'eth_blockNumber'
      ? before.number
      : m === 'eth_getBlockByNumber' && q[0] === 'latest'
      ? before
      : rpc(m, q);
  await assert.rejects(service.confirm(sent), { code: 'provider_disagreement' });
  service.reference = service.rpc;
  await assert.rejects(service.confirm(sent), { code: 'inconsistent_tip' });
  await assert.rejects(service.syncLedger(), { code: 'inconsistent_tip' });
  await assert.rejects(service.assertCatalogue(), { code: 'catalogue_stale' });
  assert.deepEqual(service.status({ chain_id: chainId, id: sent.id }).confirmation, first);
  assert.equal(service.deployment(address).block_hash, before.hash);
  service.rpc = rpc;
  service.reference = rpc;
  await service.sync();
  assert.equal(service.graph.status(address).roles.find((r) => r.role === combined.role).disabled, true);
});

test('pre-finality loss is orphaned on a changed branch, but not a missing receipt on the same branch', async (t) => {
  const { rpc, service, prepare, outside } = await fixture(t, { confirmations: 1 });
  const snap = await rpc('evm_snapshot');
  const sent = await outside(await prepare());
  assert.equal((await service.confirm(sent)).status, 'included');
  service.rpc = (m, q) => (m === 'eth_getTransactionReceipt' ? null : rpc(m, q));
  await assert.rejects(service.confirm(sent), { code: 'incomplete_receipt' });
  service.rpc = rpc;
  await rpc('evm_revert', [snap]);
  await rpc('evm_mine');
  assert.equal((await service.confirm(sent)).status, 'orphaned');
});

test('a conflicting getter cannot roll back a separate declaration and can be replaced explicitly', async (t) => {
  const { service, prepare, outside, rpc } = await fixture(t);
  const sent = await outside(await prepare());
  const address = (await rpc('eth_getTransactionReceipt', [sent.tx_hash])).contractAddress;
  const other = [
    { type: 'function', name: 'other', stateMutability: 'view', inputs: [], outputs: [{ type: 'address' }] },
  ];
  await service.follow({
    chain_id: chainId,
    address,
    from_block: 1,
    abi: other,
    dependencies: [{ role: combined.role, getter: 'other()' }],
  });
  const mined = await service.confirm(sent);
  assert.deepEqual(mined.dependency_conflicts, [combined.role]);
  assert.ok(outgoing(service, address).some((e) => e.to === C && e.role === 'declared'));
  const current = service.graph.status(address).roles.find((r) => r.role === combined.role);
  await service.graph.change(
    {
      action: 'replace',
      address,
      role: combined.role,
      expected_hash: current.start_hash,
      expected_version: current.version,
      abi,
      dependency: combined,
      from_block: 1,
    },
    await service.tip(),
  );
  const resolved = await service.confirm(sent);
  assert.equal(resolved.observation_status, 'registered');
  assert.equal(resolved.dependency_conflicts, undefined);
  assert.equal(service.list({}).total, 1);
});

test('verified anchor certificate bounds cold startup and detects same-height replacement', async (t) => {
  const { rpc, prepare, outside, service, reopen } = await fixture(t);
  let snapshot;
  for (let i = 0; i < 32; i++) {
    if (i === 31) snapshot = await rpc('evm_snapshot');
    await service.confirm(await outside(await prepare({ ...creation, dependencies: [] })));
  }
  const svc = reopen();
  let headers = 0;
  svc.rpc = (m, q) => {
    if (m === 'eth_getBlockByNumber') headers++;
    return rpc(m, q);
  };
  await svc.syncLedger();
  assert.equal(headers, 1);
  assert.equal((await svc.assertCatalogue()).number, 32);
  await rpc('evm_revert', [snapshot]);
  await rpc('evm_mine');
  await assert.rejects(svc.assertCatalogue(), { code: 'catalogue_stale' });
  await svc.syncLedger();
  assert.equal(svc.list({}).total, 31);
  assert.equal((await svc.assertCatalogue()).number, 31);
});

test('restore gate, aliases and account inventory fail closed before creating or broadcasting', async (t) => {
  const { service, prepare, relay, deploy, wallet, rpc } = await fixture(t);
  const result = await deploy();
  const write = {
    kind: 'write',
    to: result.contract_address,
    method: 'set(uint)',
    args: [1],
    abi: [
      {
        type: 'function',
        name: 'set',
        inputs: [{ type: 'uint256' }],
        outputs: [],
        stateMutability: 'nonpayable',
      },
    ],
  };
  await assert.rejects(prepare(write), { code: 'invalid_arguments' });
  const p = await prepare();
  assert.equal(p.transaction.nonce, 1);
  service.recoveryBlocked = true;
  await assert.rejects(prepare(), { code: 'recovery_blocked' });
  await assert.rejects(relay(p), { code: 'recovery_blocked' });
  const options = { chainId, rpc, allowedSenders: [wallet.address], dbPath: ':memory:' };
  const owned = new Contracts(options);
  try {
    assert.throws(() => new Contracts(options), /already reserved/);
  } finally {
    owned.close();
  }
  new Contracts(options).close();
});
