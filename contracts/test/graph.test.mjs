import test from 'node:test';
import assert from 'node:assert/strict';
import { DatabaseSync } from 'node:sqlite';
import { Interface, ZeroAddress, toBeHex, toQuantity } from 'ethers';
import { DependencyGraph, validateDependencies } from '../src/graph.mjs';

const A = toBeHex(1, 20),
  B = toBeHex(2, 20),
  C = toBeHex(3, 20),
  D = toBeHex(4, 20);
const hash = (n) => toBeHex(n, 32);
const iface = new Interface([
  'function source() view returns (address)',
  'function find(address) view returns (address)',
  'function getTitle() view returns (string)',
  'event Set(address indexed editor,address target)',
]);
const abi = JSON.parse(iface.formatJson());
const start = { number: 5, hash: hash(5), tx_hash: hash(100) };
const poll = { role: 'data', getter: 'source()' };
const listen = { role: 'events', event: 'Set(address,address)', field: 'target' };

function harness(t) {
  const db = new DatabaseSync(':memory:');
  t.after(() => db.close());
  const state = {
    hashes: new Map(),
    events: [],
    values: new Map(),
    rpcCount: 0,
    hashAt(n) {
      return this.hashes.get(n) ?? hash(n);
    },
    emit(n, target, seq = 0) {
      this.events.push({
        ...iface.encodeEventLog('Set', [D, target]),
        blockNumber: toQuantity(n),
        blockHash: this.hashAt(n),
        logIndex: toQuantity(seq),
        transactionHash: hash(100 * n + seq),
        address: A,
      });
    },
    async rpc(method, args) {
      this.rpcCount++;
      if (method === 'eth_getBlockByNumber') {
        return { number: args[0], hash: this.hashAt(Number(args[0])) };
      }
      if (method === 'eth_getLogs') {
        const [filter] = args;
        if (this.maxSpan && Number(filter.toBlock) - Number(filter.fromBlock) >= this.maxSpan) {
          throw Object.assign(new Error('block range too wide'), { rpcCode: -32005 });
        }
        assert.equal(filter.address, A);
        assert.deepEqual(filter.topics, [iface.getEvent('Set').topicHash]);
        return this.events.filter(
          (e) =>
            Number(e.blockNumber) >= Number(filter.fromBlock) &&
            Number(e.blockNumber) <= Number(filter.toBlock)
        );
      }
      assert.equal(method, 'eth_call');
      const [tx, block] = args;
      assert.equal(tx.data, iface.getFunction('source').selector);
      assert.equal(tx.to, A);
      if (typeof block === 'object') {
        assert.equal(block.requireCanonical, true);
        if (this.noPin) throw Object.assign(new Error('Invalid params'), { rpcCode: -32602 });
      }
      const n = Number(block.blockHash ?? block);
      assert.ok(this.values.has(n), 'No reading for ' + n);
      if (this.changeHash) this.hashes.set(n, hash(n + 50));
      return iface.encodeFunctionResult('source', [this.values.get(n)]);
    },
  };
  state.newGraph = (chainId = 1) => new DependencyGraph(db, chainId, state.rpc.bind(state));
  state.graph = state.newGraph();
  return state;
}

const timeline = (g, opts) => g.query(A, opts).edges.map((e) => [e.block_number, e.to, e.source]);

test('validation binds exact ABI signatures and rejects ambiguous or invalid rules', () => {
  validateDependencies(abi, [poll, listen, { role: 'creator', address: B }]);
  validateDependencies(abi, [{ ...listen, getter: 'source', address: B }]);
  for (const bad of [
    null,
    {},
    [null],
    [listen, listen],
    [{ ...poll, role: 'bad role' }],
    [{ ...poll, extra: 1 }],
    [{ role: 'missing' }],
    [{ role: 'missing', address: '0x1234' }],
    [{ role: 'missing', event: 'Set' }],
    [{ ...poll, getter: 'find' }],
    [{ ...poll, getter: 'getTitle' }],
    [{ ...poll, getter: 'xxx' }],
    [{ ...listen, field: 'missing' }],
    [{ ...listen, event: 'Unknown' }],
    [{ ...poll, field: 'target' }],
    Array.from({ length: 33 }, (_, i) => ({ role: String(i), address: A })),
  ])
    assert.throws(() => validateDependencies(abi, bad), { status: 400 });
});

