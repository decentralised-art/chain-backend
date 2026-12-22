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
  const pinned = g.query(A, { history: true, strict: true, cursor: first.next_cursor });
  assert.equal(pinned.at_block, 560);
  assert.deepEqual(pinned.edges, next.edges);
  g.register(A, [], [{ role: 'extra', address: C }], { number: 560, hash: h(560) });
  assert.throws(() => g.query(A, { history: true, cursor: first.next_cursor }), { code: 'stale_cursor' });
});
test('explicit reanchor after fork change records prior hash, replay and disable are durable', async (t) => {
  const { graph: g, replace, db } = setup(t);
  await g.sync(4);
  replace();
  await assert.rejects(g.snapshot(A, { strict: true }, 4), { code: 'incomplete_range' });
  await g.sync(4);
  assert.equal(g.status(A).failed, 1);
  const change = {
    action: 'reanchor',
    role: 'source',
    address: A,
    expected_hash: h(1),
    expected_version: 1,
    from_block: 2,
  };
  await g.change(change, 4);
  assert.equal(g.status(A).roles[0].start_hash, h(1002));
  assert.equal(g.query(A, { strict: true }).edges[0].to, B);
  await assert.rejects(g.change(change, 4), { code: 'stale_anchor' });
  await g.change(
    { address: A, role: 'source', action: 'disable', expected_hash: h(1002), expected_version: 2 },
    4
  );
  await g.sync(5);
  assert.equal(g.query(A).edges.length, 0);
  assert.equal(g.status(A).roles[0].disabled, true);
  assert.equal(db.prepare('SELECT count(*) n FROM evm_rule_audit').get().n, 2);
});

test('declared-only snapshots check branch before sync and refuse targeted recertification', async (t) => {
  const db = new DatabaseSync(':memory:');
  t.after(() => db.close());
  let suffix = 0;
  const rpc = async (method, args) => {
    assert.equal(method, 'eth_getBlockByNumber');
    return { number: args[0], hash: h(Number(args[0]) + suffix) };
  };
  const g = new DependencyGraph(db, 12345, rpc);
  g.register(A, [], [{ role: 'fixed', address: C }], { number: 1, hash: h(1), tx_hash: h(98) });
  await g.sync(1);
  assert.equal((await g.snapshot(A, { strict: true }, 1)).edges[0].to, C);
  suffix = 500;
  assert.equal((await g.snapshot(A, {}, 1)).complete, false);
  await assert.rejects(g.snapshot(C, { direction: 'in', strict: true }, 1), { code: 'incomplete_range' });
  await g.sync(2, B);
  await assert.rejects(g.snapshot(A, { strict: true }, 2), { code: 'incomplete_range' });
  assert.equal(g.query(A).edges.length, 0);
  assert.equal(g.status(A).failed, 1);
  g.removeDeployment(A, h(98));
  await g.sync(2);
  assert.deepEqual((await g.snapshot(A, { strict: true }, 2)).edges, []);
});

test('disabled and reanchored versions preserve intervals and reject ABA decisions', async (t) => {
  const { db, graph: g } = setup(t);
  await g.sync(39);
  await g.sync(39);
  const initial = g.query(A, { at_block: 37, strict: true, history: true });
  const first = g.query(A, { at_block: 37, history: true, strict: true, limit: 2 });
  const disable = { address: A, role: 'source', action: 'disable', expected_hash: h(1), expected_version: 1 };
  await assert.rejects(g.change({ ...disable, expected_version: undefined }, 39), {
    code: 'invalid_dependency',
  });
  await g.change(disable, 39);
  assert.equal(g.status(A).roles[0].version, 2);
  assert.deepEqual(g.query(A, { at_block: 37, strict: true, history: true }).edges, initial.edges);
  assert.equal(g.query(C, { direction: 'in', strict: true, at_block: 37 }).edges[0].from, A);
  assert.equal(g.query(A, { strict: true }).edges.length, 0);
  assert.equal(g.query(A, { strict: true, history: true }).edges.at(-1).end_block, 39);
  assert.deepEqual(
    g.query(A, { history: true, strict: true, cursor: first.next_cursor }).edges,
    initial.edges.slice(2)
  );
  await g.change({ ...disable, action: 'reanchor', expected_version: 2, from_block: 40 }, 40);
  assert.equal(g.query(A, { at_block: 39, strict: true }).edges.length, 0);
  const history = g.query(A, { strict: true, history: true });
  assert.equal(history.edges.at(-1).version, 3);
  assert.equal(history.edges[0].version, 1);
  await g.change(
    { ...disable, action: 'reanchor', expected_version: 3, expected_hash: h(40), from_block: 1 },
    40
  );
  await g.sync(40);
  await assert.rejects(g.change(disable, 40), { code: 'stale_version' });
  assert.equal(g.status(A).roles[0].version, 4);
  assert.equal(g.status(A).roles[0].disabled, false);
  assert.equal(db.prepare('SELECT count(*) n FROM evm_rule_audit').get().n, 3);
  assert.equal(db.prepare('SELECT count(*) n FROM evm_archived_edges WHERE version=1').get().n, 8);
  assert.throws(() => g.query(A, { history: true, cursor: first.next_cursor }), { code: 'stale_cursor' });
});

