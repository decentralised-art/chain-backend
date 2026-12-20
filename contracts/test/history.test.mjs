import test from 'node:test';
import assert from 'node:assert/strict';
import { Interface, Wallet, toQuantity, hexlify, randomBytes } from 'ethers';
import { mkdtempSync, rmSync, readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { nodeFixture, chainId } from './node.mjs';
import { Contracts } from '../src/contracts.mjs';
import { compile } from '../src/compile.mjs';
import { discover } from '../src/discover.mjs';
import { ExecutionIndex, simulate } from '../src/history.mjs';

const network = { chain_id: chainId };
const contracts = {};
async function setup(t, first = 0) {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-history-'));
  const rpc = await nodeFixture(),
    account = Wallet.createRandom();
  await rpc('hardhat_setBalance', [account.address, toQuantity(10n ** 20n)]);
  const dbPath = join(dir, 'history.sqlite');
  let svc, index;
  function restart(provider = rpc, start = first) {
    svc?.close();
    svc = new Contracts({ rpc: provider, dbPath, chainId });
    index = new ExecutionIndex(svc, start);
    return index;
  }
  t.after(() => {
    svc?.close();
    rmSync(dir, { recursive: true, force: true });
  });
  restart();
  async function send(to, data = '0x') {
    const nonce = Number(await rpc('eth_getTransactionCount', [account.address, 'pending']));
    const raw = await account.signTransaction({
      to,
      data,
      nonce,
      type: 2,
      chainId,
      gasLimit: 2000000,
      maxPriorityFeePerGas: 1000000000n,
      maxFeePerGas: 10000000000n,
    });
    return rpc('eth_sendRawTransaction', [raw]);
  }
  async function deploy(contract, ...args) {
    if (!contracts[contract]) {
      const sources = { 'Ensemble.sol': readFileSync(new URL('./Ensemble.sol', import.meta.url), 'utf8') };
      const { abi, bytecode } = await compile({ contract, sources, entry: 'Ensemble.sol' });
      contracts[contract] = { abi, bytecode, iface: new Interface(abi) };
    }
    const { iface, bytecode } = contracts[contract];
    const hash = await send(null, bytecode + iface.encodeDeploy(args).slice(2));
    return (await rpc('eth_getTransactionReceipt', [hash])).contractAddress.toLowerCase();
  }
  return { rpc, index, svc, restart, send, deploy };
}

test('the external ensemble has no logs and no manifest. The guest appears only at 68 and simulations stay private', async (t) => {
  const { rpc, svc, index, restart, send, deploy } = await setup(t);
  const b = await deploy('Voice', 7),
    guest = await deploy('Voice', 19);
  const a = await deploy('Score', b),
    stage = await deploy('Stage');
  const score = contracts.Score,
    performance = contracts.Stage;
  const query = { ...network, to: a, abi: score.abi, method: 'read', args: [68, guest] };
  const scan = await discover(svc, { ...network, address: a, abi: score.abi });
  assert.ok(scan.findings.some((r) => r.address === b && r.source === 'getter'));
  assert.ok(scan.dynamic_sites.some((r) => r.op === 'STATICCALL'));
  assert.equal((await index.advance({ ...network, max_blocks: 2 })).indexed_through, 1);
  await assert.rejects(index.observations(guest, { direction: 'in', strict: true }), { status: 409 });
  assert.equal((await index.advance(network)).complete, true);
  const seen = await index.status();
  const simulated = await simulate(svc, query);
  assert.equal(simulated.simulated, true);
  assert.deepEqual(
    simulated.frames.map((f) => f.to),
    [a, b, guest],
  );
  assert.equal(simulated.result[0], 162n);
  const change = { ...network, to: stage, abi: performance.abi, method: 'perform', args: [a, 68, guest] };
  const write = await simulate(svc, change);
  assert.ok(write.accesses.some((r) => r.op === 'SSTORE' && r.to === stage));
  assert.equal(
    (await svc.call({ ...network, to: stage, abi: performance.abi, method: 'last' })).result[0],
    0n,
  );
  const failed = await simulate(svc, { ...network, to: a, data: '0xaabbccdd' });
  assert.equal(failed.success, false);
  assert.equal(failed.frames[0].reverted, true);
  assert.deepEqual(failed.result, []);
  assert.deepEqual(await index.status(), seen);
  assert.deepEqual(
    (await index.observations(guest, { direction: 'in' })).items.map((item) => item.frame.op),
    ['CREATE'],
  );
  const hashes = [];
  for (const pitch of [60, 68]) {
    const tx = await send(stage, performance.iface.encodeFunctionData('perform', [a, pitch, guest]));
    const receipt = await rpc('eth_getTransactionReceipt', [tx]);
    assert.equal(receipt.logs.length, 0);
    hashes.push(tx);
  }
  const statuses = await Promise.all([index.advance(network), index.advance(network)]);
  for (const s of statuses) assert.equal(s.transactions, 6);
  assert.deepEqual(
    (await index.execution(hashes[0])).frames.map((f) => f.to),
    [stage, a, b],
  );
  const stored = await index.execution(hashes[1]);
  assert.equal(stored.data, performance.iface.encodeFunctionData('perform', [a, 68, guest]));
  assert.equal(stored.value, '0');
  assert.equal(stored.return_data, '0x');
  assert.ok(BigInt(stored.gas_used) > 0n && stored.block_timestamp > 0);
  assert.deepEqual(
    stored.frames.map((f) => f.to),
    [stage, a, b, guest],
  );
  assert.deepEqual(stored.frames[3].path, [0, 1]);
  const incoming = await index.observations(guest, { direction: 'in', from_block: 5, strict: true });
  assert.equal(incoming.total, 1);
  assert.equal(incoming.items[0].frame.from, a);
  assert.equal(incoming.items[0].tx_hash, hashes[1]);
  assert.equal((await index.observations(guest, { direction: 'in', from_block: 5, to_block: 5 })).total, 0);
  const first = await index.observations(a, { from_block: 5, limit: 2 });
  assert.equal(first.truncated, true);
  assert.equal(first.total, 3);
  assert.equal((await index.observations(a, { offset: 2, from_block: 5 })).items[0].frame.to, guest);
  const storage = await index.observations(stage, { kind: 'access', from_block: 5 });
  assert.equal(storage.items.filter((r) => r.access.op === 'SSTORE').length, 2);
  assert.ok((await index.observations(stage, { kind: 'all', from_block: 5 })).total > storage.total);
  const historical = await simulate(svc, {
    ...network,
    to: stage,
    abi: performance.abi,
    method: 'last',
    block: 5,
  });
  assert.equal(historical.result[0], 67n);
  assert.equal(
    (await svc.call({ ...network, to: stage, abi: performance.abi, method: 'last' })).result[0],
    162n,
  );
  const fresh = restart();
  assert.deepEqual(await fresh.execution(hashes[1]), stored);
  assert.deepEqual(await fresh.status(), statuses[1]);
});

test('a missing trace blocks a whole multi-transaction block until recovery, including after restart', async (t) => {
  const { send, rpc, restart } = await setup(t);
  const to = Wallet.createRandom().address.toLowerCase();
  await rpc('evm_setAutomine', [false]);
  const a = await send(to),
    b = await send(to);
  await rpc('evm_mine');
  await rpc('evm_mine');
  const index = restart(async (method, params) => {
    if (method === 'debug_traceTransaction' && params[0] === b)
      throw Object.assign(Error('offline'), { status: 502, code: 'node_unavailable' });
    return rpc(method, params);
  });
  const result = await index.advance(network);
  assert.equal(result.failed_block, 1);
  assert.equal(result.indexed_through, 0);
  assert.equal(result.transactions, 0);
  assert.equal(result.error, 'node_unavailable');
  assert.equal(result.complete, false);
  assert.equal((await index.observations(to, { direction: 'in' })).complete, false);
  await assert.rejects(index.execution(a), { status: 404 });
  const resumed = restart();
  assert.deepEqual(await resumed.status(), result);
  const final = await resumed.advance(network);
  assert.equal(final.indexed_through, 2);
  assert.equal(final.error, null);
  assert.equal(final.transactions, 2);
  assert.equal(final.complete, true);
  assert.equal((await resumed.execution(b)).tx_index, 1);
  assert.equal((await resumed.observations(to, { direction: 'in' })).total, 2);
});

test('reorg and head retreat prune transactions and observations across empty blocks', async (t) => {
  const { index, rpc, send } = await setup(t);
  const to = Wallet.createRandom().address;
  const fork = await rpc('evm_snapshot');
  await rpc('evm_mine');
  const orphan = await send(to);
  await rpc('evm_mine');
  assert.equal((await index.advance(network)).transactions, 1);
  assert.equal((await index.observations(to, { direction: 'in' })).total, 1);
  await rpc('evm_revert', [fork]);
  const replacement = await send(Wallet.createRandom().address);
  await assert.rejects(index.execution(orphan), { status: 404 });
  const pruned = await index.observations(to, { direction: 'in' });
  assert.equal(pruned.total, 0);
  assert.equal(pruned.coverage.indexed_through, 0);
  assert.equal(pruned.complete, false);
  assert.equal((await index.advance(network)).complete, true);
  assert.equal((await index.execution(replacement)).block_number, 1);
  const point = await rpc('evm_snapshot');
  const gone = await send(to);
  await index.advance(network);
  await rpc('evm_revert', [point]);
  await rpc('evm_mine');
  const status = await index.advance(network);
  assert.equal(status.transactions, 1);
  assert.equal(status.complete, true);
  await assert.rejects(index.execution(gone), { status: 404 });
});

test('start height, receipt identity, strict coverage and network identity are enforced', async (t) => {
  const { rpc, send, restart } = await setup(t, 1);
  await send(Wallet.createRandom().address);
  const broken = restart(async (method, params) => {
    const data = await rpc(method, params);
    if (method === 'eth_getTransactionReceipt') data.blockHash = hexlify(randomBytes(32));
    return data;
  });
  assert.equal((await broken.advance(network)).failed_block, 1);
  const fixed = restart();
  assert.equal((await fixed.advance(network)).complete, true);
  await assert.rejects(fixed.observations(Wallet.createRandom().address, { from_block: 0, strict: true }), {
    status: 409,
  });
  await assert.rejects(restart(rpc, 0).status(), { code: 'index_identity' });
  const other = restart(async (method, args) => {
    const block = await rpc(method, args);
    if (method === 'eth_getBlockByNumber' && args[0] === '0x0') block.hash = hexlify(randomBytes(32));
    return block;
  });
  await assert.rejects(other.status(), { code: 'index_identity' });
});

test('a failed mined write preserves its attempted access and a bad trace cannot advance coverage', async (t) => {
  const { rpc, send, restart } = await setup(t);
  const target = Wallet.createRandom().address.toLowerCase();
  // Write slot zero, then revert. Disabling automine exposes the mined receipt of the failed transaction.
  await rpc('hardhat_setCode', [target, '0x602a60005560006000fd']);
  await rpc('evm_setAutomine', [false]);
  const tx = await send(target);
  await rpc('evm_mine');
  const malformed = restart(async (method, params) => {
    const value = await rpc(method, params);
    if (method === 'debug_traceTransaction') value.gas++;
    return value;
  });
  const gap = await malformed.advance(network);
  assert.equal(gap.error, 'incomplete_evidence');
  assert.equal(gap.indexed_through, 0);
  assert.equal(gap.failed_block, 1);
  const ok = restart();
  assert.equal((await ok.advance(network)).complete, true);
  const result = await ok.execution(tx);
  assert.equal(result.success, false);
  assert.equal(result.accesses[0].op, 'SSTORE');
  assert.equal(result.accesses[0].reverted, true);
  assert.equal(BigInt(await rpc('eth_getStorageAt', [target, '0x0', 'latest'])), 0n);
});

test('a simulation refuses inconsistent return bytes and a switched block', async (t) => {
  const { rpc, svc } = await setup(t);
  const to = Wallet.createRandom().address;
  await rpc('hardhat_setCode', [to, '0x602a60005260206000f3']);
  await rpc('evm_mine');
  const request = { ...network, to, data: '0x' };
  svc.rpc = async (method, args) => {
    const value = await rpc(method, args);
    if (method === 'debug_traceCall') value.returnValue = '0x00';
    return value;
  };
  await assert.rejects(simulate(svc, request), { code: 'incomplete_evidence' });
  let traced = false;
  svc.rpc = async (method, args) => {
    const value = await rpc(method, args);
    if (method === 'debug_traceCall') traced = true;
    if (traced && method === 'eth_getBlockByNumber') value.hash = hexlify(randomBytes(32));
    return value;
  };
  await assert.rejects(simulate(svc, request), { code: 'reorg' });
});
