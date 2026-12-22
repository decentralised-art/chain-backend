import { randomUUID, timingSafeEqual } from 'node:crypto';
import { AsyncLocalStorage } from 'node:async_hooks';
import { performance } from 'node:perf_hooks';
import { statfsSync, statSync, readFileSync } from 'node:fs';
import { address, bytes, check, hash, integer, problem } from './input.mjs';
import { header, number, pinned, quantity } from './rpc.mjs';
import { traceEvidence } from './history-tracing.mjs';

const scopes = ['read', 'compile', 'simulate', 'follow', 'prepare', 'send', 'confirm', 'admin'];
const costs = { compile: 20, index: 10, simulate: 4, discover: 3, follow: 5, watch: 3 };
const names = { index: 'admin', watch: 'follow', status: 'confirm', call: 'read', discover: 'read' };
const keyBytes = (k) => {
  if (typeof k !== 'string' || k.length < 24 || k.length > 256 || !/^[!-~]+$/.test(k))
    throw Error('Use dedicated 24–256 byte ASCII credentials');
  return Buffer.from(k);
};
export function accessPolicy(key, credentials, clock, rpm, units) {
  const roles = credentials ?? [{ key, scopes }];
  if (!Array.isArray(roles) || roles.length < 1 || roles.length > 32) throw Error('Invalid credentials');
  const grants = roles.map((r) => {
    if (!Array.isArray(r.scopes) || !r.scopes.every((s) => scopes.includes(s))) throw Error('Invalid grant');
    return { key: keyBytes(r.key), scopes: new Set(r.scopes) };
  });
  if (new Set(roles.map((r) => r.key)).size !== roles.length) throw Error('Duplicate credentials');
  let start = clock(),
    operators = 60,
    remaining = rpm,
    left = units;
  return (req, path, active) => {
    const supplied = Buffer.from(req.headers['x-dcn-contracts-key'] ?? '');
    const grant = grants.find((g) => supplied.length === g.key.length && timingSafeEqual(supplied, g.key));
    if (!grant) throw problem(401, 'unauthorized', 'Contracts API key required');
    const op = path.split('/')[1];
    const operator =
      req.method === 'GET' && ['/ready', '/metrics'].includes(path) && grant.scopes.has('admin');
    const scope = operator
      ? 'admin'
      : req.method === 'GET'
      ? op === 'metrics'
        ? 'admin'
        : 'read'
      : Object.hasOwn(names, op)
      ? names[op]
      : op;
    if (scopes.includes(scope) && !grant.scopes.has(scope))
      throw problem(403, 'forbidden', 'Missing project scope');
    if (clock() - start >= 60000) {
      remaining = rpm;
      operators = 60;
      left = units;
      start = clock();
    }
    if (operator) {
      if (operators <= 0 || active >= 20) throw problem(429, 'busy', 'Monitoring budget exceeded');
      operators--;
      return { op: 'admin', cost: 0 };
    }
    const cost = req.method === 'GET' ? 1 : Object.hasOwn(costs, op) ? costs[op] : 1;
    if (remaining <= 0 || active >= 16 || left < cost)
      throw problem(429, 'busy', 'Project request budget exceeded');
    remaining--;
    left -= cost;
    return { op: scopes.includes(scope) ? scope : 'other', cost };
  };
}

