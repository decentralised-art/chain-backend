// Run from the repository with node contracts/scripts/native-performance.mjs.
// Set DCN_TEST_ROUNDS or --rounds=3 to choose the number of repeated measurements.
// DCN_TEST_DRIVER overrides build-agent/DecentralisedArtServer. DCN_TEST_URL selects
// an unused loopback port. Both services and the Hardhat node are started here.
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import { once } from 'node:events';
import {
  closeSync,
  copyFileSync,
  existsSync,
  mkdirSync,
  mkdtempSync,
  openSync,
  realpathSync,
  readFileSync,
  rmSync,
  symlinkSync,
} from 'node:fs';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { basename, dirname, join, resolve } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { Wallet, toBeHex, toQuantity } from 'ethers';
import { chainId, nodeHTTP } from '../test/node.mjs';
import { rpcFor } from '../src/rpc.mjs';
import { serverFor } from '../src/server.mjs';

const script = fileURLToPath(import.meta.url);
const contracts = dirname(dirname(script));
const driver = resolve(
  process.env.DCN_TEST_DRIVER || join(contracts, '../build-agent/DecentralisedArtServer')
);
const build = dirname(driver);
const key = process.env.DCN_CONTRACTS_API_KEY || randomBytes(32).toString('hex');
const loopback = '127.0.0.1';
const target = toBeHex(0x1234, 20);
const blocks = 100;
const totalCalls = 96;
const rounds = Number(
  process.argv.find((arg) => arg.startsWith('--rounds='))?.split('=')[1] ?? process.env.DCN_TEST_ROUNDS ?? 3
);
assert.ok(Number.isInteger(rounds) && rounds >= 1 && rounds <= 10, 'Use 1–10 rounds');
const round = (n) => Math.round(n * 100) / 100;

async function nodeService() {
  const rpcURL = process.env.DCN_CONTRACTS_RPC;
  assert.equal(new URL(rpcURL).hostname, loopback);
  const api = await serverFor({
    rpcURL,
    rpc: rpcFor(rpcURL),
    chainId,
    key,
    interval: 0,
    indexFrom: 1,
    dbPath: join(process.cwd(), 'node.sqlite'),
    rpm: 10000,
    units: 100000,
    compiler: 'off',
    relay: false,
  });
  api.server.listen(Number(process.env.DCN_CONTRACTS_PORT), loopback);
  await once(api.server, 'listening');
  process.once('SIGTERM', () => api.close());
  process.once('SIGINT', () => api.close());
}

async function freePort(url) {
  let port = 0;
  if (url) {
    const u = new URL(url);
    assert.ok(
      u.protocol === 'http:' &&
        u.hostname === loopback &&
        u.port &&
        !u.username &&
        !u.password &&
        !u.search &&
        !u.hash &&
        ['/', '/chain/contracts', '/chain/contracts/'].includes(u.pathname),
      'DCN_TEST_URL requires an unused 127.0.0.1 HTTP port'
    );
    port = Number(u.port);
  }
  const probe = createServer().listen(port, loopback);
  await once(probe, 'listening');
  const available = probe.address().port;
  await new Promise((ok) => probe.close(ok));
  return available;
}

function prepareRuntime(dir) {
  const bin = join(dir, 'bin');
  mkdirSync(bin);
  for (const name of ['resources', 'pt']) symlinkSync(join(build, name), join(dir, name), 'dir');
  for (const name of ['solc-macos', 'solc-linux', 'build_timestamp', 'libevmone.0.15.dylib']) {
    if (existsSync(join(build, name))) copyFileSync(join(build, name), join(bin, name));
  }
  const executable = join(bin, 'DecentralisedArtServer');
  copyFileSync(driver, executable);
  return executable;
}

async function api(base, path, body) {
  const response = await fetch(base + path, {
    method: body ? 'POST' : 'GET',
    body: body && JSON.stringify({ chain_id: chainId, ...body }),
    headers: { 'X-DCN-Contracts-Key': key, 'Content-Type': 'application/json' },
    signal: AbortSignal.timeout(60000),
    redirect: 'error',
  });
  const result = await response.json();
  assert.equal(response.status, 200, path + ' failed: ' + JSON.stringify(result).slice(0, 400));
  return result;
}