test('static dependencies are historical, bidirectional, cycle safe and chain scoped', async (t) => {
  const state = harness(t);
  const g = state.graph;
  for (const [source, target] of [
    [A, B],
    [B, C],
    [C, A],
  ]) {
    g.register(source, [], [{ role: 'next', address: target }], start);
  }
  g.register(A, [], [{ role: 'next', address: B }], start);
  assert.deepEqual(timeline(g, { at_block: 4 }), []);
  assert.deepEqual(timeline(g, { at_block: 5 }), [[5, B, 'declared']]);
  assert.deepEqual(
    g.query(C, { direction: 'in', depth: 2 }).edges.map((e) => e.from),
    [B, A]
  );
  assert.deepEqual(
    g.query(A, { depth: 8 }).edges.map((e) => e.to),
    [B, C, A]
  );
  assert.equal(g.query(A, { depth: 8 }).truncated, false);
  assert.deepEqual(state.newGraph(2).query(A).edges, []);
  for (const bad of [
    { depth: 0 },
    { depth: 9 },
    { at_block: -1 },
    { direction: '!' },
    { history: true, depth: 2 },
  ]) {
    assert.throws(() => g.query(A, bad), { status: 400 });
  }
  await g.sync(5);
  assert.equal(state.rpcCount, 1);
  assert.deepEqual(g.anchor(), { number: 5, hash: hash(5) });
  assert.equal((await g.snapshot(A, { strict: true }, 5)).edges.length, 1);
});

test('reverse fan-out has a bounded and explicitly truncated response', (t) => {
  const { graph: g } = harness(t);
  for (let n = 1; n <= 501; n++) g.register(toBeHex(n, 20), [], [{ role: 'next', address: C }], start);
  const answer = g.query(C, { direction: 'in' });
  assert.equal(answer.edges.length, 500);
  assert.equal(answer.truncated, true);
});

test('event replay includes constructor, ordered same-block changes, zero target and deduplication', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [listen], start);
  state.emit(5, B);
  state.emit(7, D, 3);
  state.emit(7, C, 2);
  state.emit(7, C, 2);
  state.emit(9, ZeroAddress);
  const status = await g.sync(8);
  assert.deepEqual(status, {
    chain_id: 1,
    tip: 8,
    anchor: { number: 8, hash: hash(8) },
    tracked: 1,
    failed: 0,
  });
  assert.equal(g.query(A).edges[0].tx_hash, hash(703));
  assert.deepEqual(timeline(g, { history: true }), [
    [5, B, 'event'],
    [7, C, 'event'],
    [7, D, 'event'],
  ]);
  assert.deepEqual(timeline(g, { at_block: 6 }), [[5, B, 'event']]);
  assert.deepEqual(timeline(g, { at_block: 7 }), [[7, D, 'event']]);
  assert.equal(g.query(C, { direction: 'in' }).edges.length, 0);
  assert.equal(g.query(C, { direction: 'in', history: true }).edges.length, 1);
  assert.equal(g.query(B, { direction: 'in', at_block: 5 }).edges.length, 1);
  const reopened = state.newGraph();
  await Promise.all([reopened.sync(9), reopened.sync(9)]);
  assert.deepEqual(timeline(reopened), [[9, null, 'event']]);
  assert.equal(reopened.query(A, { history: true }).edges.length, 4);
  assert.equal(reopened.query(D, { direction: 'in' }).edges.length, 0);
});

test('getter-only polling catches up with every block, keeps failed ranges atomic, resumes after restart', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [{ ...poll, address: B }], start);
  state.values.set(5, B).set(6, C);
  assert.equal((await g.sync(7)).failed, 1);
  assert.deepEqual(timeline(g), [[5, B, 'declared']]);
  state.values.set(7, C);
  const reopened = state.newGraph();
  assert.equal((await reopened.sync(7)).failed, 0);
  assert.deepEqual(timeline(g, { history: true }), [
    [5, B, 'declared'],
    [5, B, 'getter'],
    [6, C, 'getter'],
  ]);
  state.values.clear();
  state.values.set(8, D);
  assert.equal((await reopened.sync(8)).failed, 0);
  assert.deepEqual(timeline(g), [[8, D, 'getter']]);
});

test('event+getter preserves log evidence and reconciles final state', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [{ ...poll, event: 'Set', field: 'target' }], start);
  state.emit(6, C);
  state.values.set(5, B).set(6, C).set(7, C).set(8, C).set(9, C).set(10, D);
  assert.equal((await g.sync(10)).failed, 0);
  assert.deepEqual(timeline(g, { history: true }), [
    [5, B, 'getter'],
    [6, C, 'event'],
    [10, D, 'getter'],
  ]);
});

