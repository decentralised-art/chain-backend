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
  return { rpc, account, index, svc, restart, send, deploy };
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

test('a missing trace hides the entire block trace layer while preserving verified receipts after restart', async (t) => {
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
  await assert.rejects(index.execution(a), { status: 409, code: 'trace_pending' });
  assert.equal(result.receipt_count, 2);
  assert.equal((await index.execution(a, { receipt_only: true })).trace_available, false);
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

test('prepared calls bind sender, gas, fee, nonce and value, including constructor execution', async (t) => {
  const { account, svc, index, rpc } = await setup(t);
  const from = account.address;
  const to = Wallet.createRandom().address;
  const broadcast = async ({ transaction: b }) =>
    rpc('eth_sendRawTransaction', [
      await account.signTransaction({
        chainId: b.chain_id,
        type: 2,
        from,
        to: b.to,
        nonce: b.nonce,
        data: b.data,
        value: b.value,
        gasLimit: b.gas_limit,
        maxFeePerGas: b.max_fee_per_gas,
        maxPriorityFeePerGas: b.max_priority_fee_per_gas,
      }),
    ]);
  // Select a slot by GASPRICE and record GAS, CALLER and CALLVALUE.
  await rpc('hardhat_setCode', [to, '0x60013a15555a600255336003553460045500']);
  await rpc('evm_mine');
  const write = await svc.prepare({ ...network, from, to, kind: 'write', value: '7', data: '0x' });
  const request = { ...network, intent_id: write.id };
  const hypothetical = await simulate(svc, { ...network, to, from, data: '0x' });
  assert.equal(hypothetical.mode, 'exploratory');
  assert.equal(BigInt(hypothetical.accesses[0].slot), 1n);
  await assert.rejects(simulate(svc, { ...request, to }), { status: 400 });
  const preview = await simulate(svc, request);
  assert.equal(preview.mode, 'prepared');
  assert.equal(preview.intent_id, write.id);
  assert.equal(preview.assumptions.gas_limit, write.transaction.gas_limit);
  assert.equal(preview.assumptions.value, '7');
  assert.ok(BigInt(preview.assumptions.effective_gas_price) > 0n);
  assert.equal(BigInt(preview.accesses[0].slot), 0n);
  assert.notEqual(hypothetical.accesses[1].value, preview.accesses[1].value);
  assert.equal(BigInt(preview.accesses[2].value), BigInt(from));
  assert.equal(BigInt(preview.accesses[3].value), 7n);
  const hash = await broadcast(write);
  await index.advance(network);
  assert.deepEqual((await index.execution(hash)).accesses, preview.accesses);
  await assert.rejects(simulate(svc, request), { code: 'nonce_context' });
  const deployment = await svc.prepare({
    ...network,
    from,
    kind: 'deploy',
    name: 'Self',
    abi: [],
    bytecode: '0x3060005260206000f3',
  });
  const predicted = await simulate(svc, { ...network, intent_id: deployment.id });
  assert.equal(predicted.to, null);
  assert.equal(predicted.frames[0].op, 'CREATE');
  assert.equal(predicted.frames[0].to, predicted.predicted_address);
  assert.ok(predicted.return_data.endsWith(predicted.predicted_address.slice(2)));
  const creation = await broadcast(deployment);
  const result = await rpc('eth_getTransactionReceipt', [creation]);
  assert.equal(result.contractAddress, predicted.predicted_address);
  assert.equal(await rpc('eth_getCode', [result.contractAddress, 'latest']), predicted.return_data);
});

test('missing execution steps for a contract are not successful evidence and empty transfers still work', async (t) => {
  const { svc, rpc, index, send } = await setup(t);
  const to = Wallet.createRandom().address;
  await rpc('hardhat_setCode', [to, '0x602a60005500']);
  await rpc('evm_mine');
  await send(to);
  const transfer = await send(Wallet.createRandom().address);
  let broken = true;
  const provider = async (method, args) => {
    const value = await rpc(method, args);
    if (broken && ['debug_traceCall', 'debug_traceTransaction'].includes(method)) value.structLogs = [];
    return value;
  };
  svc.rpc = index.rpc = provider;
  const status = await index.advance(network);
  assert.equal(status.error, 'incomplete_evidence');
  assert.equal(status.gap_count, 1);
  assert.equal(status.gaps[0].category, 'evidence');
  assert.equal((await index.execution(transfer)).success, true);
  await assert.rejects(simulate(svc, { ...network, to, data: '0x' }), { code: 'incomplete_evidence' });
  await assert.rejects(index.observations(to, { strict: true, kind: 'access' }), {
    code: 'incomplete_range',
  });
  broken = false;
  assert.equal((await index.advance(network)).complete, true);
  assert.equal((await index.observations(to, { strict: true, kind: 'access' })).total, 1);
  svc.rpc = async (method, args) => {
    const value = await rpc(method, args);
    if (method === 'debug_traceCall') value.structLogs.splice(1, 1);
    return value;
  };
  await assert.rejects(simulate(svc, { ...network, to, data: '0x' }), { code: 'incomplete_evidence' });
});

test('large genuine trace leaves a repairable gap without blocking later blocks', async (t) => {
  const { rpc, send, index, restart } = await setup(t);
  const to = Wallet.createRandom().address;
  const loop = '0x60335b' + '5f50'.repeat(1000) + '600190038060025700';
  await rpc('hardhat_setCode', [to, loop]);
  await rpc('evm_mine');
  const large = await send(to);
  await rpc('hardhat_setCode', [to, '0x00']);
  await rpc('evm_mine');
  const later = await send(to);
  const partial = await index.advance(network);
  assert.equal(partial.indexed_through, 1);
  assert.equal(partial.scanned_through, 4);
  assert.equal(partial.gaps[0].category, 'limit');
  assert.equal(partial.error, 'trace_limit');
  assert.equal((await index.execution(large, { receipt_only: true })).success, true);
  assert.equal((await index.execution(later)).trace_available, true);
  assert.equal((await index.observations(to, { direction: 'in', strict: true, from_block: 3 })).total, 1);
  await assert.rejects(index.observations(to, { direction: 'in', strict: true }), {
    code: 'incomplete_range',
  });
  const resumed = restart();
  assert.equal((await resumed.status()).gap_count, 1);
  const repaired = await resumed.advance({ ...network, retry_heavy: true });
  assert.equal(repaired.complete, true);
  assert.equal(repaired.transactions, 2);
  assert.equal(repaired.receipt_count, 2);
  assert.equal((await resumed.execution(large)).trace_available, true);
  assert.equal((await resumed.observations(to, { direction: 'in', strict: true })).total, 2);
});

test('stale tips cannot delete a verified suffix, reads remain available during an unrelated capture', async (t) => {
  const { send, index, rpc, svc } = await setup(t);
  const to = Wallet.createRandom().address;
  const early = await send(to);
  await rpc('evm_mine');
  await index.advance(network);
  const changes = () => svc.db.prepare('SELECT total_changes() n').get().n;
  const before = changes();
  svc.rpc = async (m, args) => (m === 'eth_blockNumber' ? '0x0' : rpc(m, args));
  const stale = await index.status();
  assert.equal(stale.stale, true);
  assert.equal(stale.source_state, 'provider_behind');
  await assert.rejects(index.observations(to, { strict: true }), { code: 'incomplete_range' });
  assert.equal(changes(), before);
  await index.advance(network);
  assert.equal(changes(), before);
  svc.rpc = rpc;
  assert.equal((await index.execution(early)).block_number, 1);
  await send(to);
  const started = Promise.withResolvers(),
    release = Promise.withResolvers();
  index.rpc = async (method, params) => {
    if (method === 'debug_traceTransaction') {
      started.resolve();
      await release.promise;
    }
    return rpc(method, params);
  };
  const writer = index.advance(network);
  await started.promise;
  let timeout;
  try {
    const read = await Promise.race([
      index.observations(to, { strict: true, to_block: 1, direction: 'in' }),
      new Promise((ok, fail) => {
        timeout = setTimeout(() => fail(Error('Read blocked by writer')), 1500);
      }),
    ]);
    assert.equal(read.items[0].tx_hash, early);
  } finally {
    clearTimeout(timeout);
    release.resolve();
    await writer;
  }
});

test('creation search and observation cursors survive appends and fail after reorg', async (t) => {
  const { account, deploy, rpc, index } = await setup(t);
  const first = await deploy('Voice', 2);
  const anchor = await rpc('evm_snapshot');
  const second = await deploy('Voice', 3);
  await index.advance(network);
  const filter = { creator: account.address, strict: true, limit: 1 };
  const page = await index.creations(filter);
  assert.equal(page.items[0].address, first);
  assert.equal(page.truncated, true);
  const obs = await index.observations(account.address, { limit: 1 });
  await deploy('Voice', 4);
  await index.advance(network);
  const next = await index.creations({ ...filter, cursor: page.next_cursor });
  assert.equal(next.items[0].address, second);
  assert.equal(next.truncated, false);
  const continuation = await index.observations(account.address, { cursor: obs.next_cursor });
  assert.equal(continuation.items.length, 1);
  assert.equal(continuation.items[0].frame.to, second);
  await rpc('evm_revert', [anchor]);
  await rpc('evm_mine');
  const before = await index.status();
  assert.equal(before.source_state, 'reorg_pending');
  assert.equal(before.complete, false);
  await index.advance(network);
  await assert.rejects(index.creations({ ...filter, cursor: page.next_cursor }), { code: 'stale_cursor' });
  await assert.rejects(index.observations(account.address, { cursor: obs.next_cursor }), {
    code: 'stale_cursor',
  });
  assert.equal((await index.creations({ address: second })).items.length, 0);
});

test('factory discovery indexes successful CREATE and CREATE2 by outer selector, never reverted children', async (t) => {
  const { send, index, rpc } = await setup(t);
  const compiled = await compile({
    entry: 'Factory.sol',
    contract: 'Factory',
    sources: {
      'Factory.sol': `pragma solidity ^0.8.26;
      contract Child { uint public value=1; }
      contract Factory {
        function make() external {
          new Child();
          new Child{salt: bytes32(uint256(5))}();
          try this.undo() {} catch {}
        }
        function undo() external {
          new Child();
          revert();
        }
      }`,
    },
  });
  const deployment = await send(null, compiled.bytecode);
  const factory = (await rpc('eth_getTransactionReceipt', [deployment])).contractAddress;
  const selector = new Interface(compiled.abi).encodeFunctionData('make');
  const tx = await send(factory, selector);
  const status = await index.advance(network);
  assert.equal(status.complete, true);
  const { items } = await index.creations({ creator: factory, selector, strict: true });
  assert.equal(items.length, 2);
  assert.deepEqual(
    items.map((i) => i.frame.op),
    ['CREATE', 'CREATE2'],
  );
  assert.ok(items.every((i) => i.tx_hash === tx && i.creator === factory && i.selector === selector));
  assert.equal((await index.creations({ selector: '0xfefefefe' })).items.length, 0);
  assert.ok((await index.execution(tx)).frames.some((f) => f.op === 'CREATE' && f.reverted));
  const read = new Interface(['function value() view returns (uint256)']).encodeFunctionData('value');
  const baseline = await rpc('evm_snapshot');
  await send(items[1].address, read);
  await assert.rejects(send(items[0].address, '0xfefefefe'));
  assert.equal((await index.advance(network)).complete, true);
  const search = { creator: factory, strict: true, selector: read };
  const calls = await index.creations(search);
  assert.deepEqual(
    calls.items.map((i) => [i.address, i.selector, i.used, i.matched_usage]),
    [[items[1].address, selector, true, true]],
  );
  assert.equal((await index.creations({ ...search, selector_scope: 'creation' })).items.length, 0);
  assert.equal((await index.creations({ ...search, selector_scope: 'usage' })).items.length, 1);
  assert.equal((await index.creations({ selector: '0xfefefefe' })).items.length, 0);
  assert.deepEqual(
    (await index.creations({ creator: factory, used: false })).items.map((i) => i.address),
    [items[0].address],
  );
  await assert.rejects(index.creations({ selector_scope: 'usage' }), { status: 400 });
  await assert.rejects(index.creations({ selector: read, selector_scope: 'unknown' }), { status: 400 });
  await assert.rejects(index.creations({ used: 1 }), { status: 400 });
  await rpc('evm_revert', [baseline]);
  await rpc('evm_mine');
  await rpc('evm_mine');
  assert.equal((await index.advance(network)).complete, true);
  assert.equal((await index.creations(search)).items.length, 0);
});

test('legacy traces require replay, preserve receipt evidence and recover the same values', async (t) => {
  const { svc, send, rpc, index, restart } = await setup(t);
  const to = Wallet.createRandom().address;
  const changes = [];
  for (const middle of [2, 3]) {
    await rpc('hardhat_setCode', [to, '0x60015f55600' + middle + '5f5560015f5500']);
    await rpc('evm_mine');
    changes.push(await send(to));
  }
  await index.advance(network);
  const original = await index.observations(to, { kind: 'access', strict: true });
  assert.deepEqual(
    original.items.map((e) => Number(BigInt(e.access.value))),
    [1, 2, 1, 1, 3, 1],
  );
  assert.equal((await index.observations(to, { kind: 'access', direction: 'in' })).total, 6);
  svc.db.exec(`DROP TABLE evm_created; DROP TABLE evm_history_gaps; DROP TABLE evm_history_progress;`);
  const upgraded = restart();
  assert.equal((await upgraded.status()).gap_count, 2);
  await assert.rejects(upgraded.execution(changes[0]), { code: 'trace_pending' });
  assert.equal((await upgraded.execution(changes[0], { receipt_only: true })).success, true);
  assert.equal((await upgraded.observations(to, { kind: 'access' })).items.length, 0);
  assert.equal((await upgraded.advance(network)).complete, true);
  assert.deepEqual((await upgraded.observations(to, { kind: 'access', strict: true })).items, original.items);
  assert.equal((await restart().status()).gap_count, 0);
});

test('the prepared preview reflects changed state and rejects an unrepresentable BASEFEE', async (t) => {
  const { rpc, account, svc } = await setup(t);
  const from = account.address,
    to = Wallet.createRandom().address;
  // Echo the current slot, then return a revert without modifying the proposal.
  await rpc('hardhat_setCode', [to, '0x5f545f5260205ff3']);
  await rpc('evm_mine');
  const proposal = await svc.prepare({ ...network, kind: 'write', to, from, data: '0x' });
  const request = { ...network, intent_id: proposal.id };
  const old = await simulate(svc, request);
  assert.equal(BigInt(old.return_data), 0n);
  await rpc('hardhat_setStorageAt', [to, '0x0', '0x' + '0'.repeat(63) + '1']);
  await rpc('evm_mine');
  const changed = await simulate(svc, request);
  assert.equal(BigInt(changed.return_data), 1n);
  assert.notEqual(changed.block_hash, old.block_hash);
  await rpc('hardhat_setCode', [to, '0x5f5ffd']);
  await rpc('evm_mine');
  const reverted = await simulate(svc, request);
  assert.equal(reverted.success, false);
  assert.equal(reverted.frames[0].reverted, true);
  await rpc('hardhat_setCode', [to, '0x485f5260205ff3']);
  await rpc('evm_mine');
  await assert.rejects(simulate(svc, request), { code: 'incomplete_evidence' });
});

test('omitted child frames leave receipts available but block strict history and simulation until repair', async (t) => {
  const { rpc, index, svc, send, restart } = await setup(t);
  const target = Wallet.createRandom().address.toLowerCase();
  const child = Wallet.createRandom().address.toLowerCase();
  await rpc('hardhat_setCode', [target, '0x6000600060006000600073' + child.slice(2) + '5af15000']);
  await rpc('hardhat_setCode', [child, '0x602a60005500']);
  await rpc('evm_mine');
  const hash = await send(target);
  assert.equal(BigInt(await rpc('eth_getStorageAt', [child, '0x0', 'latest'])), 42n);
  svc.rpc = index.rpc = async (method, params) => {
    const value = await rpc(method, params);
    if (method === 'debug_traceTransaction' || method === 'debug_traceCall')
      value.structLogs = value.structLogs.filter((x) => x.depth === 1);
    return value;
  };
  const failed = await index.advance(network);
  assert.equal(failed.complete, false);
  assert.deepEqual(failed.verified_through, { headers: 2, receipts: 2, frames: 1, accesses: 1 });
  assert.equal(failed.error, 'incomplete_evidence');
  assert.equal((await index.execution(hash, { receipt_only: true })).success, true);
  await assert.rejects(index.execution(hash), { code: 'trace_pending' });
  for (const kind of ['call', 'access', 'all'])
    await assert.rejects(index.observations(child, { kind, strict: true }), { code: 'incomplete_range' });
  await assert.rejects(index.creations({ strict: true }), { code: 'incomplete_range' });
  await assert.rejects(simulate(svc, { ...network, to: target, data: '0x' }), {
    code: 'incomplete_evidence',
  });
  const repaired = restart();
  assert.equal((await repaired.advance(network)).complete, true);
  const result = await repaired.execution(hash);
  assert.deepEqual(
    result.accesses.map((a) => [a.to, BigInt(a.value)]),
    [[child, 42n]],
  );
  // An older trace checkpoint cannot certify an empty child during an upgrade.
  repaired.db.exec('DROP TABLE evm_history_evidence');
  const migrated = restart();
  assert.equal((await migrated.status()).error, 'legacy_retrace');
  assert.equal((await migrated.execution(hash, { receipt_only: true })).success, true);
  await assert.rejects(migrated.execution(hash), { code: 'trace_pending' });
  assert.equal((await migrated.advance(network)).complete, true);
  assert.deepEqual(await migrated.execution(hash), result);
});

test('a failed prefix without a terminal step is never a full record of a reverted write', async (t) => {
  const { rpc, index, svc, send } = await setup(t);
  const to = Wallet.createRandom().address;
  await rpc('hardhat_setCode', [to, '0x602a60005560006000fd']);
  await rpc('evm_mine');
  await assert.rejects(send(to));
  const [hash] = (await rpc('eth_getBlockByNumber', ['latest', false])).transactions;
  svc.rpc = index.rpc = async (method, params) => {
    const value = await rpc(method, params);
    if (method === 'debug_traceTransaction' || method === 'debug_traceCall') {
      assert.equal(value.failed, true);
      value.structLogs = value.structLogs.slice(0, 2);
    }
    return value;
  };
  const status = await index.advance(network);
  assert.equal(status.error, 'invalid_trace');
  assert.equal((await index.execution(hash, { receipt_only: true })).success, false);
  await assert.rejects(index.observations(to, { strict: true, kind: 'access' }), {
    code: 'incomplete_range',
  });
  await assert.rejects(simulate(svc, { ...network, to, data: '0x' }), { code: 'invalid_trace' });
  svc.rpc = index.rpc = rpc;
  assert.equal((await index.advance(network)).complete, true);
  const result = await index.execution(hash);
  assert.equal(result.success, false);
  assert.deepEqual(
    result.accesses.map((a) => [a.op, BigInt(a.value), a.reverted]),
    [['SSTORE', 42n, true]],
  );
});

test('prepared simulation checks maximum total cost at the exact requested block', async (t) => {
  const { rpc, svc, account } = await setup(t);
  const from = account.address,
    to = Wallet.createRandom().address;
  await rpc('hardhat_setCode', [to, '0x00']);
  await rpc('evm_mine');
  const intent = await svc.prepare({ ...network, from, to, kind: 'write', value: '7', data: '0x' });
  const price = BigInt(intent.transaction.gas_limit) * BigInt(intent.transaction.max_fee_per_gas) + 7n;
  const request = { ...network, intent_id: intent.id };
  for (const amount of [0n, price - 1n]) {
    await rpc('hardhat_setBalance', [from, toQuantity(amount)]);
    await rpc('evm_mine');
    await assert.rejects(simulate(svc, request), { status: 409, code: 'insufficient_funds' });
  }
  await rpc('hardhat_setBalance', [from, toQuantity(price)]);
  await rpc('evm_mine');
  const funded = await simulate(svc, request);
  assert.equal(funded.success, true);
  assert.equal(funded.assumptions.balance, String(price));
  assert.equal(funded.assumptions.max_total_cost, String(price));
  await assert.rejects(simulate(svc, { ...request, block: 2 }), { code: 'insufficient_funds' });
});

test('64 MiB recovery replays a 208730-step trace with the bounded JSON adapter, without raising normal limits', async (t) => {
  const { rpc, index, svc, send } = await setup(t);
  const to = Wallet.createRandom().address;
  await rpc('hardhat_setCode', [to, '0x60685b' + '5f50'.repeat(1000) + '600190038060025700']);
  await rpc('evm_mine');
  const hash = await send(to);
  const normal = await send(Wallet.createRandom().address);
  const { rpcFor, traceTransaction } = await import('../src/rpc.mjs');
  const sizes = [];
  let excessive = false;
  const chunk = Buffer.alloc(1024 * 1024);
  t.mock.method(globalThis, 'fetch', async (_url, { body }) => {
    if (excessive) return { ok: true, body: Array(65).fill(chunk) };
    const { id, method, params } = JSON.parse(body);
    const result = await rpc(method, params);
    if (method === 'debug_traceTransaction' && params[0] === hash)
      assert.equal(result.structLogs.length, 208730);
    return new Response(JSON.stringify({ jsonrpc: '2.0', id, result }));
  });
  const provider = rpcFor('http://127.0.0.1:1');
  svc.rpc = index.rpc = (method, params) => provider(method, params, (size) => sizes.push(size));
  assert.equal((await index.advance(network)).error, 'too_large');
  assert.equal((await index.execution(normal)).trace_available, true);
  assert.equal((await index.execution(hash, { receipt_only: true })).success, true);
  assert.equal((await index.advance({ ...network, retry_heavy: true })).complete, true);
  assert.equal((await index.execution(hash)).trace_available, true);
  assert.equal(sizes.filter((n) => n > 32 * 1024 * 1024).length, 2);
  excessive = true;
  const before = sizes.length;
  await Promise.all([
    assert.rejects(traceTransaction(svc.rpc, [], { heavy: true }), { code: 'too_large' }),
    assert.rejects(svc.rpc('debug_traceTransaction', []), { code: 'too_large' }),
    assert.rejects(svc.rpc('debug_traceCall', []), { code: 'too_large' }),
    assert.rejects(traceTransaction(svc.rpc, [], { parallel: true }), { code: 'too_large' }),
  ]);
  assert.deepEqual(
    sizes
      .slice(before)
      .map((n) => n / 1024 / 1024)
      .sort((a, b) => a - b),
    [9, 33, 33, 65],
  );
});

test('parallel trace batches are bounded, ordered and discard all partial results before returning', async (t) => {
  const { rpc, index, svc, send } = await setup(t);
  const to = Wallet.createRandom().address;
  await rpc('hardhat_setCode', [to, '0x4360005500']);
  await rpc('evm_setAutomine', [false]);
  const hashes = [];
  for (let i = 0; i < 9; ++i) hashes.push(await send(to));
  await rpc('evm_mine');
  let active = 0,
    peak = 0,
    fail = true;
  svc.rpc = index.rpc = async (method, params) => {
    if (method !== 'debug_traceTransaction') return rpc(method, params);
    peak = Math.max(peak, ++active);
    try {
      if (fail && params[0] === hashes[2]) return null;
      await new Promise((resolve) => setImmediate(resolve));
      return await rpc(method, params);
    } finally {
      --active;
    }
  };
  assert.equal((await index.advance(network)).gap_count, 1);
  assert.equal(active, 0);
  assert.equal((await index.observations(to, { direction: 'in' })).total, 0);
  fail = false;
  assert.equal((await index.advance(network)).complete, true);
  assert.equal(peak, 4);
  assert.equal(active, 0);
  const incoming = await index.observations(to, { direction: 'in', strict: true });
  assert.deepEqual(
    incoming.items.map((i) => i.tx_hash),
    hashes,
  );
});

test('changing from one provider to two requires replay and preserves first gap age across repairs', async (t) => {
  const { rpc, index, svc, send } = await setup(t);
  const to = Wallet.createRandom().address;
  await rpc('hardhat_setCode', [to, '0x3450602a60005500']);
  await rpc('evm_mine');
  const hash = await send(to);
  assert.equal((await index.advance(network)).evidence_source, 'primary');
  assert.equal((await simulate(svc, { ...network, to, data: '0x' })).evidence_source, 'primary');
  svc.genesisHash = (await rpc('eth_getBlockByNumber', ['0x0', false])).hash;
  let mode = 'output';
  svc.reference = async (method, params) => {
    const value = await rpc(method, params);
    if (method === 'debug_traceTransaction' || method === 'debug_traceCall') {
      if (mode === 'output') value.returnValue = 'abcd';
      if (mode === 'result') value.failed = true;
      if (mode === 'gas') value.gas++;
      if (mode === 'opcode') value.structLogs[0].op = 'CALLDATASIZE';
      if (mode === 'slot') {
        const store = value.structLogs.find((log) => log.op === 'SSTORE');
        store.stack[store.stack.length - 1] = '1';
      }
    }
    return value;
  };
  const compared = new ExecutionIndex(svc);
  await assert.rejects(index.advance(network), { code: 'index_profile' });
  assert.equal((await compared.status()).complete, false);
  await assert.rejects(compared.execution(hash), { code: 'trace_pending' });
  assert.equal((await compared.execution(hash, { receipt_only: true })).success, true);
  svc.db.exec('UPDATE evm_history_gaps SET first_seen=first_seen-7000');
  for (const fault of ['output', 'result', 'gas', 'slot', 'opcode']) {
    mode = fault;
    const status = await compared.advance({ ...network, retry_heavy: true });
    assert.equal(status.error, 'incomplete_evidence');
    assert.ok(status.oldest_gap_seconds >= 7);
    await assert.rejects(compared.observations(to, { strict: true, kind: 'access' }), {
      code: 'incomplete_range',
    });
    await assert.rejects(simulate(svc, { ...network, to, data: '0x' }), { code: 'incomplete_evidence' });
  }
  mode = 'agree';
  const repaired = await compared.advance({ ...network, retry_heavy: true });
  assert.equal(repaired.complete, true);
  assert.equal(repaired.evidence_source, 'compared');
  assert.equal(repaired.oldest_gap_seconds, null);
  assert.equal(BigInt((await compared.execution(hash)).accesses[0].value), 42n);
  assert.equal((await new ExecutionIndex(svc).status()).complete, true);
});
