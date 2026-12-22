import http from 'node:http';
import { DatabaseSync } from 'node:sqlite';
import { recoverySnapshot, attachRecovery, reconcileRestore } from './recovery.mjs';
import { searchCatalogue } from './catalogue.mjs';
import { accessPolicy, queueStats, telemetry, checkProfile, readiness, relayAllowed } from './operations.mjs';
import { projectOptions, reserveWallets, pinInventory } from './projects.mjs';
import { acquireWriter } from './storage.mjs';
import { pathToFileURL } from 'node:url';
import { resolve } from 'node:path';
import { mkdirSync } from 'node:fs';
import { compile, compilers } from './compile.mjs';
import { check, decimalJSON, fields, integer, problem } from './input.mjs';
import { boundedBody, header, localURL, rpcFor } from './rpc.mjs';
import { Contracts } from './contracts.mjs';
import { ExecutionIndex, simulate, assertProfile } from './history.mjs';
import { discover } from './discover.mjs';

const MAX_BODY = 2 * 1024 * 1024;
const prefix = /^\/(?:chain\/)?contracts(?=\/|$)/;
const postRoutes = new Set([
  '/compile',
  '/watch',
  '/status',
  '/prepare',
  '/send',
  '/confirm',
  '/call',
  '/follow',
  '/simulate',
  '/discover',
  '/index',
]);

function reply(res, status, value) {
  res.writeHead(status, {
    'content-type': 'application/json; charset=utf-8',
    'cache-control': 'no-store',
    'x-content-type-options': 'nosniff',
  });
  res.end(JSON.stringify(value, decimalJSON));
}

function numeric(s, name) {
  if (s === undefined) return undefined;
  check(/^(0|[1-9][0-9]*)$/.test(s), 'Invalid ' + name);
  return integer(Number(s), name);
}

