import test from 'node:test';
import { nativeServer } from './native-server.mjs';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { createServer } from 'node:http';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { Wallet, hexlify, randomBytes, toQuantity } from 'ethers';
import { nodeFixture } from './node.mjs';
import { boundedBody } from '../src/rpc.mjs';

const chainId = 12345;
const date = new Date('2026-01-01T12:00:00Z');
const at = (rpc, step) => rpc('evm_setNextBlockTimestamp', [date.getTime() / 1000 + step]);
const endpoint = (port) => 'http://127.0.0.1:' + port;
async function listen(server) {
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  return server.address().port;
}

// Preserve a separate EVM state for each node. Meter the actual JSON replies
// at the server socket, independently of the application's own counters.
async function provider() {
  const rpc = await nodeFixture(chainId, date);
  const counters = { calls: 0, bytes: 0 };
  const faults = new Set();
  const server = createServer(async (req, res) => {
    const { id, method, params } = JSON.parse(await boundedBody(req, 1024 * 1024, 413));
    const reply = { id, jsonrpc: '2.0' };
    counters.calls++;
    try {
      if (faults.has('*') || faults.has(method)) throw Error('Fixture RPC unavailable');
      const result = await rpc(method, params);
      if (faults.has('drop-child') && method === 'debug_traceCall')
        result.structLogs = result.structLogs.filter((log) => log.depth === 1);
      if (faults.has('different-write') && method.startsWith('debug_trace')) {
        const store = result.structLogs.find((log) => log.op === 'SSTORE');
        store.stack[store.stack.length - 2] = '2b';
      }
      reply.result = result;
    } catch (error) {
      reply.error = { code: error.code ?? -32601, message: error.message };
    }
    const body = JSON.stringify(reply);
    counters.bytes += Buffer.byteLength(body);
    res.writeHead(200, { 'content-type': 'application/json' });
    res.end(body);
  });
  const url = endpoint(await listen(server));
  return {
    rpc,
    url,
    counters,
    faults,
    close: async () => {
      server.closeAllConnections();
      await new Promise((resolve) => server.close(resolve));
    },
  };
}