test('conflicting getter replacement is explicit, validated and separately versioned', async (t) => {
  const db = new DatabaseSync(':memory:');
  t.after(() => db.close());
  const extended = [...abi, { ...abi[0], name: 'alternative' }];
  let original;
  const rpc = async (method, args) => {
    if (method === 'eth_getBlockByNumber') return { hash: h(Number(args[0])), number: args[0] };
    if (method === 'eth_getCode') return '0x00';
    assert.equal(method, 'eth_call');
    original ??= args[0].data;
    return h(args[0].data === original ? 200 : 300);
  };
  const g = new DependencyGraph(db, 12345, rpc);
  const anchor = { number: 1, hash: h(1) };
  g.register(A, abi, [rule], anchor);
  await g.sync(5);
  const dependency = { ...rule, getter: 'alternative()' };
  assert.throws(() => g.register(A, extended, [dependency], anchor), { code: 'role_conflict' });
  const request = {
    address: A,
    role: 'source',
    expected_hash: h(1),
    expected_version: 1,
    action: 'replace',
    from_block: 3,
    abi: extended,
    dependency,
  };
  await assert.rejects(g.change({ ...request, abi }, 5), { code: 'invalid_dependency' });
  await assert.rejects(g.change({ ...request, role: 'other' }, 5), { code: 'invalid_dependency' });
  assert.equal(g.query(A, { strict: true }).edges[0].to, B);
  await g.change(request, 5);
  g.register(A, extended, [dependency], { number: 3, hash: h(3), tx_hash: h(25) });
  assert.equal(g.query(A, { at_block: 2, strict: true }).edges[0].to, B);
  assert.equal(g.query(A, { at_block: 3, strict: true }).edges[0].to, C);
  assert.deepEqual(
    g.query(A, { strict: true, history: true }).edges.map((e) => [e.version, e.to, e.end_block]),
    [
      [1, B, 3],
      [2, C, null],
    ]
  );
  await g.change(
    {
      ...request,
      expected_version: 2,
      expected_hash: h(3),
      from_block: 4,
      abi: [],
      dependency: { role: 'source', address: D },
    },
    5
  );
  assert.equal(g.query(A, { strict: true }).edges[0].to, D);
});

test('a removed deployment retains its own disable decision across restart and re-inclusion', async (t) => {
  const db = new DatabaseSync(':memory:');
  t.after(() => db.close());
  let branch = 0;
  const rpc = async (method, args) => ({ hash: h(branch + Number(args[0])), number: args[0] });
  const reopen = () => new DependencyGraph(db, 12345, rpc, { reference: rpc });
  const fixed = [{ role: 'fixed', address: B }];
  const g = reopen();
  g.register(A, [], fixed, { number: 4, hash: h(4), tx_hash: h(80) });
  await g.sync(5);
  const disable = { address: A, role: 'fixed', expected_hash: h(4), expected_version: 1, action: 'disable' };
  await g.change(disable, 5);
  assert.equal((await g.sync(3)).tip, 5);
  assert.equal(g.status(A).roles[0].disabled, true);
  g.removeDeployment(A, h(80));
  branch = 100;
  const restored = reopen();
  restored.register(A, [], fixed, { number: 5, hash: h(105), tx_hash: h(80) });
  await restored.sync(6);
  assert.equal(restored.status(A).roles[0].disabled, true);
  assert.equal(restored.status(A).roles[0].version, 3);
  assert.equal(restored.query(A, { strict: true }).edges.length, 0);
  restored.removeDeployment(A, h(80));
  restored.register(A, [], fixed, { number: 5, hash: h(105), tx_hash: h(81) });
  await restored.sync(6);
  assert.equal(restored.status(A).roles[0].disabled, false);
  assert.equal(restored.query(A, { strict: true }).edges[0].to, B);
});