async function get(svc, history, path, params, ops) {
  const q = Object.fromEntries(params);
  check(Object.keys(q).length === params.size, 'Duplicate query parameter');
  if (path === '/metrics' || path === '/ready') {
    fields(q, []);
    return path === '/metrics'
      ? { ...ops.metrics.snapshot(), queue: { ...queueStats(svc), ...ops.busy() } }
      : ops.ready();
  }
  if (path === '/health') {
    fields(q, []);
    return { status: 'ok', chain_id: svc.chainId, compilers };
  }
  svc.assertChain(numeric(q.chain_id, 'chain_id'));
  if (path === '/index') {
    fields(q, ['chain_id']);
    return history.status();
  }
  if (path === '/execution') {
    fields(q, ['chain_id', 'tx_hash', 'receipt_only']);
    check([undefined, 'true', 'false'].includes(q.receipt_only), 'Invalid receipt_only flag');
    return history.execution(q.tx_hash, { receipt_only: q.receipt_only === 'true' });
  }
  if (path === '/creations') {
    fields(q, [
      'chain_id',
      'address',
      'creator',
      'selector',
      'selector_scope',
      'used',
      'strict',
      'cursor',
      'limit',
    ]);
    check([undefined, 'true', 'false'].includes(q.strict), 'Invalid strict flag');
    check([undefined, 'true', 'false'].includes(q.used), 'Invalid used flag');
    const page = await history.creations({
      selector_scope: q.selector_scope,
      used: q.used === undefined ? undefined : q.used === 'true',
      address: q.address,
      creator: q.creator,
      selector: q.selector,
      cursor: q.cursor,
      strict: q.strict === 'true',
      limit: numeric(q.limit, 'limit'),
    });
    for (const entry of page.items) {
      entry.source = 'execution_index';
      const metadata = ops.description?.get(entry.address, entry.block_number, entry.block_hash);
      if (metadata) entry.metadata = { source: 'operator_declared', ...metadata };
    }
    return page;
  }
  const observed = path.match(/^\/observations\/([^/]+)$/);
  if (observed) {
    fields(q, [
      'chain_id',
      'direction',
      'kind',
      'from_block',
      'to_block',
      'limit',
      'offset',
      'strict',
      'cursor',
    ]);
    check([undefined, 'true', 'false'].includes(q.strict), 'Invalid strict flag');
    return history.observations(observed[1], {
      cursor: q.cursor,
      direction: q.direction,
      kind: q.kind,
      from_block: numeric(q.from_block, 'from_block'),
      to_block: numeric(q.to_block, 'to_block'),
      limit: numeric(q.limit, 'limit'),
      offset: numeric(q.offset, 'offset'),
      strict: q.strict === 'true',
    });
  }
  if (path === '/watch') {
    fields(q, ['chain_id', 'address']);
    return svc.graph.status(q.address);
  }
  if (path === '/deployments') {
    fields(q, ['chain_id', 'q', 'limit', 'offset', 'q_method', 'q_abi', 'q_status', 'q_used']);
    const page = await searchCatalogue(
      svc,
      {
        q: q.q,
        limit: numeric(q.limit, 'limit'),
        offset: numeric(q.offset, 'offset'),
        q_method: q.q_method,
        q_abi: q.q_abi,
        q_status: q.q_status,
        q_used: q.q_used,
      },
      history,
      true
    );
    return page;
  }
  const route = path.match(/^\/(deployments|dependencies)\/([^/]+)$/);
  if (!route) throw problem(404, 'not_found', 'Unknown route');
  if (route[1] === 'deployments') {
    fields(q, ['chain_id']);
    const catalogue_anchor = await svc.assertCatalogue();
    return { ...svc.deployment(route[2]), catalogue_anchor };
  }
  fields(q, ['chain_id', 'direction', 'at_block', 'history', 'depth', 'limit', 'cursor', 'strict']);
  check([undefined, 'true', 'false'].includes(q.strict), 'Invalid strict flag');
  check([undefined, 'true', 'false'].includes(q.history), 'Invalid history flag');
  await ops.graphInit;
  return svc.graph.snapshot(
    route[2],
    {
      cursor: q.cursor,
      limit: numeric(q.limit, 'limit'),
      strict: q.strict === 'true',
      direction: q.direction,
      history: q.history === 'true',
      at_block: numeric(q.at_block, 'at_block'),
      depth: numeric(q.depth, 'depth'),
    },
    await svc.tip()
  );
}

// Optional local gateway. Keep the existing chain handler and its auth headers intact.
function toPT(req, res, pt) {
  if (!pt || !req.url.startsWith('/chain/') || req.url.includes('\\')) {
    return reply(res, 404, { code: 'not_found', message: 'Unknown path' });
  }
  const headers = { ...req.headers };
  for (const key of [
    'connection',
    'proxy-authorization',
    'proxy-connection',
    'x-dcn-contracts-key',
    'x-dcn-project',
    'upgrade',
    'keep-alive',
    'transfer-encoding',
  ])
    delete headers[key];
  const target = http.request(
    pt,
    { path: req.url.slice('/chain'.length), method: req.method, headers, agent: false },
    (upstream) => {
      res.writeHead(upstream.statusCode, upstream.headers);
      upstream.on('error', () => res.destroy());
      upstream.pipe(res);
    }
  );
  res.on('close', () => target.destroy());
  target.on('error', () => {
    if (!res.headersSent && !res.destroyed)
      reply(res, 502, { code: 'pt_unavailable', message: 'Local PT server unavailable' });
    else res.destroy();
  });
  req.pipe(target);
}

