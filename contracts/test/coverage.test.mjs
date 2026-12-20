import { test } from 'node:test';
import assert from 'node:assert/strict';
import { DatabaseSync } from 'node:sqlite';
import { toBeHex } from 'ethers';
import { DependencyGraph } from '../src/graph.mjs';
const a = (n) => toBeHex(n, 20),
  h = (n) => toBeHex(n, 32);
const A = a(100),
  B = a(200),
  C = a(300),
  D = a(400);
const abi = [
  { type: 'function', name: 'source', inputs: [], outputs: [{ type: 'address' }], stateMutability: 'view' },
];
const rule = { role: 'source', getter: 'source()' };
function setup(t) {
  const db = new DatabaseSync(':memory:');
  t.after(() => db.close());
  let fork = 0;
  const rpc = async (method, args) => {
    if (method === 'eth_getBlockByNumber' && args[0] === 'latest')
      return { hash: h(39 + fork), number: '0x27' };
    if (method === 'eth_getBlockByNumber') return { hash: h(Number(args[0]) + fork), number: args[0] };
    if (method === 'eth_getCode') return '0x00';
    if (method === 'eth_call') {
      const n = Number(args[1].blockHash) - fork;
      return h(n <= 32 ? 200 : n % 2 ? 300 : 200);
    }
    throw Error(method);
  };
  const graph = new DependencyGraph(db, 31337, rpc);
  graph.register(A, abi, [rule], { number: 1, hash: h(1) });
  return {
    db,
    graph,
    replace: () => {
      fork += 1000;
    },
  };
}
test('incomplete graph never attests stale or future targets, including unseen incoming roles', async (t) => {
  const { graph: g } = setup(t);
  g.register(D, [], [{ role: 'nested', address: A }], { number: 1, hash: h(1) });
  await g.sync(39);
  assert.equal(g.query(A).indexed_through, 32);
  assert.equal(g.query(A).complete, false);
  assert.equal(g.query(A, { at_block: 32, strict: true }).edges[0].to, B);
  for (const [root, params] of [
    [A, {}],
    [C, { direction: 'in' }],
    [D, { depth: 2 }],
  ]) {
    assert.throws(() => g.query(root, { ...params, strict: true }), { code: 'incomplete_range' });
  }
  assert.throws(() => g.query(A, { at_block: 900 }), { code: 'future_block' });
  await g.sync(39);
  assert.equal(g.query(A, { strict: true }).edges[0].to, C);
  assert.equal(g.query(C, { direction: 'in', strict: true }).edges[0].from, A);
});
test('a lagging provider cannot erase or attest the stored watch cursor', async (t) => {
  const { graph: g } = setup(t);
  await g.sync(39);
  await g.sync(39);
  assert.equal((await g.sync(10)).tip, 39);
  assert.equal((await g.snapshot(A, {}, 10)).complete, false);
  assert.equal((await g.snapshot(A, { strict: true }, 39)).edges[0].to, C);
});
test('all 529 role changes are reachable exactly once with valid sequence and intervals', async (t) => {
  const { graph: g } = setup(t);
  for (let i = 0; i < 18; i++) await g.sync(560);
  const first = g.query(A, { strict: true, history: true });
  assert.equal(first.edges.length, 500);
  assert.ok(first.truncated && first.next_cursor);
  const next = g.query(A, { strict: true, history: true, cursor: first.next_cursor });
  assert.equal(next.next_cursor, null);
  assert.equal(next.edges.length, 29);
  const all = first.edges.concat(next.edges);
  assert.equal(new Set(all.map((x) => x.block_number)).size, 529);
  assert.equal(all.at(-1).block_number, 560);
  for (let i = 0; i < all.length - 1; i++) assert.equal(all[i].end_block, all[i + 1].block_number);
  const incoming = (target) => {
    let cursor,
      rows = [];
    do {
      const page = g.query(target, { direction: 'in', history: true, limit: 17, cursor });
      rows.push(...page.edges);
      cursor = page.next_cursor;
    } while (cursor);
    return rows;
  };
  assert.equal(incoming(B).length + incoming(C).length, 529);
  await g.sync(561);
  assert.throws(() => g.query(A, { history: true, cursor: first.next_cursor }), { code: 'stale_cursor' });
});
test('explicit reanchor after fork change records prior hash, replay and disable are durable', async (t) => {
  const { graph: g, replace, db } = setup(t);
  await g.sync(4);
  replace();
  await assert.rejects(g.snapshot(A, { strict: true }, 4), { code: 'incomplete_range' });
  await g.sync(4);
  assert.equal(g.status(A).failed, 1);
  const change = { action: 'reanchor', role: 'source', address: A, expected_hash: h(1), from_block: 2 };
  await g.change(change, 4);
  assert.equal(g.status(A).roles[0].start_hash, h(1002));
  assert.equal(g.query(A, { strict: true }).edges[0].to, B);
  await assert.rejects(g.change(change, 4), { code: 'stale_anchor' });
  await g.change({ address: A, role: 'source', action: 'disable', expected_hash: h(1002) }, 4);
  await g.sync(5);
  assert.equal(g.query(A).edges.length, 0);
  assert.equal(g.status(A).roles[0].disabled, true);
  assert.equal(db.prepare('SELECT count(*) n FROM evm_rule_audit').get().n, 2);
});
