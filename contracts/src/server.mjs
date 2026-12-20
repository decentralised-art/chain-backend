import http from 'node:http';
import { timingSafeEqual } from 'node:crypto';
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

function get(svc, history, path, params) {
  const q = Object.fromEntries(params);
  check(Object.keys(q).length === params.size, 'Duplicate query parameter');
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
    fields(q, ['chain_id', 'tx_hash']);
    return history.execution(q.tx_hash);
  }
  const observed = path.match(/^\/observations\/([^/]+)$/);
  if (observed) {
    fields(q, ['chain_id', 'direction', 'kind', 'from_block', 'to_block', 'limit', 'offset', 'strict']);
    check([undefined, 'true', 'false'].includes(q.strict), 'Invalid strict flag');
    return history.observations(observed[1], {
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
    fields(q, ['chain_id', 'q', 'limit', 'offset']);
    return svc.list({ q: q.q, limit: numeric(q.limit, 'limit'), offset: numeric(q.offset, 'offset') });
  }
  const route = path.match(/^\/(deployments|dependencies)\/([^/]+)$/);
  if (!route) throw problem(404, 'not_found', 'Unknown route');
  if (route[1] === 'deployments') {
    fields(q, ['chain_id']);
    return svc.deployment(route[2]);
  }
  fields(q, ['chain_id', 'direction', 'at_block', 'history', 'depth']);
  check([undefined, 'true', 'false'].includes(q.history), 'Invalid history flag');
  return svc.graph.query(route[2], {
    direction: q.direction,
    history: q.history === 'true',
    at_block: numeric(q.at_block, 'at_block'),
    depth: numeric(q.depth, 'depth'),
  });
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
    },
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
  dbPath = ':memory:',
  confirmations = 0,
  maxGas = 30000000,
  ttl = 900,
  interval = 5000,
  ptURL,
  clock = Date.now,
  rpm = 300,
  indexFrom = 0,
}) {
  if (!key || key.length < 24 || !/^[!-~]+$/.test(key))
    throw Error('Set a dedicated contracts key (24+ ASCII characters)');
  const secret = Buffer.from(key);
  const pt = ptURL ? localURL(ptURL, 'PT URL') : null;
  if (pt && pt.pathname !== '/') throw Error('PT URL requires a bare loopback origin');
  const genesisHash = chainId === 31337 ? (await header(rpc, 0)).hash : undefined;
  const svc = new Contracts({ rpc, dbPath, chainId, confirmations, maxGas, ttl, genesisHash });
  let history;
  try {
    await svc.verifyChain();
    history = new ExecutionIndex(svc, indexFrom);
    if (genesisHash) await history.status();
    await svc.sync();
  } catch (error) {
    svc.close();
    throw error;
  }
  let active = 0,
    compiling = false,
    remaining = rpm,
    start = clock(),
    running,
    closed = false;
  async function route(req, res) {
    if (!prefix.test(req.url)) return toPT(req, res, pt);
    const supplied = Buffer.from(req.headers['x-dcn-contracts-key'] ?? '');
    if (supplied.length !== secret.length || !timingSafeEqual(secret, supplied))
      throw problem(401, 'unauthorized', 'Contracts API key required');
    if (clock() - start >= 60000) {
      remaining = rpm;
      start = clock();
    }
    if (remaining <= 0 || active >= 16) throw problem(429, 'busy', 'Request budget exceeded');
    remaining--;
    const url = new URL(req.url, 'http://127.0.0.1');
    const path = url.pathname.replace(prefix, '');
    if (req.method === 'GET') {
      active++;
      try {
        return reply(res, 200, await get(svc, history, path, url.searchParams));
      } finally {
        active--;
      }
    }
    if (req.method !== 'POST') throw problem(405, 'bad_method', 'Unsupported method');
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
      if (path === '/compile') {
        if (compiling) throw problem(429, 'compiler_busy', 'Compiler busy');
        compiling = true;
        try {
          result = await compile(body);
        } finally {
          compiling = false;
        }
      } else if (path === '/index') {
        result = await history.advance(body);
        await svc.sync();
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
            : { code: 'internal_error', message: 'Contracts request failed' },
        );
    });
  });
  let scanning;
  function tick() {
    if (closed) return;
    if (!running)
      running = svc
        .sync()
        .catch(() => {
          console.warn('Contracts watcher could not read the configured chain');
        })
        .finally(() => {
          running = undefined;
        });
    if (chainId === 31337 && !scanning)
      scanning = history
        .advance({ chain_id: chainId })
        .catch(() => {
          console.warn('Execution index could not synchronize. Check /index and the local node.');
        })
        .finally(() => {
          scanning = undefined;
        });
  }
  const timer = interval ? setInterval(tick, interval) : undefined;
  timer?.unref();
  if (timer) tick();
  return {
    server,
    svc,
    history,
    async close() {
      closed = true;
      clearInterval(timer);
      await new Promise((resolve) => server.close(resolve));
      await Promise.all([running, scanning]);
      while (active) await new Promise((resolve) => setTimeout(resolve, 10));
      svc.close();
    },
  };
}

async function start(env) {
  const key = env.DCN_CONTRACTS_API_KEY;
  const chainId = integer(Number(env.DCN_CONTRACTS_CHAIN_ID), 'chain id', 1);
  const rpc = rpcFor(env.DCN_CONTRACTS_RPC);
  const port = integer(Number(env.DCN_CONTRACTS_PORT ?? 18787), 'port', 1, 65535);
  const interval = integer(Number(env.DCN_CONTRACTS_POLL_MS ?? 5000), 'poll interval', 200, 3600000);
  const confirmations = integer(Number(env.DCN_CONTRACTS_CONFIRMATIONS ?? 0), 'confirmation depth', 0, 10000);
  const root = resolve(env.DCN_CONTRACTS_DIR || 'data');
  mkdirSync(root, { recursive: true, mode: 0o700 });
  const app = await serverFor({
    key,
    rpc,
    chainId,
    interval,
    confirmations,
    dbPath: resolve(root, 'contracts.sqlite'),
    indexFrom: numeric(env.DCN_CONTRACTS_INDEX_FROM, 'first indexed block'),
    ptURL: env.DCN_PT_LOCAL_URL,
  });
  app.server.listen(port, '127.0.0.1', () =>
    console.log('Local DCN contracts API on port ' + port + ' chain ' + chainId),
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