export async function serverFor({
  key,
  rpc,
  chainId,
  reference,
  referenceURL,
  rpcURL,
  dbPath = ':memory:',
  confirmations = 0,
  maxGas = 30000000,
  ttl = 900,
  interval = 5000,
  ptURL,
  clock = Date.now,
  rpm = 300,
  indexFrom = 0,
  project = 'local',
  credentials,
  allowedSenders,
  profile,
  units = 3000,
  maxLag = 16,
  relay = chainId === 31337,
  stopFile,
  compiler = chainId === 31337 ? 'local' : 'off',
  compilerImage,
  journalDir,
  recoveryAck,
  recoveryReadOnly = false,
  ptSenders = [],
  metadataPath,
}) {
  if (recoveryReadOnly) {
    if (relay !== false) throw Error('Read-only recovery requires disabled relay');
    compiler = 'off';
    interval = 0;
    ptURL = undefined;
    metadataPath = undefined;
    allowedSenders = [];
  }
  if (
    !['off', 'local', 'container'].includes(compiler) ||
    (compiler === 'container' && !/^sha256:[0-9a-f]{64}$/.test(compilerImage))
  )
    throw Error('Invalid compiler configuration');
  check(/^[A-Za-z0-9_-]{1,48}$/.test(project), 'Invalid project');
  const authorize = accessPolicy(key, credentials, clock, rpm, units);
  const metrics = telemetry(project, rpc, dbPath);
  rpc = metrics.rpc;
  if (referenceURL) {
    const endpoint = localURL(referenceURL, 'Control RPC URL');
    if (rpcURL && endpoint.href === localURL(rpcURL, 'RPC URL').href)
      throw Error('Control node requires a distinct RPC');
    reference = rpcFor(referenceURL);
  }
  if (reference) reference = metrics.control(reference);
  const pt = ptURL ? localURL(ptURL, 'PT URL') : null;
  if (pt && pt.pathname !== '/') throw Error('PT URL requires a bare loopback origin');
  const genesisHash = profile?.genesis ?? (chainId === 31337 ? (await header(rpc, 0)).hash : undefined);
  if (chainId !== 31337 && (!profile || !allowedSenders?.length) && relay)
    throw Error('A pinned profile and dedicated EVM sender are required');
  if (compiler === 'local' && chainId !== 31337)
    throw Error('Host compilation is restricted to local development');
  if (compiler === 'container')
    for (const version of compilers)
      await compile(
        {
          compiler: version,
          sources: { 'Probe.sol': 'pragma solidity ^0.8.0; contract Probe{}' },
          entry: 'Probe.sol',
          contract: 'Probe',
        },
        { image: compilerImage }
      );
  const releases = [];
  const release = () => {
    while (releases.length) releases.pop()();
  };
  let history, svc, worker, description;
  try {
    if (recoveryReadOnly) {
      const copy = recoverySnapshot({ dbPath, project, chainId, genesisHash, relay });
      dbPath = copy.dbPath;
      releases.push(copy.release);
    } else {
      releases.push(acquireWriter(dbPath));
      if (pt || !journalDir) releases.push(reserveWallets(chainId, ptSenders));
    }
    if (metadataPath) {
      const db = new DatabaseSync(metadataPath, { readOnly: true });
      releases.push(() => db.close());
      db.exec('PRAGMA trusted_schema=OFF');
      check(
        db.prepare('SELECT 1 FROM metadata_scope WHERE project=? AND chain_id=?').get(project, chainId),
        'Wrong metadata scope'
      );
      description = db.prepare(
        "SELECT revision,version,digest,json_extract(detail,'$.description') description FROM declarations WHERE address=? AND block_number=? AND block_hash=? ORDER BY revision DESC LIMIT 1"
      );
    }
    svc = new Contracts({
      rpc,
      reference,
      dbPath,
      chainId,
      confirmations,
      maxGas,
      ttl,
      genesisHash,
      allowedSenders,
    });
    svc.db.exec(
      'CREATE TABLE IF NOT EXISTS evm_project(id INTEGER PRIMARY KEY CHECK(id=1),project TEXT,chain INTEGER)'
    );
    svc.db.prepare('INSERT OR IGNORE INTO evm_project VALUES(1,?,?)').run(project, chainId);
    const owner = svc.db.prepare('SELECT * FROM evm_project').get();
    if (owner.project !== project || owner.chain !== chainId) throw Error('Project or chain mismatch');
    svc.project = project;
    if (!recoveryReadOnly) releases.push(attachRecovery(svc, dbPath, project, journalDir));
    svc.profileEnabled = (await checkProfile(svc, profile)).analysis;
    await svc.verifyChain();
    history = new ExecutionIndex(svc, indexFrom);
    if (svc.profileEnabled) await history.status();
    if (recoveryReadOnly) {
      svc.recoveryBlocked = true;
      svc.db.exec('PRAGMA query_only=ON');
    } else if (!interval || svc.recoveryBlocked) await svc.sync();
    if (!recoveryReadOnly)
      await reconcileRestore(svc, history, project, allowedSenders ?? [], ptSenders, recoveryAck);
    if (!recoveryReadOnly && svc.profileEnabled && rpcURL && dbPath !== ':memory:') {
      if (reference && !referenceURL)
        throw Error('Use an independent control RPC URL with a durable index worker');
      const { indexWorker } = await import('./index-worker.mjs');
      worker = indexWorker({
        rpcURL,
        referenceURL,
        dbPath,
        chainId,
        genesisHash,
        confirmations,
        indexFrom,
        onStats: metrics.workerStats,
      });
    }
  } catch (error) {
    svc?.close();
    release();
    throw error;
  }
  const writer = worker ?? history;
  let active = 0,
    compiling = false,
    running,
    graphJob,
    closed = false;
  const ops = {
    metrics,
    description,
    busy: () => ({
      ...worker?.queue(),
      active,
      compiling,
      ledger_running: !!running,
      graph_running: !!graphJob,
      history_running: !!scanning,
    }),
    ready: () =>
      readiness(svc, history, profile, {
        metrics,
        compile: compiler !== 'off',
        relay: relayAllowed(relay, stopFile),
        maxLag,
      }).then((report) => ({ ...report, queue: { ...report.queue, ...ops.busy() } })),
  };
  async function route(req, res) {
    if (closed) throw problem(503, 'stopping', 'Service stopping');
    if (!prefix.test(req.url)) return toPT(req, res, pt);
    const url = new URL(req.url, 'http://127.0.0.1');
    const path = url.pathname.replace(prefix, '');
    let grant;
    try {
      grant = authorize(req, path, active);
      if (req.headers['x-dcn-project'] !== undefined && req.headers['x-dcn-project'] !== project)
        throw problem(403, 'project_mismatch', 'Project does not match local inventory');
    } catch (error) {
      return metrics.request(res, 'denied', 0, () => {
        throw error;
      });
    }
    const endpoint = path.split('/')[1];
    const label =
      postRoutes.has('/' + endpoint) ||
      [
        'health',
        'ready',
        'index',
        'execution',
        'observations',
        'creations',
        'dependencies',
        'deployments',
        'metrics',
      ].includes(endpoint)
        ? endpoint
        : 'other';
    return metrics.request(res, (req.method === 'POST' ? 'POST ' : 'GET ') + label, grant.cost, () =>
      dispatch(req, res, path, url)
    );
  }
  async function dispatch(req, res, path, url) {
    if (req.method === 'GET') {
      active++;
      try {
        return reply(res, 200, await get(svc, history, path, url.searchParams, ops));
      } finally {
        active--;
      }
    }
    if (req.method !== 'POST') throw problem(405, 'bad_method', 'Unsupported method');
    if (recoveryReadOnly && !['/status', '/call', '/discover', '/simulate'].includes(path))
      throw problem(503, 'recovery_read_only', 'Read-only snapshot. Writes are unavailable.');
    if (!postRoutes.has(path)) throw problem(404, 'not_found', 'Unknown route');
    check(!url.search, 'Unexpected query parameters');
    if (!/^application\/json(?:\s*;|$)/i.test(req.headers['content-type'] ?? ''))
      throw problem(415, 'bad_media_type', 'Expected application/json');
    if (Number(req.headers['content-length']) > MAX_BODY)
      throw problem(413, 'too_large', 'Body exceeds 2 MiB');
    active++;
    try {
      const raw = await boundedBody(req.iterator({ destroyOnReturn: false }), MAX_BODY, 413);
      let body;
      try {
        body = JSON.parse(raw);
      } catch {
        throw problem(400, 'bad_json', 'Malformed JSON');
      }
      check(body && typeof body === 'object' && !Array.isArray(body), 'Expected object');
      let result;
      if (path === '/prepare' && chainId !== 31337)
        check(typeof body.idempotency_key === 'string', 'idempotency_key required');
      if ((path === '/prepare' || path === '/send') && !relayAllowed(relay, stopFile))
        throw problem(503, 'relay_disabled', 'Submission temporarily disabled');
      if (path === '/status' && body.preflight !== undefined) {
        const { preflight, ...query } = body;
        check(preflight === true, 'preflight must be true');
        if (!relayAllowed(relay, stopFile)) throw problem(503, 'relay_disabled', 'Relay disabled');
        result = await svc.preflight(query);
      } else if (path === '/watch') {
        fields(body, [
          'chain_id',
          'address',
          'role',
          'action',
          'expected_hash',
          'expected_version',
          'abi',
          'dependency',
          'from_block',
        ]);
        svc.assertChain(body.chain_id);
        result = await svc.graph.change(body, await svc.tip());
      } else if (path === '/compile') {
        if (compiler === 'off') throw problem(403, 'compiler_disabled', 'Use locally compiled bytecode');
        if (compiling) throw problem(429, 'compiler_busy', 'Compiler busy');
        compiling = true;
        try {
          const controller = new AbortController();
          res.once('close', () => controller.abort());
          result = await compile(body, {
            signal: controller.signal,
            ...(compiler === 'container' ? { image: compilerImage } : {}),
          });
          svc.rememberCompilation(result);
        } finally {
          compiling = false;
        }
      } else if (path === '/index') {
        result = await writer.advance(body);
        await svc.syncLedger();
      } else if (path === '/simulate') {
        result = await simulate(svc, body);
      } else if (path === '/discover') {
        assertProfile(svc);
        result = await discover(svc, body);
      } else {
        result = await svc[path.slice(1)](body);
      }
      reply(res, 200, result);
    } finally {
      active--;
    }
  }
  const server = http.createServer({ requestTimeout: 30000, headersTimeout: 12000 }, (req, res) => {
    route(req, res).catch((err) => {
      req.resume();
      const known = Number.isInteger(err.status) && err.status >= 400 && err.status <= 599;
      if (!res.headersSent)
        reply(
          res,
          known ? err.status : 500,
          known
            ? { code: err.code, message: err.message }
            : { code: 'internal_error', message: 'Contracts request failed' }
        );
    });
  });
  let scanning;
  function tick() {
    if (closed) return;
    if (!running)
      running = metrics
        .job('ledger', () => svc.syncLedger())
        .catch(() => {
          console.warn('Contracts watcher could not read the configured chain');
        })
        .finally(() => {
          running = undefined;
        });
    if (!graphJob)
      graphJob = metrics
        .job('graph', async () => svc.graph.sync(await svc.tip()))
        .catch(() => {
          console.warn('Graph synchronization failed');
        })
        .finally(() => {
          graphJob = undefined;
        });
    if (svc.profileEnabled && !scanning)
      scanning = metrics
        .job('history', () => writer.advance({ chain_id: chainId }))
        .catch(() => {
          console.warn('Execution index could not synchronize. Check /index and the local node.');
        })
        .finally(() => {
          scanning = undefined;
        });
  }
  const timer = interval ? setInterval(tick, interval) : undefined;
  timer?.unref();
  if (timer) {
    tick();
    ops.graphInit = graphJob;
  }
  return {
    server,
    svc,
    history,
    async close() {
      closed = true;
      clearInterval(timer);
      const stopped = new Promise((resolve) => server.close(resolve));
      const drained = worker?.close();
      await stopped;
      await Promise.all([running, graphJob, scanning]);
      while (active) await new Promise((resolve) => setTimeout(resolve, 10));
      try {
        await drained;
      } finally {
        svc.close();
        release();
      }
    },
  };
}

