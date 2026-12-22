import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdirSync, mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';
import { Wallet, toQuantity } from 'ethers';
import { nodeHTTP, chainId } from './node.mjs';
import { Contracts } from '../src/contracts.mjs';
import { ExecutionIndex } from '../src/history.mjs';
import { indexWorker } from '../src/index-worker.mjs';

const network = { chain_id: chainId };
async function setup(t) {
  const node = await nodeHTTP();
  const dir = mkdtempSync(join(tmpdir(), 'dcn-index-worker-'));
  const rpc = node.rpc;
  const genesisHash = (await rpc('eth_getBlockByNumber', ['0x0', false])).hash;
  const dbPath = join(dir, 'history.sqlite');
  const workers = [];
  const stats = [];
  function start(options = {}) {
    const worker = indexWorker({
      dbPath,
      chainId,
      genesisHash,
      rpcURL: node.url,
      onStats: (s) => stats.push(s),
      ...options,
    });
    workers.push(worker);
    return worker;
  }
  t.after(async () => {
    await Promise.all(workers.map((worker) => worker.close()));
    node.server.closeAllConnections();
    await node.close();
    rmSync(dir, { recursive: true, force: true });
  });
  return { node, dir, rpc, dbPath, start, stats, genesisHash };
}

test('independent history worker commits on a real shared SQLite file, bounds its queue and remains readable', async (t) => {
  const { node, rpc, start, dbPath, genesisHash, stats } = await setup(t);
  const svc = new Contracts({ chainId, rpc, dbPath, genesisHash });
  t.after(() => svc.close());
  const history = new ExecutionIndex(svc);
  const worker = start();
  const from = Wallet.createRandom(),
    to = Wallet.createRandom().address;
  await rpc('hardhat_setBalance', [from.address, toQuantity(10n ** 20n)]);
  await rpc('hardhat_setCode', [to, '0x60215f5500']);
  await rpc('evm_mine');
  const hash = await rpc('eth_sendRawTransaction', [
    await from.signTransaction({
      to,
      chainId,
      nonce: 0,
      type: 2,
      gasLimit: 100000,
      maxFeePerGas: 10000000000n,
      maxPriorityFeePerGas: 1000000000n,
    }),
  ]);
  assert.equal((await worker.advance(network)).complete, true);
  assert.equal(BigInt((await history.execution(hash)).accesses[0].value), 33n);
  assert.ok(stats[0].calls > 0 && stats[0].bytes > 0 && stats[0].ms > 0);
  const snapshot = await rpc('evm_snapshot');
  await rpc('evm_mine');
  let release, signal;
  const paused = new Promise((resolve) => {
    signal = resolve;
  });
  const ready = new Promise((resolve) => {
    release = resolve;
  });
  const [handler] = node.server.listeners('request');
  node.server.off('request', handler);
  node.server.on('request', async (req, res) => {
    signal();
    await ready;
    return handler(req, res);
  });
  const first = worker.advance(network);
  const second = worker.advance(network);
  await assert.rejects(worker.advance(network), { code: 'index_busy' });
  await paused;
  try {
    assert.equal(worker.queue().index_active, 1);
    assert.equal(worker.queue().index_waiting, 1);
    assert.ok(worker.queue().index_wait_ms >= 0);
    assert.equal((await history.status()).scanned_through, 2);
    assert.equal((await history.observations(to, { kind: 'access', to_block: 2, strict: true })).total, 1);
  } finally {
    release();
  }
  assert.equal((await first).scanned_through, 3);
  assert.equal((await second).complete, true);
  assert.equal(stats.length, 3);
  assert.ok(stats[2].queue_wait_ms >= 0);
  assert.equal(worker.queue().index_waiting, 0);
  assert.equal(worker.queue().index_wait_ms, 0);
  await rpc('evm_revert', [snapshot]);
  assert.equal((await history.status()).source_state, 'provider_behind');
  await worker.close();
  await assert.rejects(worker.advance(network), { code: 'index_closed' });
  const restart = start();
  await rpc('evm_setNextBlockTimestamp', [
    (await rpc('eth_getBlockByNumber', ['latest', false])).timestamp * 1 + 45,
  ]);
  await rpc('evm_mine');
  assert.equal((await history.status()).source_state, 'reorg_pending');
  const final = await restart.advance(network);
  assert.equal(final.complete, true);
  assert.equal(final.revision, (await history.status()).revision);
  assert.equal((await history.execution(hash)).success, true);
  await restart.close();
});