export function telemetry(project, rpc, dbPath) {
  const context = new AsyncLocalStorage();
  const totals = {
    project,
    started_at: Date.now(),
    requests: 0,
    errors: 0,
    units: 0,
    rpc: {},
    operations: {},
    jobs: {},
    status: {},
  };
  const bump = (table, key) => (table[key] ??= { calls: 0, errors: 0, ms: 0, max_ms: 0, bytes: 0 });
  const finish = (item, start, failed) => {
    const ms = Math.ceil(performance.now() - start);
    item.calls++;
    if (failed) item.errors++;
    item.ms += ms;
    item.max_ms = Math.max(ms, item.max_ms);
    const bins = (item.latency_ms ??= { le_50: 0, le_250: 0, le_1000: 0, le_5000: 0, gt_5000: 0 });
    bins[
      ms <= 50 ? 'le_50' : ms <= 250 ? 'le_250' : ms <= 1000 ? 'le_1000' : ms <= 5000 ? 'le_5000' : 'gt_5000'
    ]++;
  };
  const instrument =
    (invoke, prefix = '') =>
    async (method, params = []) => {
      const start = performance.now(),
        item = bump(totals.rpc, prefix + method),
        op = context.getStore();
      if (op) op.rpc_calls = (op.rpc_calls ?? 0) + 1;
      try {
        const result = await invoke(method, params, (size) => {
          item.bytes += size;
          if (op) op.bytes += size;
        });
        finish(item, start, false);
        return result;
      } catch (e) {
        finish(item, start, true);
        throw e;
      }
    };
  return {
    rpc: instrument(rpc),
    control: (fn) => instrument(fn, 'control:'),
    request(res, route, cost, fn) {
      const id = randomUUID(),
        start = performance.now(),
        item = bump(totals.operations, route);
      totals.requests++;
      totals.units += cost;
      res.setHeader('X-Request-Id', id);
      res.once('finish', () => {
        const failed = res.statusCode >= 400;
        if (failed) totals.errors++;
        totals.status[res.statusCode] = (totals.status[res.statusCode] ?? 0) + 1;
        finish(item, start, failed);
      });
      return context.run(item, fn);
    },
    job(name, fn) {
      const item = bump(totals.jobs, name),
        start = performance.now();
      item.running_since = Date.now();
      return context.run(item, async () => {
        try {
          const result = await fn();
          finish(item, start, false);
          item.last_success = Date.now();
          return result;
        } catch (e) {
          finish(item, start, true);
          item.last_error = Date.now();
          throw e;
        } finally {
          delete item.running_since;
        }
      });
    },
    workerStats({ calls, bytes, errors, ms, primary, control, queue_wait_ms = 0 }) {
      const worker = (totals.index_worker ??= { calls: 0, bytes: 0, errors: 0, ms: 0 });
      worker.calls += calls;
      worker.bytes += bytes;
      worker.errors += errors;
      worker.ms += ms;
      worker.queue_wait_ms = (worker.queue_wait_ms ?? 0) + queue_wait_ms;
      for (const [label, group] of Object.entries({ primary, control }))
        if (group) {
          const node = (worker[label] ??= { calls: 0, bytes: 0, errors: 0, ms: 0 });
          for (const k of Object.keys(node)) node[k] += group[k] ?? 0;
        }
    },
    snapshot() {
      const disk = {};
      if (dbPath !== ':memory:') {
        const fs = statfsSync(dbPath);
        disk.free_bytes = fs.bsize * fs.bavail;
        disk.db_bytes =
          statSync(dbPath).size + (statSync(dbPath + '-wal', { throwIfNoEntry: false })?.size ?? 0);
      }
      return {
        ...totals,
        disk,
        rpc_total: [...Object.values(totals.rpc), totals.index_worker].filter(Boolean).reduce(
          (a, r) => {
            for (const k in a) a[k] += r[k];
            return a;
          },
          { calls: 0, bytes: 0, ms: 0, errors: 0 }
        ),
      };
    },
  };
}

// A portable profile is enabled only after a pinned historical read and both
// trace methods have been checked against known evidence from this chain.
export async function checkProfile(svc, profile, probe, tip = undefined) {
  const { rpc } = svc;
  tip ??= await svc.tip();
  if (!profile) return { tip, analysis: svc.chainId === 31337 };
  check(
    profile.format === 'structLogs-v1' && hash(profile.genesis) === svc.genesisHash,
    'Wrong profile or genesis'
  );
  const height = integer(profile.block, 'probe block', 0, tip);
  const target = address(profile.to),
    txHash = hash(profile.tx_hash);
  const block = await header(rpc, height);
  check(block.hash === hash(profile.block_hash), 'Probe block changed');
  const call = {
    to: target,
    data: profile.data === '0x' ? '0x' : bytes(profile.data, 131072),
    gas: quantity(3000000),
  };
  const code = await pinned(rpc, 'eth_getCode', [target], block);
  check(code && code !== '0x', 'No probe code');
  const output = await pinned(rpc, 'eth_call', [call], block);
  check(output === profile.output, 'Invalid historical call');
  if (probe) probe.historical_call = true;
  try {
    const trace = await traceEvidence(rpc, svc.reference, block, { ...call, success: true }, { call });
    check(trace.steps && trace.success && trace.raw === output, 'Invalid historical call');
    if (probe) probe.trace_call = true;
  } catch (e) {
    if (!probe) throw e;
  }
  try {
    const receipt = await rpc('eth_getTransactionReceipt', [txHash]);
    check(
      receipt?.blockHash === block.hash && receipt.transactionHash === txHash && number(receipt.status) === 1,
      'Probe receipt mismatch'
    );
    const full = await rpc('eth_getBlockByNumber', [quantity(height), false]);
    check(full?.hash === block.hash, 'Probe reorg');
    const actual = await traceEvidence(
      rpc,
      svc.reference,
      { ...block, parent: full.parentHash },
      {
        txHash,
        from: receipt.from,
        to: receipt.to,
        contractAddress: receipt.contractAddress,
        success: true,
        gas: receipt.gasUsed,
      }
    );
    check(actual.steps && actual.gas === number(receipt.gasUsed), 'Probe trace mismatch');
    if (probe) probe.trace_transaction = true;
  } catch (e) {
    if (!probe) throw e;
  }
  check((await header(rpc, height)).hash === block.hash, 'Probe reorg');
  return { tip, analysis: !probe || (probe.trace_call && probe.trace_transaction) };
}

