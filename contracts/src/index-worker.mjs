import { DatabaseSync } from 'node:sqlite';
import { Worker, isMainThread, parentPort, workerData } from 'node:worker_threads';
import { ExecutionIndex } from './history.mjs';
import { check, fields, hash, integer, problem } from './input.mjs';
import { header, localURL, number, rpcFor } from './rpc.mjs';
import { checkReference } from './reference.mjs';

const workerLost = () =>
  problem(503, 'index_worker_lost', 'Index worker stopped. Retry from durable coverage.');
const closed = () => problem(503, 'index_closed', 'The index is stopping');

// One writer per project. The caller retains the project lock and owns the
// read connection. Jobs are not replayed on an ambiguous worker exit.
export function indexWorker({
  rpcURL,
  dbPath,
  chainId,
  genesisHash,
  confirmations = 0,
  indexFrom = 0,
  referenceURL,
  onStats,
}) {
  check(
    typeof dbPath === 'string' && dbPath.length > 0 && dbPath !== ':memory:',
    'A shared SQLite file is required'
  );
  const data = {
    kind: 'evm-history',
    rpcURL: localURL(rpcURL, 'RPC').href,
    dbPath,
    chainId: integer(chainId, 'chain ID', 1),
    genesisHash: genesisHash === undefined ? undefined : hash(genesisHash),
    confirmations: integer(confirmations, 'confirmations', 0, 10000),
    indexFrom: integer(indexFrom, 'index start'),
    referenceURL: referenceURL ? localURL(referenceURL, 'control RPC').href : undefined,
  };
  check(data.rpcURL !== data.referenceURL, 'Use separate control RPC');
  let thread, active, pending, stopping, finish, timer;
  function pump() {
    if (active || !pending || stopping) return;
    if (!thread) {
      const worker = new Worker(new URL(import.meta.url), {
        workerData: data,
        env: {},
        execArgv: [],
        resourceLimits: { maxOldGenerationSizeMb: 512 },
      });
      thread = worker;
      worker.on('message', ({ error, result, stats }) => {
        const job = active;
        active = undefined;
        try {
          onStats?.({ ...stats, queue_wait_ms: job.wait });
        } catch {
          /* Telemetry cannot invalidate committed blocks. */
        }
        if (error) job.reject(problem(error.status, error.code, error.message));
        else job.resolve(result);
        if (stopping) worker.postMessage(null);
        else pump();
      });
      // Exit is always delivered after an uncaught error. A new job can
      // start only after the previous writer has actually stopped.
      worker.on('error', () => {});
      worker.once('exit', () => {
        active?.reject(workerLost());
        pending?.reject(workerLost());
        thread = active = pending = undefined;
        clearTimeout(timer);
        finish?.();
      });
    }
    active = pending;
    active.wait = Math.max(0, Date.now() - active.enqueued);
    pending = undefined;
    thread.postMessage(active.body);
  }

  return {
    queue() {
      return {
        index_active: Number(!!active),
        index_waiting: Number(!!pending),
        index_wait_ms: pending ? Math.max(0, Date.now() - pending.enqueued) : 0,
        oldest_job_ms: Math.max(0, Date.now() - (active?.enqueued ?? pending?.enqueued ?? Date.now())),
      };
    },
    async advance(body) {
      if (stopping) throw closed();
      if (pending) throw problem(429, 'index_busy', 'Index worker queue is full');
      fields(body, ['chain_id', 'max_blocks', 'retry_heavy']);
      check(body.chain_id === data.chainId, 'Unexpected chain', 'wrong_network');
      if (body.max_blocks !== undefined) integer(body.max_blocks, 'max_blocks', 1, 128);
      check(body.retry_heavy === undefined || typeof body.retry_heavy === 'boolean', 'Invalid retry_heavy');
      return new Promise((resolve, reject) => {
        pending = { body: { ...body }, resolve, reject, enqueued: Date.now() };
        try {
          pump();
        } catch {
          pending = undefined;
          reject(workerLost());
        }
      });
    },
    close() {
      if (stopping) return stopping;
      stopping = new Promise((resolve) => {
        finish = resolve;
      });
      pending?.reject(closed());
      pending = undefined;
      if (!thread) finish();
      else {
        if (!active) thread.postMessage(null);
        // Keep shutdown bounded even if the RPC endpoint is unresponsive.
        timer = setTimeout(() => thread?.terminate(), 5000);
        timer.unref();
      }
      return stopping;
    },
  };
}

