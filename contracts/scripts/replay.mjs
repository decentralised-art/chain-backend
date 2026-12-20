// Offline deterministic acceptance run. No provider URLs, external keys or user files.
import { mkdtempSync, rmSync, statSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { performance } from 'node:perf_hooks';
import assert from 'node:assert/strict';
import { Wallet, toQuantity } from 'ethers';
import { nodeFixture, chainId } from '../test/node.mjs';
import { ExecutionIndex } from '../src/history.mjs';
import { Contracts } from '../src/contracts.mjs';
import { snapshot } from '../src/storage.mjs';
const blocks = Number(process.argv[2] ?? 10000);
assert.ok(Number.isInteger(blocks) && blocks >= 10 && blocks <= 100000);
const dir = mkdtempSync(join(tmpdir(), 'dcn-replay-'));
const account = Wallet.createRandom(),
  target = Wallet.createRandom().address;
const raw = await nodeFixture(),
  network = { chain_id: chainId, max_blocks: 128 };
const rpc = async (method, args) => raw(method, args);
const networkHash = (await raw('eth_getBlockByNumber', ['0x0', false])).hash;
let count = 0,
  last;
await raw('hardhat_setBalance', [account.address, toQuantity(10n ** 20n)]);
await raw('hardhat_setCode', [target, '0x4360005500']); // persist the current block number
const samples = [];
try {
  for (let n = 1; n <= blocks; n++) {
    if (n % 10 === 0 || n === 1) {
      const signed = await account.signTransaction({
        to: target,
        nonce: count++,
        chainId,
        type: 2,
        gasLimit: 80000,
        maxFeePerGas: 10000000000n,
        maxPriorityFeePerGas: 1000000000n,
      });
      last = await raw('eth_sendRawTransaction', [signed]);
    } else await raw('evm_mine');
  }
  assert.equal(Number(await raw('eth_blockNumber')), blocks);
  const results = [];
  for (let pass = 0; pass < 2; pass++) {
    let dbPath = join(dir, pass + '.sqlite');
    const open = () => new Contracts({ rpc, dbPath, chainId, genesisHash: networkHash });
    let svc = open(),
      index = new ExecutionIndex(svc, 1),
      restarted = false;
    const start = performance.now();
    try {
      let status;
      for (let round = 0; round <= Math.ceil(blocks / 128); round++) {
        const before = performance.now();
        status = await index.advance(network);
        samples.push(performance.now() - before);
        assert.equal(status.error, null);
        if (status.complete) break;
        if (pass === 1 && !restarted && status.indexed_through >= Math.floor(blocks / 2)) {
          const fresh = join(dir, 'restored.sqlite');
          snapshot(dbPath, fresh);
          svc.close();
          dbPath = fresh;
          svc = open();
          index = new ExecutionIndex(svc, 1);
          restarted = true;
        }
      }
      assert.equal(status.complete, true);
      assert.equal(status.transactions, count);
      assert.equal(status.indexed_through, blocks);
      const final = await index.execution(last);
      assert.equal(BigInt(final.accesses[0].value), BigInt(final.block_number));
      const rows = svc.db
        .prepare('SELECT height,hash,parent,tx_count FROM evm_history_blocks ORDER BY height')
        .all();
      assert.equal(rows.length, blocks);
      assert.equal(rows[0].parent, networkHash);
      for (let i = 1; i < rows.length; i++) assert.equal(rows[i].parent, rows[i - 1].hash);
      const obs = await index.observations(target, { direction: 'in', strict: true });
      assert.equal(obs.total, count);
      const execution = svc.db
        .prepare('SELECT height,tx_hash,gas_used,success FROM evm_executions ORDER BY height')
        .all();
      const evidence = svc.db
        .prepare('SELECT height,step,body FROM evm_observations ORDER BY height,step,ordinal')
        .all();
      if (pass === 1) assert.deepEqual({ rows, execution, evidence }, results[0]);
      else results.push({ rows, execution, evidence });
      const ms = Math.round(performance.now() - start);
      svc.db.exec('PRAGMA wal_checkpoint(TRUNCATE)');
      console.log(
        JSON.stringify({
          profile: 'Hardhat Cancun in memory',
          pass: pass + 1,
          blocks,
          transactions: count,
          ms,
          db_bytes: statSync(dbPath).size,
          restarted,
          consistent: true,
          gaps: status.gap_count,
        })
      );
    } finally {
      svc.close();
    }
  }
  samples.sort((a, b) => a - b);
  const percentile = (q) => Math.round(samples[Math.floor(q * (samples.length - 1))]);
  console.log(
    JSON.stringify({
      batch: 128,
      unit: 'ms',
      samples: samples.length,
      p50: percentile(0.5),
      p95: percentile(0.95),
      p99: percentile(0.99),
    })
  );
} finally {
  rmSync(dir, { recursive: true, force: true });
}