async function launch(name, dir, rpcURL, children) {
  const native = name === 'native';
  const port = await freePort(native && process.env.DCN_TEST_URL);
  const base = 'http://' + loopback + ':' + port + '/chain/contracts/';
  const executable = native ? prepareRuntime(dir) : process.execPath;
  const args = native
    ? ['--port', String(port), '--events-chain-id', String(chainId)]
    : [script, '--node-service'];
  const log = join(dir, name + '.log');
  const fd = openSync(log, 'w', 0o600);
  const proc = spawn(executable, args, {
    cwd: dir,
    stdio: ['ignore', fd, fd],
    env: {
      PATH: '/usr/bin:/bin',
      HOME: dir,
      TMPDIR: dir,
      DCN_CONTRACTS_API_KEY: key,
      DCN_CONTRACTS_RPC: rpcURL,
      DCN_CONTRACTS_CHAIN_ID: String(chainId),
      DCN_CONTRACTS_DIR: join(dir, 'native'),
      DCN_CONTRACTS_PORT: String(port),
      DCN_CONTRACTS_POLL_MS: '0',
      DCN_CONTRACTS_INDEX_FROM: '1',
      DCN_RPM: '10000',
      DCN_UNITS: '100000',
      DCN_RELAY: 'enabled',
      DCN_COMPILER: 'local',
      DCN_COMPILER_ROOT: contracts,
      DCN_SOLC_30: join(build, 'solc-macos'),
      DCN_NODE: process.execPath,
    },
  });
  closeSync(fd);
  children.push(proc);
  await once(proc, 'spawn');
  const deadline = Date.now() + 180000;
  while (Date.now() < deadline && proc.exitCode === null && !proc.signalCode) {
    try {
      assert.equal((await api(base, 'health')).chain_id, chainId);
      return base;
    } catch (e) {
      if (e.cause?.code !== 'ECONNREFUSED') throw e;
      await sleep(100);
    }
  }
  throw Error(
    name + ' startup failed. ' + readFileSync(log, 'utf8').replaceAll(key, '[redacted]').slice(-1200)
  );
}

async function stop(proc) {
  if (proc.exitCode !== null || proc.signalCode || !proc.pid) return;
  const done = once(proc, 'exit');
  proc.kill('SIGTERM');
  const timer = setTimeout(() => proc.kill('SIGKILL'), 5000);
  try {
    await done;
  } finally {
    clearTimeout(timer);
  }
}

// Meter the provider directly, including traffic from worker threads.
function providerMeter(node) {
  let current;
  node.server.prependListener('request', (req) => {
    const counts = current;
    if (!counts) return;
    let payload = '';
    req.on('data', (part) => {
      payload += part.toString();
    });
    req.on('end', () => {
      const { method } = JSON.parse(payload);
      counts[method] = (counts[method] || 0) + 1;
    });
  });
  return async (run) => {
    const methods = {};
    current = methods;
    try {
      const start = performance.now();
      const result = await run();
      const elapsed = performance.now() - start;
      const rpc = Object.values(methods).reduce((a, b) => a + b, 0);
      assert.ok(rpc > 0);
      return { ...result, ms: round(elapsed), rpc, methods };
    } finally {
      current = null;
    }
  };
}

async function oneCall(base, hash) {
  const output = await api(base, 'call', { to: target, data: '0x12345678' });
  assert.equal(output.return_data, toBeHex(42, 32));
  assert.equal(output.to, target);
  assert.equal(output.block_hash, hash);
  return output;
}

async function calls(base, concurrency, hash) {
  const latency = [];
  for (let n = 0; n < totalCalls; n += concurrency) {
    await Promise.all(
      Array.from({ length: concurrency }, async () => {
        const before = performance.now();
        await oneCall(base, hash);
        latency.push(performance.now() - before);
      })
    );
  }
  latency.sort((a, b) => a - b);
  const p = (n) => round(latency[Math.ceil(n * latency.length) - 1]);
  return { calls: totalCalls, concurrency, p50_ms: p(0.5), p95_ms: p(0.95) };
}

async function catchUp(base, { height, count, perBlock, hash }) {
  const page = await api(base, 'index', { max_blocks: blocks });
  assert.equal(page.error, null);
  assert.equal(page.complete, true);
  assert.equal(page.indexed_through, height);
  assert.equal(page.transactions, count);
  assert.equal(page.gap_count, 0);
  assert.equal(page.block_hash, hash);
  return {
    blocks,
    tx_per_block: perBlock,
    transactions: blocks * perBlock,
    gaps: page.gap_count,
    indexed_through: page.indexed_through,
    block_hash: page.block_hash,
  };
}