function run({ rpcURL, dbPath, chainId, genesisHash, confirmations, indexFrom, referenceURL }) {
  const db = new DatabaseSync(dbPath);
  db.exec('PRAGMA busy_timeout=5000; PRAGMA foreign_keys=ON');
  if (db.prepare('PRAGMA journal_mode').get().journal_mode !== 'wal') db.exec('PRAGMA journal_mode=WAL');
  const initialized =
    db.prepare("SELECT 1 FROM sqlite_schema WHERE type='table' AND name='evm_history_progress'").get() &&
    db.prepare('SELECT 1 FROM evm_history_progress WHERE chain_id=?').get(chainId) &&
    db.prepare("SELECT 1 FROM sqlite_schema WHERE type='table' AND name='evm_history_evidence'").get() &&
    db
      .prepare('SELECT 1 FROM evm_history_evidence WHERE chain_id=? AND profile=?')
      .get(chainId, referenceURL ? 2 : 1) &&
    db
      .prepare('PRAGMA table_info(evm_history_gaps)')
      .all()
      .some((column) => column.name === 'first_seen');

  let stats;
  const counters = () => ({ calls: 0, bytes: 0, errors: 0, ms: 0 });
  function observed(url, source) {
    const send = rpcFor(url);
    return async (method, params) => {
      const job = stats;
      const add = (counter, value = 1) => {
        job[counter] += value;
        job[source][counter] += value;
      };
      add('calls');
      const start = performance.now();
      try {
        return await send(method, params, (size) => {
          add('bytes', size);
        });
      } catch (error) {
        add('errors');
        throw error;
      } finally {
        add('ms', Math.ceil(performance.now() - start));
      }
    };
  }
  const rpc = observed(rpcURL, 'primary');
  const reference = referenceURL ? observed(referenceURL, 'control') : undefined;
  const service = {
    db,
    rpc,
    reference,
    chainId,
    genesisHash,
    profileEnabled: true,
    assertChain: (value) => check(value === chainId, 'Unexpected chain', 'wrong_network'),
    async tip() {
      if (number(await rpc('eth_chainId', [])) !== chainId)
        throw problem(503, 'wrong_network', 'Unexpected RPC chain');
      const genesis = (await header(rpc, 0)).hash;
      this.genesisHash ??= genesis;
      if (genesis !== this.genesisHash) throw problem(409, 'index_identity', 'RPC genesis mismatch');
      const tip = Math.max(0, number(await rpc('eth_blockNumber', [])) - confirmations);
      if (reference) await checkReference(rpc, reference, chainId, genesis, tip);
      return tip;
    },
  };
  const history = new ExecutionIndex(service, indexFrom, { initialize: !initialized });
  parentPort.on('message', async (body) => {
    if (body === null) {
      db.close();
      parentPort.close();
      return;
    }
    stats = { ...counters(), primary: counters(), control: counters() };
    try {
      const result = await history.advance(body);
      parentPort.postMessage({ result, stats });
    } catch (error) {
      const known = Number.isInteger(error.status) && typeof error.code === 'string';
      parentPort.postMessage({
        error: known
          ? {
              status: error.status,
              code: error.code,
              message: error.code === 'rpc_rejected' ? 'Node rejected index request' : error.message,
            }
          : { status: 503, code: 'index_failure', message: 'Index operation failed' },
        stats,
      });
    }
  });
}

if (!isMainThread && workerData?.kind === 'evm-history') run(workerData);