async function start(env) {
  const key = env.DCN_CONTRACTS_API_KEY;
  const chainId = integer(Number(env.DCN_CONTRACTS_CHAIN_ID), 'chain id', 1);
  const rpc = rpcFor(env.DCN_CONTRACTS_RPC);
  const opts = projectOptions(env, chainId);
  const port = integer(Number(opts.port ?? env.DCN_CONTRACTS_PORT ?? 18787), 'port', 1, 65535);
  const interval = integer(Number(env.DCN_CONTRACTS_POLL_MS ?? 5000), 'poll interval', 200, 3600000);
  const confirmations = integer(Number(env.DCN_CONTRACTS_CONFIRMATIONS ?? 0), 'confirmation depth', 0, 10000);
  const root = resolve(env.DCN_CONTRACTS_DIR || 'data', env.DCN_PROJECTS ? opts.project : '.');
  if (
    chainId !== 31337 &&
    (!env.DCN_TRACE_PROFILE || !env.DCN_PROJECTS || !env.DCN_REFERENCE_RPC || confirmations === 0)
  )
    throw Error(
      'A control RPC, pinned trace profile, project inventory and confirmation depth are required for non-development chains'
    );
  if (![undefined, '1'].includes(env.DCN_RECOVERY_READ_ONLY))
    throw Error('Use DCN_RECOVERY_READ_ONLY=1 or unset');
  const recoveryReadOnly = env.DCN_RECOVERY_READ_ONLY === '1';
  if (!recoveryReadOnly) mkdirSync(root, { recursive: true, mode: 0o700 });
  if (!recoveryReadOnly && opts.assignment)
    pinInventory(resolve(env.DCN_CONTRACTS_DIR || 'data'), chainId, opts.assignment);
  const app = await serverFor({
    recoveryReadOnly,
    key,
    rpc,
    chainId,
    rpcURL: env.DCN_CONTRACTS_RPC,
    referenceURL: env.DCN_REFERENCE_RPC,
    interval,
    confirmations,
    dbPath: resolve(root, 'contracts.sqlite'),
    indexFrom: numeric(env.DCN_CONTRACTS_INDEX_FROM, 'first indexed block'),
    ptURL: env.DCN_PT_LOCAL_URL,
    project: opts.project,
    credentials: opts.credentials,
    allowedSenders: opts.allowedSenders,
    ptSenders: opts.ptSenders,
    journalDir: env.DCN_JOURNAL_DIR ?? resolve(root, 'journal'),
    metadataPath: env.DCN_METADATA_DB,
    recoveryAck: env.DCN_RESTORE_ACK ? JSON.parse(env.DCN_RESTORE_ACK) : undefined,
    profile: env.DCN_TRACE_PROFILE ? JSON.parse(env.DCN_TRACE_PROFILE) : undefined,
    relay: env.DCN_RELAY === 'enabled' || (chainId === 31337 && env.DCN_RELAY === undefined),
    stopFile: env.DCN_RELAY_FILE,
    compiler: env.DCN_COMPILER ?? 'off',
    compilerImage: env.DCN_COMPILER_IMAGE,
    maxLag: integer(Number(env.DCN_MAX_LAG ?? 16), 'max lag'),
    rpm: integer(Number(env.DCN_RPM ?? 300), 'requests', 1),
    units: integer(Number(env.DCN_UNITS ?? 3000), 'operation budget', 1),
  });
  app.server.listen(port, '127.0.0.1', () =>
    console.log('Local DCN contracts API on port ' + port + ' chain ' + chainId)
  );
  process.once('SIGINT', () => app.close());
  process.once('SIGTERM', () => app.close());
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  process.umask(0o077);
  start(process.env).catch((err) => {
    console.error(err.message);
    process.exitCode = 1;
  });
}