async function mine(node, owner, state, perBlock) {
  let last;
  for (let i = 0; i < blocks; ++i) {
    for (let j = 0; j < perBlock; ++j) {
      const signed = await owner.signTransaction({
        to: target,
        chainId,
        type: 2,
        nonce: state.count++,
        gasLimit: 80000,
        maxFeePerGas: 10000000000n,
        maxPriorityFeePerGas: 1000000000n,
      });
      last = await node.rpc('eth_sendRawTransaction', [signed]);
    }
    await node.rpc('evm_mine');
    const header = await node.rpc('eth_getBlockByNumber', ['latest', false]);
    assert.equal(Number(header.number), ++state.height);
    assert.equal(header.transactions.length, perBlock);
    state.hash = header.hash;
  }
  return { ...state, perBlock, last };
}

function median(values) {
  const sorted = values.slice().sort((a, b) => a - b);
  return round((sorted[Math.floor((values.length - 1) / 2)] + sorted[Math.floor(values.length / 2)]) / 2);
}

function summarize(samples, name) {
  const result = {};
  for (const label of Object.keys(samples[0][name])) {
    const batches = samples.map((sample) => sample[name][label]);
    const medians = {};
    for (const [key, value] of Object.entries(batches[0])) {
      if (typeof value === 'number' && key !== 'indexed_through')
        medians[key] = median(batches.map((b) => b[key]));
    }
    result[label] = medians;
  }
  return result;
}

async function compare() {
  assert.ok(existsSync(driver), 'Build the native server or set DCN_TEST_DRIVER');
  const dir = mkdtempSync(join(realpathSync(tmpdir()), 'dcn-performance-'));
  const children = [];
  let node;
  try {
    node = await nodeHTTP();
    assert.equal(await node.rpc('eth_chainId'), toQuantity(chainId));
    const meter = providerMeter(node);
    const owner = Wallet.createRandom();
    await node.rpc('hardhat_setBalance', [owner.address, toQuantity(10n ** 20n)]);
    // Return 42 on eth_call. The identical code records each mined transaction's block number.
    await node.rpc('hardhat_setCode', [target, '0x43600055602a60005260206000f3']);
    const services = {};
    for (const name of ['node', 'native']) services[name] = await launch(name, dir, node.url, children);

    // Warm up both execution indexes before measuring. Mine only between paired measurements.
    await node.rpc('evm_setAutomine', [false]);
    await node.rpc('evm_mine');
    const state = {
      height: 1,
      count: 0,
      hash: (await node.rpc('eth_getBlockByNumber', ['latest', false])).hash,
    };
    for (const base of Object.values(services)) {
      for (let i = 0; i < 8; ++i) await oneCall(base, state.hash);
      assert.equal((await api(base, 'index', { max_blocks: 1 })).indexed_through, state.height);
    }
    const samples = [];
    for (let r = 0; r < rounds; ++r) {
      const sample = { node: {}, native: {} };
      const order = r % 2 ? ['native', 'node'] : ['node', 'native'];
      for (const [label, concurrency] of [
        ['sequential', 1],
        ['parallel', 8],
      ]) {
        for (const name of order) {
          const batch = await meter(() => calls(services[name], concurrency, state.hash));
          assert.ok(batch.methods.eth_call > 0 && batch.methods.eth_call <= totalCalls);
          batch.rpc_per_call = round(batch.rpc / totalCalls);
          batch.calls_per_s = round((totalCalls * 1000) / batch.ms);
          sample[name][label] = batch;
        }
        order.reverse();
      }
      for (const [label, perBlock] of [
        ['empty', 0],
        ['single_tx', 1],
        ['multi_tx', 4],
      ]) {
        const mined = await mine(node, owner, state, perBlock);
        for (const name of order) {
          const base = services[name];
          const batch = await meter(() => catchUp(base, mined));
          batch.blocks_per_s = round((blocks * 1000) / batch.ms);
          batch.tx_per_s = round((batch.transactions * 1000) / batch.ms);
          sample[name][label] = batch;
          if (!mined.last) continue;
          const execution = await api(base, 'execution?chain_id=' + chainId + '&tx_hash=' + mined.last);
          assert.equal(execution.success, true);
          assert.equal(BigInt(execution.accesses[0].value), BigInt(mined.height));
        }
        order.reverse();
      }
      samples.push(sample);
    }
    console.log(
      JSON.stringify(
        {
          profile: 'Hardhat Cancun / loopback',
          chain_id: chainId,
          driver: basename(driver),
          rounds,
          medians: { node: summarize(samples, 'node'), native: summarize(samples, 'native') },
          samples,
        },
        null,
        2
      )
    );
  } finally {
    await Promise.all(children.map(stop));
    await node?.close();
    rmSync(dir, { recursive: true, force: true });
  }
}

if (process.argv[2] === '--node-service') await nodeService();
else await compare();