test(
  'CLI validates independent nodes, reports each trace capability and meters both providers during incidents',
  { timeout: 30000 },
  async (t) => {
    const dir = mkdtempSync(join(tmpdir(), 'dcn-cli-'));
    const services = [];
    let child;
    t.after(async () => {
      if (child && child.exitCode === null && child.signalCode === null) {
        const stopped = once(child, 'exit');
        child.kill('SIGTERM');
        const timer = setTimeout(() => child.kill('SIGKILL'), 5000);
        try {
          await stopped;
        } finally {
          clearTimeout(timer);
        }
      }
      await Promise.all(services.map((service) => service.close()));
      rmSync(dir, { recursive: true, force: true });
    });
    const primary = await provider();
    services.push(primary);
    const control = await provider();
    services.push(control);
    const from = Wallet.createRandom();
    const to = Wallet.createRandom().address;
    const target = Wallet.createRandom().address;
    const tx = await from.signTransaction({
      to,
      chainId,
      type: 2,
      nonce: 0,
      gasLimit: 100000,
      maxFeePerGas: 10000000000n,
      maxPriorityFeePerGas: 1000000000n,
    });
    for (const { rpc } of services) {
      await rpc('hardhat_setBalance', [from.address, toQuantity(10n ** 20n)]);
      await rpc('hardhat_setCode', [
        to,
        '0x6000600060006000600073' + target.slice(2) + '5af150602a60005260206000f3',
      ]);
      await rpc('hardhat_setCode', [target, '0x602a60005500']);
      await at(rpc, 60);
      await rpc('evm_mine');
      await at(rpc, 120);
      await rpc('eth_sendRawTransaction', [tx]);
    }
    const header = (rpc, n) => rpc('eth_getBlockByNumber', [toQuantity(n), false]);
    const block = await header(primary.rpc, 2);
    assert.equal((await header(control.rpc, 2)).hash, block.hash);
    assert.equal(Number(await control.rpc('eth_getStorageAt', [target, '0x0', 'latest'])), 42);
    const synchronized = await control.rpc('evm_snapshot');
    async function mine(rpc, step) {
      await at(rpc, step);
      await rpc('evm_mine');
    }
    for (const { rpc } of services) await mine(rpc, 180);
    const profile = {
      format: 'structLogs-v1',
      genesis: (await header(primary.rpc, 0)).hash,
      block: 2,
      block_hash: block.hash,
      tx_hash: block.transactions[0],
      to,
      data: '0x',
      output: await primary.rpc('eth_call', [{ to }, 'latest']),
    };
    const reserve = createServer();
    const port = await listen(reserve);
    await new Promise((resolve) => reserve.close(resolve));
    const secret = hexlify(randomBytes(32));
    const inventory = {
      chain_id: chainId,
      pt_senders: [],
      projects: [
        {
          project: 'cli',
          port,
          senders: [from.address],
          access: [{ secret: 'DCN_KEY_CLI', scopes: ['read', 'simulate', 'compile', 'admin', 'prepare'] }],
        },
      ],
    };
    const env = {
      HOME: dir,
      PATH: process.env.PATH,
      DCN_CONTRACTS_DIR: dir,
      DCN_CONTRACTS_RPC: primary.url,
      DCN_REFERENCE_RPC: control.url,
      DCN_TRACE_PROFILE: JSON.stringify(profile),
      DCN_PROJECTS: JSON.stringify(inventory),
      DCN_PROJECT: 'cli',
      DCN_KEY_CLI: secret,
      DCN_CONTRACTS_CHAIN_ID: String(chainId),
      DCN_CONTRACTS_CONFIRMATIONS: '1',
      DCN_CONTRACTS_POLL_MS: '60000',
      DCN_RELAY: 'disabled',
      DCN_RPM: '16',
    };
    if(process.env.DCN_NATIVE_TEST_BINARY) {
      env.DCN_COMPILER='off';
      const native=await nativeServer(dir,primary.url,secret,{port,chainId,env});
      child=native.proc;
    } else {
    child = spawn(process.execPath, ['src/server.mjs'], {
      cwd: new URL('../', import.meta.url),
      env,
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    let stdout = '',
      stderr = '';
    child.stdout.on('data', (chunk) => {
      stdout += chunk;
    });
    child.stderr.on('data', (chunk) => {
      stderr += chunk;
    });
    for (
      let tries = 0;
      tries < 200 && child.exitCode === null && !stdout.includes('on port ' + port);
      ++tries
    )
      await delay(25);
    assert.ok(stdout.includes('on port ' + port), stderr.slice(-500));
    }
    async function request(route, body) {
      const r = await fetch(endpoint(port) + '/chain/contracts/' + route, {
        method: body ? 'POST' : 'GET',
        body: body ? JSON.stringify(body) : undefined,
        redirect: 'error',
        headers: {
          'content-type': 'application/json',
          'x-dcn-contracts-key': secret,
          'x-dcn-project': 'cli',
        },
        signal: AbortSignal.timeout(5000),
      });
      assert.ok(r.headers.get('x-request-id'));
      return { ...(await r.json()), httpStatus: r.status };
    }
    let first;
    for (let i = 0; i < 20; ++i) {
      first = await request('metrics');
      if (
        first.index_worker?.calls &&
        !first.queue.history_running &&
        !first.queue.graph_running &&
        !first.queue.ledger_running
      )
        break;
      await delay(50);
    }
    assert.ok(first.index_worker?.control.calls > 0);
    assert.ok(first.index_worker?.primary.calls > 0);
    const current = await request('ready');
    assert.equal(current.project, 'cli');
    assert.equal(current.ready, true, JSON.stringify(current.alerts));
    assert.equal(current.capabilities.compile, false);
    assert.equal(current.capabilities.relay, false);
    assert.equal(current.index.complete, true);
    assert.equal(current.index.evidence_source, 'compared');
    assert.equal(current.index.oldest_gap_seconds, null);
    assert.deepEqual(current.probes, { historical_call: true, trace_call: true, trace_transaction: true });
    const input = { chain_id: chainId, to, data: '0x' };
    for (const fault of ['debug_traceCall', 'debug_traceTransaction', 'drop-child']) {
      primary.faults.add(fault);
      const r = await request('ready');
      assert.equal(r.ready, false, fault);
      assert.deepEqual(r.probes, {
        historical_call: true,
        trace_call: fault === 'debug_traceTransaction',
        trace_transaction: fault !== 'debug_traceTransaction',
      });
      assert.equal(r.capabilities.read, true);
      assert.equal(r.capabilities.analysis, false);
      assert.equal((await request('call', input)).return_data, profile.output);
      const sim = await request('simulate', input);
      assert.equal(sim.httpStatus === 200, r.probes.trace_call);
      if (fault === 'drop-child') assert.equal(sim.code, 'incomplete_evidence');
      if (fault === 'debug_traceTransaction') assert.equal(sim.success, true);
      primary.faults.clear();
    }
    const metrics = await request('metrics');
    for (const key of ['bytes', 'calls']) {
      const main = Object.entries(metrics.rpc).reduce(
        (sum, [name, n]) => sum + (name.startsWith('control:') ? 0 : n[key]),
        0,
      );
      const other = Object.entries(metrics.rpc).reduce(
        (sum, [name, n]) => sum + (name.startsWith('control:') ? n[key] : 0),
        0,
      );
      assert.equal(primary.counters[key], main + metrics.index_worker.primary[key]);
      assert.equal(control.counters[key], other + metrics.index_worker.control[key]);
      assert.equal(metrics.rpc_total[key], primary.counters[key] + control.counters[key]);
    }
    assert.equal(metrics.rpc.debug_traceCall.errors, 2);
    assert.equal(metrics.rpc.debug_traceTransaction.errors, 1);
    assert.equal((await request('compile', {})).code, 'compiler_disabled');
    assert.equal((await request('prepare', { ...input, from: from.address, kind: 'write' })).httpStatus, 400);
    // A lagging head still agrees on the confirmed block. It must not be used
    // as an independent confirmation of the higher chain's reported height.
    assert.equal(await control.rpc('evm_revert', [synchronized]), true);
    assert.equal((await request('ready')).reason, 'provider_disagreement');
    await mine(control.rpc, 180);
    assert.equal((await request('ready')).ready, true);
    const snapshot = await control.rpc('evm_snapshot');
    await mine(primary.rpc, 240);
    await mine(primary.rpc, 300);
    await mine(control.rpc, 241);
    await mine(control.rpc, 300);
    assert.notEqual((await header(primary.rpc, 4)).hash, (await header(control.rpc, 4)).hash);
    const fork = await request('ready');
    assert.equal(fork.ready, false);
    assert.equal(fork.reason, 'provider_disagreement');
    assert.equal((await request('call', input)).code, 'provider_disagreement');
    await control.rpc('evm_revert', [snapshot]);
    await mine(control.rpc, 240);
    await mine(control.rpc, 300);
    control.faults.add('*');
    const unavailable = await request('ready');
    assert.equal(unavailable.ready, false);
    assert.equal(unavailable.reason, 'reference_unavailable');
    control.faults.clear();
    assert.equal((await request('ready')).ready, true);
    // Both nodes agree on headers, gas and final output, yet the control
    // response reports a different value for the same intermediate write.
    const secondTx = await from.signTransaction({
      to,
      chainId,
      type: 2,
      nonce: 1,
      gasLimit: 100000,
      maxFeePerGas: 10000000000n,
      maxPriorityFeePerGas: 1000000000n,
    });
    for (const { rpc } of services) {
      await at(rpc, 360);
      await rpc('eth_sendRawTransaction', [secondTx]);
      await mine(rpc, 420);
    }
    assert.equal((await header(primary.rpc, 6)).hash, (await header(control.rpc, 6)).hash);
    control.faults.add('different-write');
    const inconsistent = await request('ready');
    assert.equal(inconsistent.ready, false);
    assert.deepEqual(inconsistent.probes, {
      historical_call: true,
      trace_call: false,
      trace_transaction: false,
    });
    assert.equal((await request('simulate', input)).code, 'incomplete_evidence');
    const indexBody = { chain_id: chainId };
    const gap = await request('index', indexBody);
    assert.equal(gap.complete, false);
    assert.equal(gap.error, 'incomplete_evidence');
    assert.equal(gap.evidence_source, 'compared');
    assert.ok(Number.isInteger(gap.oldest_gap_seconds));
    assert.deepEqual(gap.verified_through, { headers: 6, receipts: 6, frames: 5, accesses: 5 });
    control.faults.clear();
    const repaired = await request('index', indexBody);
    assert.equal(repaired.complete, true);
    assert.equal(repaired.oldest_gap_seconds, null);
    assert.equal((await request('simulate', input)).evidence_source, 'compared');
    let exhausted;
    for (let i = 0; i < 17 && !exhausted; ++i) exhausted = (await request('health')).httpStatus === 429;
    assert.ok(exhausted);
    assert.equal((await request('ready')).ready, true);
    const report = await request('metrics');
    assert.equal(report.httpStatus, 200);
    assert.equal(report.status[429], 1);
    assert.ok(report.operations.denied.errors > 0);
    assert.ok(report.rpc['control:eth_chainId'].errors > 0);
  },
);
