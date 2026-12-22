// Run from contracts with node scripts/native-events.mjs after building DecentralisedArtServer.
import assert from 'node:assert/strict';
import { randomBytes } from 'node:crypto';
import { once } from 'node:events';
import { mkdirSync, mkdtempSync, rmSync } from 'node:fs';
import { createServer } from 'node:http';
import { join } from 'node:path';
import test from 'node:test';
import { setTimeout as sleep } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { Wallet, id, toBeHex, toQuantity } from 'ethers';
import solc from 'solc-30';
import { boundedBody } from '../src/rpc.mjs';
import { nativeServer } from '../test/native-server.mjs';
import { chainId, nodeFixture } from '../test/node.mjs';

const key = () => randomBytes(32).toString('hex');
const read = key(), admin = key();
const driver = fileURLToPath(new URL('../../build-agent/DecentralisedArtServer', import.meta.url));

function compileEmitters() {
  const content = `pragma solidity ^0.8.20;
    contract Channel {
      event Note(uint256 value);
      fallback() external {
        uint256 n = abi.decode(msg.data, (uint256));
        emit Note(n);
        emit Note(n+1);
      }
    }
    contract Sensor {
      event Reading(uint256 value) anonymous;
      fallback() external { emit Reading(abi.decode(msg.data, (uint256))); }
    }`;
  const result = JSON.parse(solc.compile(JSON.stringify({
    language: 'Solidity',
    sources: { 'Emitters.sol': { content } },
    settings: { evmVersion: 'cancun', outputSelection: { '*': { '*': ['evm.bytecode.object'] } } },
  })));
  assert.deepEqual((result.errors ?? []).filter((e) => e.severity === 'error'), []);
  return result.contracts['Emitters.sol'];
}

