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
  assert.equal((await service.confirm(sent)).status, 'pending');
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
