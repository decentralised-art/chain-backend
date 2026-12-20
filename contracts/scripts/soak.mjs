// Standalone timed acceptance run. Always creates a private node and a new database.
import { strict as assert } from 'node:assert';
import { once } from 'node:events';
import { randomBytes } from 'node:crypto';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { Wallet, toQuantity } from 'ethers';
import { nodeHTTP, chainId } from '../test/node.mjs';
import { rpcFor } from '../src/rpc.mjs';
import { serverFor } from '../src/server.mjs';

const seconds = Number(process.argv[2] ?? 30);
assert.ok(Number.isInteger(seconds) && seconds >= 1 && seconds <= 259200);
const dir = mkdtempSync(join(tmpdir(), 'dcn-soak-'));
const node = await nodeHTTP(),
  key = randomBytes(32).toString('hex');
let api;
try {
  const owner = Wallet.createRandom(),
    to = Wallet.createRandom().address;
  await node.rpc('hardhat_setBalance', [owner.address, toQuantity(10n ** 22n)]);
  await node.rpc('hardhat_setCode', [to, '0x4360005500']);
  api = await serverFor({
    chainId,
    rpcURL: node.url,
    rpc: rpcFor(node.url),
    key,
    interval: 0,
    compiler: 'off',
    relay: false,
    dbPath: join(dir, 'store.sqlite'),
    rpm: 10000,
    units: 100000,
  });
  api.server.listen(0, '127.0.0.1');
  await once(api.server, 'listening');
  const base = 'http://127.0.0.1:' + api.server.address().port + '/chain/contracts/';
  const latencies = [];
  let requests = 0;
  async function get(path, body) {
    const start = performance.now();
    const res = await fetch(base + path, {
      method: body ? 'POST' : 'GET',
      redirect: 'error',
      headers: {
        'X-DCN-Contracts-Key': key,
        'Content-Type': 'application/json',
      },
      body: body ? JSON.stringify(body) : undefined,
      signal: AbortSignal.timeout(30000),
    });
    assert.equal(res.status, 200);
    const data = await res.json();
    if (latencies.length === 10000) latencies.length = 0;
    latencies.push(performance.now() - start);
    requests++;
    return data;
  }
  const start = performance.now();
  let nonce = 0;
  do {
    const tx = await owner.signTransaction({
      to,
      nonce: nonce++,
      chainId,
      type: 2,
      gasLimit: 80000,
      maxFeePerGas: 10000000000n,
      maxPriorityFeePerGas: 1000000000n,
    });
    const txHash = await node.rpc('eth_sendRawTransaction', [tx]);
    const [page] = await Promise.all([
      get('index', { chain_id: chainId }),
      get('health'),
      get('deployments?chain_id=31337'),
      get('index?chain_id=31337'),
      get('watch?chain_id=31337'),
    ]);
    assert.ok(page.complete && page.gap_count === 0 && page.transactions === nonce);
    const execution = await get('execution?chain_id=31337&tx_hash=' + txHash);
    assert.ok(execution.success);
    if (nonce % 50 === 0) assert.ok((await get('ready')).ready);
    await sleep(200);
  } while (performance.now() - start < seconds * 1000);
  assert.ok((await get('ready')).ready);
  const metrics = await get('metrics');
  latencies.sort((a, b) => a - b);
  const p = (n) =>
    Number(latencies[Math.min(latencies.length - 1, Math.floor(latencies.length * n))].toFixed(2));
  console.log(
    JSON.stringify({
      profile: 'Hardhat 31337 loopback',
      elapsed_s: Math.round((performance.now() - start) / 1000),
      requests,
      transactions: nonce,
      gaps: 0,
      errors: metrics.errors,
      index_worker: metrics.index_worker,
      db_bytes: metrics.disk.db_bytes,
      latency_ms: { window: latencies.length, p50: p(0.5), p95: p(0.95), p99: p(0.99) },
    })
  );
} finally {
  await api?.close();
  await node.close();
  rmSync(dir, { recursive: true, force: true });
}