export async function readiness(svc, history, profile, { compile, relay, maxLag, metrics }) {
  const result = {
    ready: false,
    chain_id: svc.chainId,
    version: '0.4.0',
    project: metrics.snapshot().project,
    profile: profile?.format ?? (svc.chainId === 31337 ? 'hardhat-31337' : null),
    control_node: Boolean(svc.reference),
    confirmations: svc.confirmations,
    limits: {
      trace_steps: 100000,
      heavy_trace_steps: 250000,
      heavy_trace_bytes: 64 * 1024 * 1024,
      trace_bytes: 32 * 1024 * 1024,
      index_batch: 128,
      graph_page: 500,
      max_lag: maxLag,
    },
    capabilities: { read: false, compile, relay: false, analysis: false },
  };
  try {
    const tip = await svc.tip();
    result.tip = tip;
    const c = result.capabilities;
    c.read = true;
    c.relay = relay && !svc.recoveryBlocked;
    result.probes = profile ? { historical_call: false, trace_call: false, trace_transaction: false } : null;
    const { analysis } = await checkProfile(svc, profile, result.probes, tip);
    c.analysis = analysis;
    if (!analysis) result.reason = profile ? 'trace_unavailable' : 'profile_required';
    const state = await history.status();
    const watch = svc.graph.status();
    result.index = state;
    result.watch = watch;
    result.lag = state.indexed_through === null ? tip + 1 : Math.max(0, tip - state.indexed_through);
    const { disk } = metrics.snapshot();
    result.alerts = [];
    if (!analysis) result.alerts.push(result.reason);
    if (svc.recoveryBlocked) result.alerts.push('recovery_blocked');
    try {
      result.catalogue_anchor = await svc.assertCatalogue(tip);
    } catch {
      result.alerts.push('catalogue_stale');
    }
    if (
      watch.anchor &&
      (watch.anchor.number > tip || (await header(svc.rpc, watch.anchor.number)).hash !== watch.anchor.hash)
    )
      result.alerts.push('graph_stale');
    result.queue = queueStats(svc, result.lag);
    if (result.lag && result.queue.index_unchanged_seconds > 300) result.queue.stalled = true;
    if (result.queue.stalled) result.alerts.push('history_stalled');
    if (state.failed_block != null || state.gap_count || state.stale)
      result.alerts.push('history_incomplete');
    if (result.lag > maxLag) result.alerts.push('history_lag');
    if (watch.failed) result.alerts.push('watch_failed');
    const oldest = svc.db
      .prepare(
        `SELECT min(coalesce(cursor,start_block-1)) height
      FROM evm_dependency_watches w WHERE chain_id=? AND NOT EXISTS
      (SELECT 1 FROM evm_disabled_roles d WHERE d.chain_id=w.chain_id AND d.owner=w.owner AND d.role=w.role)`
      )
      .get(svc.chainId).height;
    result.watch_lag = oldest === null ? 0 : Math.max(0, tip - oldest);
    if (result.watch_lag > maxLag) result.alerts.push('watch_lag');
    if (watch.tracked && watch.tip > tip) result.alerts.push('provider_behind');
    const unknown = svc.db
      .prepare(
        `SELECT count(*) n,coalesce(max(unixepoch()-coalesce(a.started_at,o.updated_at)),0) age
      FROM evm_outcomes o LEFT JOIN evm_attempts a ON a.id=o.id AND a.ordinal=1 WHERE o.state='unknown'`
      )
      .get();
    result.unknown_submissions = unknown.n;
    result.oldest_unknown_seconds = unknown.age;
    if (unknown.age > 300) result.alerts.push('unknown_submission');
    for (const [name, job] of Object.entries(metrics.snapshot().jobs)) {
      if (job.running_since && Date.now() - job.running_since > 300000) result.alerts.push(name + '_stalled');
      if (job.last_error > (job.last_success ?? 0)) result.alerts.push(name + '_error');
    }
    if (disk.free_bytes !== undefined && disk.free_bytes < 64 * 1024 * 1024) result.alerts.push('disk_low');
    result.ready = !result.alerts.length;
  } catch (error) {
    result.reason = [
      'reference_unavailable',
      'provider_disagreement',
      'wrong_network',
      'index_identity',
    ].includes(error?.code)
      ? error.code
      : 'upstream_or_storage_unavailable';
  }
  return result;
}

const progress = new WeakMap();
export function queueStats(svc, lag) {
  const db = svc.db;
  const queue = db.prepare('SELECT count(*) n FROM evm_recovery WHERE chain_id=?').get(svc.chainId).n;
  const idx = db
    .prepare(
      'SELECT revision, (SELECT min(height) FROM evm_history_gaps g WHERE g.chain_id=p.chain_id) failed_block FROM evm_history_progress p WHERE chain_id=?'
    )
    .get(svc.chainId);
  const old = progress.get(svc);
  if (!old || old.revision !== idx?.revision || lag === 0 || (lag && old.lag === 0))
    progress.set(svc, { revision: idx?.revision, lag, at: Date.now() });
  const elapsed = Math.floor((Date.now() - progress.get(svc).at) / 1000);
  return {
    ledger_pending: queue,
    oldest_gap: idx?.failed_block ?? null,
    index_unchanged_seconds: elapsed,
    stalled: elapsed > 300 && idx?.failed_block != null,
  };
}

export function relayAllowed(enabled, stopFile) {
  if (!enabled) return false;
  if (!stopFile) return true;
  try {
    return readFileSync(stopFile, 'utf8').trim() === 'enabled';
  } catch {
    return false;
  }
}