test('worker loss rejects queued work and a later job starts cleanly without creating ledger tables', async (t) => {
  const { start, dir } = await setup(t);
  const directory = join(dir, 'missing');
  const dbPath = join(directory, 'worker.sqlite');
  const worker = start({ dbPath });
  await Promise.all([0, 1].map(() => assert.rejects(worker.advance(network), { code: 'index_worker_lost' })));
  mkdirSync(directory);
  assert.equal((await worker.advance(network)).indexed_through, 0);
  const db = new DatabaseSync(dbPath, { readOnly: true });
  assert.equal(db.prepare("SELECT name FROM sqlite_schema WHERE name='evm_intents'").get(), undefined);
  db.close();
  await worker.close();
  await worker.close();
});

test('worker checks the pinned genesis and a second loopback node before advancing', async (t) => {
  const { rpc, start, stats } = await setup(t);
  const control = await nodeHTTP();
  t.after(async () => {
    control.server.closeAllConnections();
    await control.close();
  });
  assert.throws(() => start({ rpcURL: 'http://admin@127.0.0.1:1234' }));
  assert.throws(() => start({ rpcURL: 'https://example.invalid' }));
  const other = start({ genesisHash: '0x' + 'ff'.repeat(32) });
  await assert.rejects(other.advance(network), { code: 'index_identity' });
  await other.close();
  await rpc('evm_mine');
  const checked = start({ referenceURL: control.url });
  await assert.rejects(checked.advance(network), { code: 'reference_unavailable' });
  await checked.close();
  const report = stats.at(-1);
  assert.ok(report.primary.bytes > 0 && report.control.bytes > 0);
  for (const name of ['bytes', 'calls', 'errors', 'ms']) {
    assert.equal(report[name], report.primary[name] + report.control[name]);
  }
});

test('coverage and rows stay on one published prefix while the worker appends; close drains active work', async (t) => {
  const { start, rpc, dbPath, genesisHash } = await setup(t);
  const svc = new Contracts({ chainId, rpc, dbPath, genesisHash });
  t.after(() => svc.close());
  const history = new ExecutionIndex(svc);
  const worker = start();
  const from = Wallet.createRandom(),
    to = Wallet.createRandom().address;
  await rpc('hardhat_setBalance', [from.address, toQuantity(10n ** 20n)]);
  await rpc('hardhat_setCode', [to, '0x60215f5500']);
  await rpc('evm_mine');
  await worker.advance(network);
  for (let nonce = 0; nonce < 24; ++nonce) {
    await rpc('eth_sendRawTransaction', [
      await from.signTransaction({
        to,
        chainId,
        nonce,
        type: 2,
        gasLimit: 100000,
        maxFeePerGas: 10000000000n,
        maxPriorityFeePerGas: 1000000000n,
      }),
    ]);
  }
  const task = worker.advance({ ...network, max_blocks: 32 });
  const pending = worker.advance(network);
  const rejected = assert.rejects(pending, { code: 'index_closed' });
  const close = worker.close();
  await rejected;
  const page = async () => {
    const result = await history.observations(to, { kind: 'access' });
    const { coverage, total, items } = result;
    assert.equal(coverage.receipt_count, total);
    assert.equal(coverage.transactions, total);
    assert.equal(coverage.scanned_through, total + 1);
    assert.equal(total, items.length);
    assert.deepEqual(
      items.map((row) => row.block_number),
      Array.from({ length: total }, (_, i) => i + 2)
    );
    return total;
  };
  for (let i = 0; i < 50; ++i) {
    if ((await page()) === 24) break;
    await new Promise((resolve) => setImmediate(resolve));
  }
  assert.equal((await task).complete, true);
  await close;
  assert.equal(await page(), 24);
});
test('heavy replay survives worker restart over loopback HTTP and leaves normal limits intact', async (t) => {
  const { start, rpc, stats } = await setup(t);
  const to = Wallet.createRandom().address,
    wallet = Wallet.createRandom();
  await rpc('hardhat_setBalance', [wallet.address, toQuantity(10n ** 20n)]);
  await rpc('hardhat_setCode', [to, '0x60685b' + '5f50'.repeat(1000) + '600190038060025700']);
  await rpc('evm_mine', []);
  const raw = await wallet.signTransaction({
    to,
    chainId,
    nonce: 0,
    type: 2,
    gasLimit: 3000000,
    maxFeePerGas: 10000000000n,
    maxPriorityFeePerGas: 1000000000n,
  });
  await rpc('eth_sendRawTransaction', [raw]);
  const worker = start();
  const first = await worker.advance(network);
  assert.equal(first.error, 'too_large');
  assert.equal(first.verified_through.receipts, 2);
  assert.equal(first.verified_through.frames, 1);
  await worker.close();
  const replay = start();
  const repaired = await replay.advance({ ...network, retry_heavy: true });
  assert.equal(repaired.complete, true);
  assert.equal(repaired.verified_through.accesses, 2);
  assert.ok(stats[1].primary.bytes > 32 * 1024 * 1024);
  assert.equal(replay.queue().index_active, 0);
});