test('reference divergence cannot rewrite graph state and stale closed history is never attested', async (t) => {
  const db = new DatabaseSync(':memory:');
  t.after(() => db.close());
  let branch = 0,
    reference = 0;
  const rpc = (offset) => async (method, args) => ({ number: args[0], hash: h(Number(args[0]) + offset()) });
  const g = new DependencyGraph(
    db,
    12345,
    rpc(() => branch),
    { reference: rpc(() => reference) }
  );
  g.register(A, [], [{ role: 'fixed', address: B }], { number: 1, hash: h(1) });
  await g.sync(4);
  await g.change(
    { address: A, role: 'fixed', action: 'disable', expected_version: 1, expected_hash: h(1) },
    4
  );
  branch = 100;
  await assert.rejects(g.sync(5), { code: 'reference_mismatch' });
  assert.equal(g.query(A, { at_block: 3 }).edges[0].to, B);
  reference = 100;
  await g.sync(5);
  assert.throws(() => g.query(A, { at_block: 3, strict: true }), { code: 'incomplete_range' });
  assert.equal(g.query(A, { history: true }).edges.length, 0);
  assert.equal(g.status(A).roles[0].disabled, true);
  assert.equal(db.prepare('SELECT count(*) n FROM evm_archived_edges').get().n, 1);
});

test('a follow ahead of re-inclusion cannot undo an operator disable', async (t) => {
  const { db } = setup(t);
  const rpc = async (method, args) =>
    method === 'eth_call' ? h(300) : { number: args[0], hash: h(Number(args[0])) };
  const g = new DependencyGraph(db, 12345, rpc);
  g.register(A, abi, [rule], { number: 1, hash: h(1), tx_hash: h(99) });
  await g.sync(2);
  await g.change(
    { address: A, role: 'source', action: 'disable', expected_version: 1, expected_hash: h(1) },
    2
  );
  g.removeDeployment(A, h(99));
  const later = { number: 3, hash: h(3) };
  g.register(A, abi, [rule], later);
  await g.sync(3);
  assert.equal(g.query(A).edges.length, 1);
  g.register(A, abi, [rule], { ...later, tx_hash: h(99) });
  await g.sync(4);
  assert.equal(g.status(A).roles[0].disabled, true);
  assert.equal(g.status(A).roles[0].version, 4);
  assert.equal(g.query(A, { strict: true }).edges.length, 0);
});

test('static-only persisted edges require verification when the store is opened', async (t) => {
  const db = new DatabaseSync(':memory:');
  t.after(() => db.close());
  db.exec(`
    CREATE TABLE evm_dependency_edges (
      chain_id INTEGER,owner TEXT,role TEXT,target TEXT,evidence TEXT,start_block INTEGER,
      block_hash TEXT,end_block INTEGER,tx_hash TEXT,sequence INTEGER
    );
    CREATE TABLE evm_graph_tip(chain_id INTEGER PRIMARY KEY,height INTEGER NOT NULL,hash TEXT);
    INSERT INTO evm_graph_tip VALUES (12345,1,NULL)
  `);
  db.prepare("INSERT INTO evm_dependency_edges VALUES (12345,?,'fixed',?,'declared',1,?,NULL,?,-1)").run(
    A,
    C,
    h(1),
    h(80)
  );
  const rpc = async (method, args) => ({ number: args[0], hash: h(Number(args[0])) });
  const g = new DependencyGraph(db, 12345, rpc);
  await assert.rejects(g.snapshot(A, { strict: true }, 1), { code: 'incomplete_range' });
  await g.sync(1);
  assert.equal((await g.snapshot(A, { strict: true }, 1)).edges[0].version, 1);
  g.register(A, [], [{ role: 'fixed', address: C }], { number: 1, hash: h(1), tx_hash: h(80) });
  assert.equal(g.query(A, { history: true }).edges.length, 1);
});