test('combined history is bounded and advances only through successfully sampled blocks', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [{ ...poll, event: 'Set', field: 'target' }], start);
  for (let n = 5; n <= 36; n++) state.values.set(n, n === 18 ? C : B);
  assert.equal((await g.sync(38)).failed, 0);
  assert.equal(g.status(A).roles[0].indexed_through, 36);
  assert.deepEqual(timeline(g, { history: true }), [
    [5, B, 'getter'],
    [18, C, 'getter'],
    [19, B, 'getter'],
  ]);
  state.values.set(37, D);
  assert.equal((await g.sync(38)).failed, 1);
  assert.equal(g.status(A).roles[0].indexed_through, 36);
  assert.deepEqual(timeline(g), [[19, B, 'getter']]);
  state.values.set(38, D);
  assert.equal((await g.sync(38)).failed, 0);
  assert.deepEqual(timeline(g), [[37, D, 'getter']]);
});

test('a replaced confirmed header rewinds matching deployments and removes stale references', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [listen], start);
  state.emit(5, B);
  state.emit(6, C);
  await g.sync(6);
  assert.deepEqual(timeline(g), [[6, C, 'event']]);
  state.hashes.set(6, hash(99));
  state.events.pop();
  state.emit(6, D);
  assert.equal((await g.sync(7)).failed, 0);
  assert.deepEqual(timeline(g, { history: true }), [
    [5, B, 'event'],
    [6, D, 'event'],
  ]);
  assert.deepEqual(g.query(C, { direction: 'in', history: true }).edges, []);
});

test('a removed event stalls only the affected role, retry leaves no partial history', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [poll, listen], start);
  state.emit(5, B);
  state.events[0].removed = true;
  state.values.set(5, C);
  assert.equal((await g.sync(5)).failed, 1);
  assert.deepEqual(timeline(g), [[5, C, 'getter']]);
  state.events[0].removed = false;
  assert.equal((await g.sync(5)).failed, 0);
  assert.equal(g.query(A).edges.length, 2);
});

test('numeric fallback rejects a header change during the read', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [poll], start);
  state.noPin = true;
  state.values.set(5, C);
  assert.equal((await g.sync(5)).failed, 0);
  state.values.set(6, D);
  state.changeHash = true;
  assert.equal((await g.sync(6)).failed, 1);
  assert.deepEqual(timeline(g), [[5, C, 'getter']]);
});

test('log range reductions advance only up to the covered block and never skip events', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [listen], start);
  state.maxSpan = 2;
  for (let n = 5; n <= 8; n++) state.emit(n, n % 2 ? B : C);
  assert.equal((await g.sync(8)).failed, 0);
  assert.deepEqual(timeline(g), [[6, C, 'event']]);
  assert.equal((await state.newGraph().sync(8)).failed, 0);
  assert.deepEqual(timeline(g), [[8, C, 'event']]);
  assert.equal(timeline(g, { history: true }).length, 4);
});

test('the watcher refuses to attach a replacement deployment to the same address', async (t) => {
  const state = harness(t);
  const g = state.graph;
  g.register(A, abi, [listen], start);
  state.emit(5, B);
  assert.equal((await g.sync(5)).failed, 0);
  assert.deepEqual(timeline(g), [[5, B, 'event']]);
  state.hashes.set(5, hash(96));
  state.events = [];
  state.emit(5, C);
  assert.equal((await g.sync(5)).failed, 1);
  assert.deepEqual(g.query(A).edges, []);
  assert.deepEqual(g.query(B, { direction: 'in', history: true }).edges, []);
  assert.equal(g.status(A).roles[0].indexed_through, null);
});

test('a replaced tip during an empty log range must not advance the cursor', async (t) => {
  const state = harness(t);
  const rpc = state.rpc.bind(state);
  state.rpc = async (method, args) => {
    const value = await rpc(method, args);
    if (method === 'eth_getLogs') state.hashes.set(6, hash(60));
    return value;
  };
  const graph = state.newGraph();
  graph.register(A, abi, [listen], start);
  assert.equal((await graph.sync(6)).failed, 1);
  assert.equal(graph.status(A).roles[0].indexed_through, null);
  state.emit(6, C);
  assert.equal((await graph.sync(6)).failed, 0);
  assert.deepEqual(timeline(graph), [[6, C, 'event']]);
});