// Only requests made by the C++ application cross this boundary. Test transactions go
// directly to the private in-memory chain, so RPC counts exclude the test harness.
async function localChain(rpc) {
  rpc ??= await nodeFixture();
  const stats = { offline: false, failures: 0, requests: 0, filters: [], headers: [], traces: 0 };
  const server = createServer(async (req, res) => {
    const reply = { jsonrpc: '2.0', id: null };
    try {
      const body = JSON.parse(await boundedBody(req, 4 * 1024 * 1024, 413));
      reply.id = body.id;
      ++stats.requests;
      if (stats.offline) {
        ++stats.failures;
        throw Error('Fixture RPC unavailable');
      }
      if (body.method === 'eth_getLogs') stats.filters.push(body.params[0]);
      if (body.method === 'eth_getBlockByNumber') stats.headers.push(body.params[0]);
      if (body.method.startsWith('debug_trace')) ++stats.traces;
      // Exercise the configured confirmation depth on providers without a finalized tag.
      if (body.method === 'eth_getBlockByNumber' && body.params[0] === 'finalized')
        throw Object.assign(Error('Unsupported block tag'), { code: -32602 });
      reply.result = await rpc(body.method, body.params);
    } catch (e) {
      reply.error = { code: e.code ?? -32603, message: String(e.message).slice(0, 512) };
    }
    res.writeHead(200, { 'content-type': 'application/json' });
    res.end(JSON.stringify(reply));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  return { rpc, stats, server, url: 'http://127.0.0.1:' + server.address().port };
}

async function until(get, valid, label) {
  const deadline = Date.now() + 15000;
  let result;
  do {
    result = await get();
    if (valid(result)) return result;
    await sleep(100);
  } while (Date.now() < deadline);
  assert.fail(label + ' timed out: ' + JSON.stringify(result).slice(0, 600));
}

function eventClient(getRoot) {
  async function request(path, { body, token = read, expected = 200 } = {}) {
    const req = {
      headers: { ...(token ? { 'X-DCN-Contracts-Key': token } : {}), 'content-type': 'application/json' },
      ...(body && { method: 'POST', body: JSON.stringify(body) }),
      redirect: 'error',
    };
    const response = await fetch(getRoot() + path, { ...req, signal: AbortSignal.timeout(6000) });
    const data = await response.json();
    if (response.status === 409 && data.code === 'index_busy' && body && token === admin) return null;
    assert.equal(response.status, expected, path + ' ' + JSON.stringify(data).slice(0, 300));
    return data;
  }
  return request;
}

async function localSender(rpc) {
  const wallet = Wallet.createRandom();
  await rpc('hardhat_setBalance', [wallet.address, toQuantity(10n ** 20n)]);
  async function send(to, data) {
    const nonce = Number(await rpc('eth_getTransactionCount', [wallet.address, 'pending']));
    const raw = await wallet.signTransaction({
      chainId, nonce, type: 2, to, data, gasLimit: 1000000,
      maxPriorityFeePerGas: 1000000000n, maxFeePerGas: 10000000000n,
    });
    const hash = await rpc('eth_sendRawTransaction', [raw]);
    const receipt = await rpc('eth_getTransactionReceipt', [hash]);
    assert.equal(Number(receipt.status), 1);
    return receipt;
  }
  return send;
}

test('native event index follows arbitrary local contracts independently of PT and execution tracing', async (t) => {
  const fixtures = compileEmitters();
  const scratch = fileURLToPath(new URL('../../.agent/tmp/', import.meta.url));
  mkdirSync(scratch, { recursive: true });
  const dir = mkdtempSync(join(scratch, 'native-events-'));
  const network = await localChain();
  const { rpc, stats } = network;
  const previous = process.env.DCN_NATIVE_TEST_BINARY;
  let app;
  t.after(async () => {
    if (previous === undefined) delete process.env.DCN_NATIVE_TEST_BINARY;
    else process.env.DCN_NATIVE_TEST_BINARY = previous;
    await app?.close();
    await new Promise((ok) => network.server.close(ok));
    rmSync(dir, { recursive: true, force: true });
  });
  process.env.DCN_NATIVE_TEST_BINARY = driver;
  const start = () => nativeServer(dir, network.url, admin, {
    credentials: [{ key: read, scopes: ['read'] }, { key: admin, scopes: ['admin', 'read'] }],
    confirmations: 12, interval: 0, rpm: 3000,
    env: {
      DCN_COMPILER: 'off', DCN_RELAY: 'off', DCN_CONTRACTS_INDEX_FROM: '1',
      DCN_CONTRACTS_EVENTS: '1', DCN_CONTRACTS_EVENT_POLL_MS: '250',
      DCN_CONTRACTS_EVENT_KEEP_BLOCKS: '16',
    },
  });
  const request = eventClient(() => app.root);
  const get = (path, opts) => request('/chain/contracts' + path, opts);
  const state = () => get('/event-index');
  const advance = () => until(
    () => get('/event-index', { token: admin, body: { max_blocks: 8 } }),
    (result) => result !== null, 'Admin step'
  );
  const pt = () => request('/chain/feed?limit=10&include_unfinalized=1', { token: null });
  const send = await localSender(rpc);
  const deploy = async (fixture) =>
    (await send(null, '0x' + fixture.evm.bytecode.object)).contractAddress.toLowerCase();
  const a = await deploy(fixtures.Channel);
  const b = await deploy(fixtures.Sensor);
  app = await start();
  const baseline = await pt();
  assert.ok(Array.isArray(baseline.items));
  await get('/events', { token: null, expected: 401 });
  await get('/event-index', { body: { max_blocks: 8 }, expected: 403 });
  const notes = await send(a, toBeHex(20, 32));
  const reading = await send(b, toBeHex(44, 32));
  await rpc('evm_mine');
  const tip = Number(await rpc('eth_blockNumber'));
  const ready = await until(state, (s) => s.tip === tip, 'Background sync through empty block');
  assert.equal(ready.earliest, 1);
  assert.ok(ready.finalized < tip);
  assert.ok(stats.filters.length > 0);
  assert.ok(stats.filters.every((filter) => !filter.address && !filter.topics?.length));
  const scans = stats.filters.length;
  assert.equal((await advance()).indexed, 0);
  assert.deepEqual((await get('/events?finalized=true')).items, []);
  assert.equal(stats.filters.length, scans, 'Steady head must not re-read historical logs');

  const all = await request('/contracts/events?address=' + a + ',' + b + '&include_data=true');
  assert.deepEqual(all.items.map((row) => row.data), [44, 21, 20].map((n) => toBeHex(n, 32)));
  const anon = all.items[0];
  assert.deepEqual(anon.topics, []);
  assert.equal(anon.transaction_hash, reading.transactionHash);
  assert.equal(anon.block_hash, reading.blockHash);
  assert.equal(anon.block_number, Number(reading.blockNumber));
  assert.equal(anon.transaction_index, Number(reading.transactionIndex));
  assert.equal(anon.address, b);
  assert.equal(anon.finalized, false);
  assert.equal(anon.timestamp, Number((await rpc('eth_getBlockByNumber', [reading.blockNumber, false])).timestamp));
  const page = '/events?address=' + a + '&limit=1&include_data=true';
  const first = await get(page);
  assert.ok(first.next_cursor);
  const second = await get(page + '&cursor=' + encodeURIComponent(first.next_cursor));
  assert.deepEqual([...first.items, ...second.items], all.items.slice(1));
  assert.equal(second.next_cursor, null);
  const topic = id('Note(uint256)');
  const filtered = await get('/events?topic0=' + topic + '&tx_hash=' + notes.transactionHash);
  assert.deepEqual(filtered.items.map((v) => v.log_index), [1, 0]);
  assert.ok(filtered.items.every((v) => !Object.hasOwn(v, 'data')));
  const changes = await get('/event-changes?from_block=' + Number(notes.blockNumber));
  assert.deepEqual(changes.items.map((v) => v.address), [a, a, b]);
  assert.ok(changes.next_cursor);
  const snapshot = await rpc('evm_snapshot');
  const orphan = await send(a, toBeHex(70, 32));
  const height = Number(orphan.blockNumber);
  const before = await until(state, (s) => s.tip === height, 'Append');
  const forward = '/event-changes?from_block=' + Number(notes.blockNumber) +
    '&cursor=' + encodeURIComponent(changes.next_cursor);
  const appended = await get(forward);
  assert.deepEqual(appended.items.map((v) => v.transaction_hash), [orphan.transactionHash, orphan.transactionHash]);
  const stale = (await get(page)).next_cursor;
  assert.ok(stale);
  assert.equal(await rpc('evm_revert', [snapshot]), true);
  const replacement = await send(b, toBeHex(81, 32));
  assert.equal(Number(replacement.blockNumber), height);
  assert.notEqual(replacement.blockHash, orphan.blockHash);
  await until(state, (s) => s.revision > before.revision && s.tip === height, 'Same-height reorg');
  const canonical = await get('/events');
  assert.equal(canonical.items.length, 4);
  assert.equal(canonical.items[0].transaction_hash, replacement.transactionHash);
  assert.ok(canonical.items.every((r) => r.block_hash !== orphan.blockHash));
  await get(page + '&cursor=' + encodeURIComponent(stale), { expected: 409 });

  await app.close();
  app = await start();
  assert.equal((await state()).tip, height);
  assert.deepEqual((await get('/events')).items, canonical.items);
  stats.offline = true;
  await until(state, (s) => s.sync.phase === 'degraded', 'Simulated RPC outage');
  assert.ok(stats.failures > 0);
  assert.deepEqual((await get('/events')).items, canonical.items);
  assert.deepEqual(await pt(), baseline, 'Universal logs must not enter the PT feed');
  stats.offline = false;
  await rpc('evm_mine');
  await until(state, (s) => s.tip === height + 1 && s.sync.phase === 'current', 'RPC recovery');

  for (let i = 1; i < 12; ++i) await rpc('evm_mine');
  await until(state, (s) => s.finalized === height, 'Confirmation depth');
  const confirmed = await get('/events?finalized=true');
  assert.equal(confirmed.items.length, 4);
  assert.ok(confirmed.items.every((v) => v.finalized));
  for (let i = 0; i < 4; ++i) await rpc('evm_mine');
  await until(state, (s) => s.earliest === height + 1, 'Pruning finalized events');
  const afterPrune = await get('/events');
  assert.ok(afterPrune.range_truncated);
  assert.deepEqual(afterPrune.items, []);
  assert.equal(stats.traces, 0);
  await app.close();
  const recent = join(dir, 'recent');
  mkdirSync(recent);
  const recentServer = () => nativeServer(recent, network.url, read, {
    interval: 0, env: {DCN_COMPILER:'off', DCN_RELAY:'off', DCN_CONTRACTS_EVENTS:'1',
      DCN_CONTRACTS_EVENT_POLL_MS:'0', DCN_CONTRACTS_EVENT_KEEP_BLOCKS:'4'},
  });
  const current = Number(await rpc('eth_blockNumber'));
  app = await recentServer();
  assert.equal((await state()).start, current - 3);
  assert.equal((await state()).indexed_through, null);
  const step = () => get('/event-index', { body: { max_blocks: 8 } });
  assert.equal((await step()).indexed, 4);
  await get('/event-index', {body: {max_blocks:129}, expected:400});
  await get('/event-index', {body: {chain_id:1}, expected:400});
  await app.close();
  for(let i=0;i<5;i++) await rpc('evm_mine');
  app = await recentServer();
  assert.equal((await state()).start, current - 3);
  assert.equal((await step()).indexed, 5, 'Restart must not skip the first missed block');
  t.diagnostic('Verified two deployments, anonymous and typed events, cursors, reorg, restart, RPC outage, finality, retention and PT isolation.');
});

test('event index keeps data and control independent during RPC failover and parallel feed reads', async (t) => {
  const scratch = fileURLToPath(new URL('../../.agent/tmp/', import.meta.url));
  mkdirSync(scratch, { recursive: true });
  const dir = mkdtempSync(join(scratch, 'native-events-pool-'));
  const rpc = await nodeFixture();
  const previous = process.env.DCN_NATIVE_TEST_BINARY;
  const endpoints = [];
  let app;
  t.after(async () => {
    if (previous === undefined) delete process.env.DCN_NATIVE_TEST_BINARY;
    else process.env.DCN_NATIVE_TEST_BINARY = previous;
    await app?.close();
    await Promise.all(endpoints.map(({ server }) => new Promise((ok) => server.close(ok))));
    rmSync(dir, { recursive: true, force: true });
  });
  // Independent HTTP failure domains over the same private chain and identical genesis.
  for (let i = 0; i < 3; ++i) endpoints.push(await localChain(rpc));
  const [primary, control, spare] = endpoints;
  process.env.DCN_NATIVE_TEST_BINARY = driver;
  const start = (rpm = 10000) => nativeServer(dir, primary.url, admin, {
    credentials: [{ key: read, scopes: ['read'] }, { key: admin, scopes: ['admin', 'read'] }],
    confirmations: 1, interval: 0, rpm,
    env: {
      DCN_COMPILER: 'off', DCN_RELAY: 'off', DCN_UNITS: '10000',
      DCN_REFERENCE_RPC: control.url,
      DCN_CONTRACTS_EVENTS: '1', DCN_CONTRACTS_EVENT_FROM: '1', DCN_CONTRACTS_EVENT_POLL_MS: '0',
      DCN_CONTRACTS_EVENT_FALLBACK_RPCS: JSON.stringify([spare.url]),
      DCN_CONTRACTS_EVENT_COOLDOWN_MS: '300',
    },
  });
  const request = eventClient(() => app.root);
  const get = (path, opts) => request('/chain/contracts' + path, opts);
  const advance = () => get('/event-index', { token: admin, body: { max_blocks: 8 } });
  const send = await localSender(rpc);
  const deploy = await send(null, '0x' + compileEmitters().Channel.evm.bytecode.object);
  const contract = deploy.contractAddress.toLowerCase();
  app = await start();
  await get('/event-index', { body: { max_blocks: 8 }, expected: 403 });
  assert.equal((await advance()).indexed, 1);
  assert.deepEqual((await get('/events')).items, []);

  const note = await send(contract, toBeHex(120, 32));
  const firstScan = spare.stats.filters.length;
  const firstCheck = control.stats.headers.length;
  primary.stats.offline = true;
  assert.equal((await advance()).indexed, 1);
  assert.ok(primary.stats.failures > 0, 'Primary must have failed before the spare took over');
  assert.ok(spare.stats.filters.slice(firstScan).some((q) =>
    q.fromBlock === note.blockNumber && q.toBlock === note.blockNumber));
  assert.ok(control.stats.headers.slice(firstCheck).includes(note.blockNumber), 'Control must pin replacement data');
  assert.equal(control.stats.filters.length, 0, 'Control endpoint must stay independent');
  const first = await get('/events');
  assert.deepEqual(first.items.map((row) => row.transaction_hash), [note.transactionHash, note.transactionHash]);
  assert.ok(first.changes_cursor);

  const requestCounts = () => endpoints.map((endpoint) => endpoint.stats.requests);
  const before = requestCounts();
  const pages = await Promise.all(Array.from({ length: 128 }, () => get('/events')));
  for (const page of pages) assert.deepEqual(page.items, first.items);
  assert.deepEqual(requestCounts(), before, 'Parallel feed reads must be served from the index');

  // Reset the pool's cooldown state, keeping the on-disk checkpoint and cursor.
  await app.close();
  primary.stats.offline = false;
  app = await start();
  const next = await send(contract, toBeHex(130, 32));
  const dataScans = primary.stats.filters.length;
  const spareScans = spare.stats.filters.length;
  const spareHeaders = spare.stats.headers.length;
  control.stats.offline = true;
  assert.equal((await advance()).indexed, 1);
  assert.ok(control.stats.failures > 0, 'Original control must have failed');
  assert.ok(primary.stats.filters.slice(dataScans).some((q) =>
    q.fromBlock === next.blockNumber && q.toBlock === next.blockNumber));
  assert.ok(spare.stats.headers.slice(spareHeaders).includes(next.blockNumber), 'Spare must pin the new range');
  assert.equal(spare.stats.filters.length, spareScans, 'Control replacement must not fetch data logs');
  const changes = await get('/event-changes?cursor=' + encodeURIComponent(first.changes_cursor));
  assert.deepEqual(changes.items.map((row) => row.transaction_hash), [next.transactionHash, next.transactionHash]);
  const feed = await get('/events?include_data=true');
  assert.deepEqual(feed.items.map((row) => row.data), [131, 130, 121, 120].map((n) => toBeHex(n, 32)));
  assert.equal((await get('/event-index')).tip, Number(next.blockNumber));
  assert.ok(endpoints.every(({ stats }) => !stats.traces));
  const metrics = await get('/metrics', { token: admin });
  assert.equal(metrics.jobs.events.providers.reference_slot, 2);
  assert.equal(metrics.jobs.events.providers.switches, 1);
  assert.equal(metrics.queue.event_outstanding, 0);
  assert.equal(metrics.queue.event_backlog, 0);
  await app.close();
  control.stats.offline = false;
  app = await start(2);
  await Promise.all([get('/events'), get('/events')]);
  await get('/events', { expected: 429 });
  t.diagnostic('Verified independent primary and control failover, 128 concurrent reads without RPC, restart continuity and quota enforcement.');
});
