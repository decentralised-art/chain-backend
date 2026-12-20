import { AsyncLocalStorage } from 'node:async_hooks';
import { toQuantity } from 'ethers';
import { problem } from './input.mjs';

export const quantity = (n) => toQuantity(n);
export const number = (value) => {
  const n = Number(value);
  if (!/^0x[0-9a-f]+$/i.test(value) || !Number.isSafeInteger(n)) {
    throw problem(502, 'bad_rpc_data', 'Invalid integer from node');
  }
  return n;
};

export function localURL(raw, label) {
  const url = new URL(raw);
  if (
    !['127.0.0.1', '[::1]'].includes(url.hostname) ||
    url.protocol !== 'http:' ||
    url.username ||
    url.password ||
    url.search ||
    url.hash
  ) {
    throw Error(label + ' must use an HTTP loopback address without credentials');
  }
  return url;
}

// The budget is scoped to one transport request, including any metering wrapper.
// It never changes debug_traceCall or other callers sharing the same provider.
const traceBudget = new AsyncLocalStorage();
export function traceTransaction(rpc, params, { heavy, parallel }) {
  const maxMiB = heavy ? 64 : parallel ? 8 : 32;
  return traceBudget.run(maxMiB, () => rpc('debug_traceTransaction', params));
}

export async function boundedBody(stream, maxBytes, status, onBytes) {
  const list = [];
  let size = 0;
  try {
    for await (const chunk of stream) {
      size += chunk.length;
      if (size > maxBytes) throw problem(status, 'too_large', 'Body exceeds byte limit');
      list.push(chunk);
    }
    return Buffer.concat(list, size).toString('utf8');
  } finally {
    onBytes?.(size);
  }
}

export function rpcFor(raw) {
  const url = localURL(raw, 'RPC URL');
  let seq = 0;
  return async (method, params = [], onBytes) => {
    const id = ++seq;
    const maxMiB =
      method === 'debug_traceTransaction'
        ? traceBudget.getStore() ?? 32
        : method === 'debug_traceCall'
        ? 32
        : 4;
    try {
      const response = await fetch(url, {
        method: 'POST',
        redirect: 'error',
        signal: AbortSignal.timeout(maxMiB > 32 ? 45000 : 15000),
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ jsonrpc: '2.0', id, method, params }),
      });
      if (!response.ok) {
        await response.body?.cancel();
        throw problem(502, 'rpc_http', 'Node returned HTTP ' + response.status);
      }
      const raw = await boundedBody(response.body, maxMiB * 1024 * 1024, 502, onBytes);
      const json = JSON.parse(raw);
      if (json.id !== id || json.jsonrpc !== '2.0') throw Error();
      if (json.error) {
        const message = String(json.error.message ?? 'Rejected').slice(0, 512);
        const err = problem(422, 'rpc_rejected', method + ': ' + message);
        err.rpcCode = json.error.code;
        throw err;
      }
      if (!Object.hasOwn(json, 'result')) throw Error();
      return json.result;
    } catch (e) {
      if (e.status) throw e;
      throw problem(502, 'node_unavailable', 'RPC failed or timed out: ' + method);
    }
  };
}

export async function header(rpc, block) {
  const tag = typeof block === 'number' ? quantity(block) : block;
  const h = await rpc('eth_getBlockByNumber', [tag, false]);
  if (!h || !/^0x[0-9a-f]{64}$/i.test(h.hash) || (typeof block === 'number' && number(h.number) !== block)) {
    throw problem(502, 'block_unavailable', 'Requested block is not available');
  }
  return { number: number(h.number), hash: h.hash.toLowerCase() };
}

// Some local nodes do not support EIP-1898. Recheck the hash after reading by number.
export async function pinned(rpc, method, args, block) {
  try {
    return await rpc(method, [...args, { blockHash: block.hash, requireCanonical: true }]);
  } catch (e) {
    if (![-32602, -32600].includes(e.rpcCode) && !/blockHash|block hash parameter|EIP-1898/i.test(e.message))
      throw e;
    const value = await rpc(method, [...args, quantity(block.number)]);
    if ((await header(rpc, block.number)).hash !== block.hash)
      throw problem(409, 'reorg', 'Block changed during read');
    return value;
  }
}
