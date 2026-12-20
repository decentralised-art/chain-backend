import { createHash } from 'node:crypto';
import { isDeepStrictEqual } from 'node:util';
import { getCreateAddress, ZeroAddress, isHexString } from 'ethers';
import { check, fields, integer, problem } from './input.mjs';
import { header, number, pinned, quantity, traceTransaction } from './rpc.mjs';
import { decodeTrace } from './trace.mjs';

const options = Object.freeze({ disableMemory: true, disableStorage: true });
const MAX_TX_PER_BLOCK = 4096;
const MAX_BLOCK_BYTES = 32 * 1024 * 1024;
const MAX_TRACE_ROWS = 100000;
const RECOVERY_ROWS = 250000;

export function assertProfile(svc) {
  if (!(svc.profileEnabled ?? svc.chainId === 31337))
    throw problem(409, 'unsupported_chain', 'Execution analysis requires a validated trace profile');
}

function requireEvidence(ok, message) {
  if (!ok) throw problem(502, 'incomplete_evidence', message);
}

function output(trace) {
  requireEvidence(typeof trace.returnValue === 'string', 'Missing trace result');
  const raw = trace.returnValue.startsWith('0x') ? trace.returnValue : '0x' + trace.returnValue;
  requireEvidence(isHexString(raw, true), 'Invalid trace result');
  return raw.toLowerCase();
}

export async function ensureBlock(rpc, block) {
  if ((await header(rpc, block.number)).hash !== block.hash)
    throw problem(409, 'reorg', 'Block changed while evaluating execution');
}

// Successful native calls and transfers can legitimately have no EVM opcodes.
// Query code only for otherwise ambiguous empty traces. If the account changed
// code during this block we conservatively leave a gap rather than guess.
async function validateEmpty(rpc, block, tx, trace, simulation) {
  const hasInput = tx.data && tx.data !== '0x';
  if (!tx.to) {
    requireEvidence(
      (!hasInput || tx.data.startsWith('0x00')) && !trace.failed && output(trace) === '0x',
      'Missing creation trace',
    );
    return;
  }

  const target = BigInt(tx.to);
  if (target >= 1n && target <= 10n) return;
  requireEvidence(!trace.failed && output(trace) === '0x', 'Missing contract steps');
  await requireInertCode(rpc, block, tx.to, simulation);
}

async function requireInertCode(rpc, block, target, simulation) {
  const before = block.number > 0 ? { number: block.number - 1, hash: block.parent } : block;
  // Hardhat also elides STOP at PC 0. No other instruction is reachable.
  for (const point of simulation ? [block] : [before, block]) {
    const code = await pinned(rpc, 'eth_getCode', [target], point);
    requireEvidence(
      isHexString(code, true) && (code === '0x' || code.startsWith('0x00')),
      'Empty trace at an address with code',
    );
  }
}

// The opcode profile contains pc and pre-instruction stack. Detect omitted
// leading or middle instructions when the next PC is statically determined.
function validateSteps(logs, expected) {
  requireEvidence(logs[0]?.pc === 0 && logs[0]?.stack?.length === 0, 'Missing beginning of execution');
  for (let i = 0; i < logs.length; ++i) {
    const a = logs[i],
      b = logs[i + 1];
    requireEvidence(
      Number.isSafeInteger(a?.pc) && a.pc >= 0 && typeof a.op === 'string' && Array.isArray(a.stack),
      'Missing program counter, opcode or stack',
    );
    if (!b) break;
    if (b.depth > a.depth) {
      requireEvidence(b.pc === 0 && b.stack?.length === 0, 'Incomplete entry into a child');
      continue;
    }
    if (b.depth !== a.depth) continue;
    if (expected && (a.op === 'GASPRICE' || a.op === 'BASEFEE')) {
      const actual = String(Array.isArray(b.stack) ? b.stack.at(-1) : '').replace(/^0x/, '');
      requireEvidence(
        typeof actual === 'string' &&
          /^[a-f0-9]{1,64}$/i.test(actual) &&
          BigInt('0x' + actual) === expected[a.op],
        'Node did not preserve the proposed fee context',
      );
    }
    if (a.op === 'JUMP' || a.op === 'JUMPI') {
      const arg = (pos) => {
        const value = String(a.stack.at(pos)).replace(/^0x/, '');
        requireEvidence(/^[a-f0-9]{1,64}$/i.test(value), 'Missing branch argument');
        return BigInt('0x' + value);
      };
      if (a.op === 'JUMP' || arg(-2) !== 0n) {
        requireEvidence(b.op === 'JUMPDEST' && b.pc === Number(arg(-1)), 'Incorrect branch destination');
        continue;
      }
    }
    const skip = a.op?.startsWith('PUSH') ? Number(a.op.slice(4)) : 0;
    requireEvidence(b.pc === a.pc + 1 + skip, 'Unexplained gap in execution steps');
    requireEvidence(
      !['STOP', 'RETURN', 'REVERT', 'SELFDESTRUCT'].includes(a.op),
      'Execution continued after exit',
    );
  }
}

export async function verifiedTrace(rpc, block, tx, trace, { simulation = false, heavy = false, fees } = {}) {
  requireEvidence(Array.isArray(trace?.structLogs), 'Missing trace steps');
  if (trace.structLogs.length > (heavy ? RECOVERY_ROWS : MAX_TRACE_ROWS))
    throw problem(422, 'trace_limit', 'Trace exceeds the step budget');
  if (!trace.structLogs.length) await validateEmpty(rpc, block, tx, trace, simulation);
  else validateSteps(trace.structLogs, fees);
  const tree = decodeTrace(trace, tx);
  const checked = new Set(),
    created = new Set();
  for (const f of tree.frames) {
    const creation = f.op === 'CREATE' || f.op === 'CREATE2';
    if (creation && f.to) created.add(f.to);
    if (!f.path.length || f.entered) continue;
    if (creation) {
      // The stack proves an empty init program. Otherwise the memory-free
      // profile cannot distinguish an omitted creation from an inert one.
      const size = trace.structLogs[f.step].stack.at(-3);
      requireEvidence(typeof size === 'string' && /^(?:0x)?0{1,64}$/i.test(size), 'Missing creation steps');
      continue;
    }
    const target = BigInt(f.to);
    if (target >= 1n && target <= 10n) continue;
    requireEvidence(!created.has(f.to), 'Unverifiable call into a newly created account');
    if (checked.has(f.to)) continue;
    if (checked.size >= 128) throw problem(422, 'trace_limit', 'Too many distinct empty frame targets');
    await requireInertCode(rpc, block, f.to, simulation);
    checked.add(f.to);
  }
  return tree;
}

// Compare the entire control flow without retaining two large opcode logs.
function stepDigest(logs) {
  const digest = createHash('sha256');
  let chunk = '';
  for (const { depth, pc, op } of logs) {
    chunk += JSON.stringify([depth, pc, op]);
    if (chunk.length >= 16384) {
      digest.update(chunk);
      chunk = '';
    }
  }
  return digest.update(chunk).digest('hex');
}

// Keep at most one full opcode log per execution in memory. Compare the
// decoded evidence, independent of JSON formatting or RPC stack word padding.
export async function traceEvidence(
  rpc,
  reference,
  block,
  tx,
  { call, heavy = false, parallel = false, fees } = {},
) {
  async function project(provider) {
    const trace = call
      ? await provider('debug_traceCall', [call, quantity(block.number), options])
      : await traceTransaction(provider, [tx.txHash, options], { heavy, parallel });
    requireEvidence(Number.isSafeInteger(trace?.gas) && trace.gas >= 0, 'Missing execution gas');
    if (!call) requireEvidence(trace.gas === Number(tx.gas), 'Trace gas differs from receipt');
    const tree = await verifiedTrace(provider, block, tx, trace, { simulation: Boolean(call), heavy, fees });
    return {
      tree,
      raw: output(trace),
      success: !trace.failed,
      gas: trace.gas,
      steps: trace.structLogs.length,
      path: reference ? stepDigest(trace.structLogs) : undefined,
    };
  }
  if (!reference) return { ...(await project(rpc)), evidence_source: 'primary' };
  try {
    const primary = await project(rpc);
    if (!call) {
      // Transaction tracing selects by hash. Verify the control provider is
      // executing this inclusion and agrees about its execution context.
      const receipt = await reference('eth_getTransactionReceipt', [tx.txHash]);
      requireEvidence(
        receipt &&
          isHexString(receipt.blockHash, 32) &&
          receipt.blockHash.toLowerCase() === block.hash &&
          isHexString(receipt.transactionHash, 32) &&
          receipt.transactionHash.toLowerCase() === tx.txHash &&
          number(receipt.blockNumber) === block.number &&
          (tx.txIndex === undefined || number(receipt.transactionIndex) === tx.txIndex) &&
          number(receipt.status) === Number(tx.success) &&
          number(receipt.gasUsed) === primary.gas &&
          isHexString(receipt.from, 20) &&
          receipt.from.toLowerCase() === tx.from.toLowerCase() &&
          (receipt.to === null
            ? tx.to === null
            : isHexString(receipt.to, 20) && receipt.to.toLowerCase() === tx.to?.toLowerCase()) &&
          (!tx.contractAddress ||
            (isHexString(receipt.contractAddress, 20) &&
              receipt.contractAddress.toLowerCase() === tx.contractAddress.toLowerCase())),
        'Control receipt disagrees with primary execution',
      );
    }
    const control = await project(reference);
    requireEvidence(isDeepStrictEqual(primary, control), 'Execution traces disagree');
    if (call)
      requireEvidence(
        (await header(reference, block.number)).hash === block.hash,
        'Control call block changed',
      );
    return { ...primary, evidence_source: 'compared' };
  } catch (error) {
    if (['invalid_trace', 'bad_rpc_data'].includes(error?.code))
      throw problem(502, 'incomplete_evidence', 'Could not verify both traces');
    throw error;
  }
}

async function prepared(svc, body) {
  fields(body, ['chain_id', 'intent_id', 'block']);
  svc.assertChain(body.chain_id);
  const intent = svc.intent(body.intent_id);
  if (intent.expires_at <= Math.floor(Date.now() / 1000))
    throw problem(409, 'expired', 'Proposal has expired');
  const t = intent.transaction;
  const tag = body.block === undefined ? 'latest' : body.block;
  if (!['latest', 'safe', 'finalized'].includes(tag)) integer(tag, 'block');
  await svc.verifyChain();
  const block = await header(svc.rpc, tag);
  const info = await svc.rpc('eth_getBlockByNumber', [quantity(block.number), false]);
  requireEvidence(
    info?.hash?.toLowerCase() === block.hash && /^0x[0-9a-f]+$/i.test(info.baseFeePerGas),
    'Missing fee context',
  );
  const base = BigInt(info.baseFeePerGas),
    cap = BigInt(t.max_fee_per_gas),
    tip = BigInt(t.max_priority_fee_per_gas);
  if (cap < base) throw problem(409, 'fee_context', 'The base fee exceeds the proposal fee cap');
  const current = number(await pinned(svc.rpc, 'eth_getTransactionCount', [t.from], block));
  if (current !== t.nonce)
    throw problem(409, 'nonce_context', 'Proposal nonce differs from the selected state');
  const balance = await pinned(svc.rpc, 'eth_getBalance', [t.from], block);
  requireEvidence(
    typeof balance === 'string' && /^0x[0-9a-f]{1,64}$/i.test(balance),
    'Missing sender balance',
  );
  const maxCost = BigInt(t.value) + BigInt(t.gas_limit) * cap;
  if (BigInt(balance) < maxCost)
    throw problem(409, 'insufficient_funds', 'Sender cannot cover value and the maximum fee at this block');
  // Hardhat computes a zero BASEFEE for eth_call. Supply the actual effective
  // GASPRICE for this snapshot and verify fee-sensitive opcodes on the trace.
  const price = cap < base + tip ? cap : base + tip;
  const tx = {
    from: t.from,
    data: t.data,
    nonce: quantity(t.nonce),
    gas: quantity(t.gas_limit),
    value: quantity(t.value),
    gasPrice: quantity(price),
  };
  if (t.to) {
    tx.to = t.to;
    if ((await pinned(svc.rpc, 'eth_getCode', [t.to], block)) === '0x')
      throw problem(409, 'no_code', 'The selected contract has no code at this block');
  }
  const predicted = t.to ? null : getCreateAddress({ from: t.from, nonce: t.nonce }).toLowerCase();
  return {
    tx,
    block,
    intent_id: intent.id,
    predicted,
    fees: { GASPRICE: price, BASEFEE: base },
    assumptions: {
      sender: t.from,
      value: t.value,
      balance: BigInt(balance).toString(),
      max_total_cost: maxCost.toString(),
      nonce: t.nonce,
      gas_limit: t.gas_limit,
      max_fee_per_gas: t.max_fee_per_gas,
      max_priority_fee_per_gas: t.max_priority_fee_per_gas,
      base_fee_per_gas: base.toString(),
      effective_gas_price: price.toString(),
      context: 'EIP-1559 at the selected block, without pending transactions or later changes',
    },
  };
}

export async function simulate(svc, body) {
  assertProfile(svc);
  const ctx = body.intent_id !== undefined ? await prepared(svc, body) : await svc.callContext(body);
  const { tx, block } = ctx;
  tx.from ??= ZeroAddress;
  const { tree, success, raw, gas, evidence_source } = await traceEvidence(
    svc.rpc,
    svc.reference,
    block,
    { ...tx, contractAddress: ctx.predicted },
    { call: tx, fees: ctx.fees },
  );
  if (success) {
    const expected = await pinned(svc.rpc, 'eth_call', [tx], block);
    requireEvidence(
      isHexString(expected, true) && expected.toLowerCase() === raw,
      'Simulation output does not match the pinned call',
    );
  }
  await ensureBlock(svc.rpc, block);
  const value = svc.callResult(success ? ctx : { ...ctx, iface: null }, raw);
  return {
    ...value,
    to: tx.to ?? null,
    simulated: true,
    success,
    evidence_source,
    gas_used: String(gas),
    ...tree,
    mode: ctx.intent_id ? 'prepared' : 'exploratory',
    ...(ctx.intent_id ? { intent_id: ctx.intent_id, predicted_address: ctx.predicted } : {}),
    assumptions: ctx.assumptions ?? {
      sender: tx.from,
      value: BigInt(tx.value ?? '0').toString(),
      gas_limit: BigInt(tx.gas).toString(),
      context: 'Hypothetical call. No proposed transaction or fee context.',
    },
  };
}

export function diagnostic(e) {
  if (!e?.status && e?.rpcCode === undefined && !Number.isInteger(e?.code)) throw e;
  const error = typeof e.code === 'string' && /^[a-z_]{1,48}$/.test(e.code) ? e.code : 'trace_unavailable';
  const category = ['trace_limit', 'block_limit', 'too_large'].includes(error)
    ? 'limit'
    : ['invalid_trace', 'incomplete_evidence', 'bad_rpc_data'].includes(error)
    ? 'evidence'
    : 'temporary';
  return { error, category };
}

async function transaction(rpc, block, tx, i) {
  const height = block.number;
  requireEvidence(
    tx &&
      isHexString(tx.hash, 32) &&
      isHexString(tx.blockHash, 32) &&
      tx.blockHash.toLowerCase() === block.hash &&
      number(tx.blockNumber) === height &&
      number(tx.transactionIndex) === i &&
      isHexString(tx.input, true) &&
      isHexString(tx.from, 20) &&
      (tx.to === null || isHexString(tx.to, 20)) &&
      typeof tx.value === 'string' &&
      /^0x[0-9a-f]{1,64}$/i.test(tx.value),
    'Transaction does not match the requested block',
  );
  const txHash = tx.hash.toLowerCase();
  const receipt = await rpc('eth_getTransactionReceipt', [txHash]);
  requireEvidence(
    receipt &&
      isHexString(receipt.blockHash, 32) &&
      receipt.blockHash.toLowerCase() === block.hash &&
      isHexString(receipt.transactionHash, 32) &&
      receipt.transactionHash.toLowerCase() === txHash &&
      number(receipt.blockNumber) === height &&
      number(receipt.transactionIndex) === i &&
      [0, 1].includes(number(receipt.status)) &&
      isHexString(receipt.from, 20) &&
      (receipt.to === null || isHexString(receipt.to, 20)) &&
      receipt.from.toLowerCase() === tx.from.toLowerCase() &&
      receipt.to?.toLowerCase() === tx.to?.toLowerCase(),
    'Receipt is missing or belongs to a different block or transaction',
  );
  const success = number(receipt.status) === 1;
  if (success && receipt.to === null)
    requireEvidence(isHexString(receipt.contractAddress, 20), 'Missing creation address');
  return {
    txHash,
    txIndex: i,
    success,
    from: receipt.from,
    to: receipt.to,
    contractAddress: receipt.contractAddress,
    data: tx.input.toLowerCase(),
    value: BigInt(tx.value).toString(),
    gas: String(number(receipt.gasUsed)),
    rawOutput: '0x',
    rows: [],
  };
}

async function captureReceipts(rpc, block, raw) {
  requireEvidence(Array.isArray(raw.transactions), 'Missing transaction list');
  if (raw.transactions.length > MAX_TX_PER_BLOCK) throw problem(422, 'block_limit', 'Too many transactions');
  const count = number(await rpc('eth_getBlockTransactionCountByHash', [block.hash]));
  requireEvidence(raw.transactions.length === count, 'Incomplete block transaction list');
  const txs = [];
  // Bound requests in flight. All receipts must validate before any are published.
  for (let i = 0; i < count; i += 4) {
    const results = await Promise.allSettled(
      raw.transactions.slice(i, i + 4).map((t, j) => transaction(rpc, block, t, i + j)),
    );
    for (const entry of results) {
      if (entry.status === 'rejected') throw entry.reason;
      txs.push(entry.value);
    }
  }
  requireEvidence(new Set(txs.map((t) => t.txHash)).size === count, 'Duplicate transaction in block');
  if (txs.reduce((n, t) => n + t.data.length, 0) > MAX_BLOCK_BYTES)
    throw problem(422, 'block_limit', 'Excessive input bytes');
  return txs;
}

async function captureTraces(rpc, block, heavy, reference) {
  let size = 0;
  async function capture(tx, parallel) {
    const {
      tree: { frames, accesses },
      raw,
    } = await traceEvidence(rpc, reference, block, tx, { heavy, parallel });
    tx.rawOutput = raw;
    size += tx.data.length + tx.rawOutput.length;
    if (size > MAX_BLOCK_BYTES) throw problem(422, 'block_limit', 'Block exceeds decoded observation budget');
    for (const [kind, items] of [
      ['call', frames],
      ['access', accesses],
    ]) {
      for (const item of items) {
        const data = JSON.stringify(item);
        size += data.length;
        if (size > MAX_BLOCK_BYTES)
          throw problem(422, 'block_limit', 'Block exceeds decoded observation budget');
        tx.rows.push([item.step, tx.rows.length, kind, item.from, item.to, data]);
      }
    }
  }

  // Small executions share the normal 32 MiB transport budget. Heavy repair
  // is always serial. Complete each batch before discarding a failed block.
  for (let i = 0; i < block.txs.length; ) {
    let count = 0;
    while (!heavy && count < 4 && Number(block.txs[i + count]?.gas) <= 35000) ++count;
    if (count < 2) {
      await capture(block.txs[i++], false);
      continue;
    }
    const batch = block.txs.slice(i, i + count);
    const results = await Promise.allSettled(batch.map((tx) => capture(tx, true)));
    const failure = results.find((r) => r.status === 'rejected');
    if (failure) throw failure.reason;
    i += count;
  }
}

// Never store a mixed block. Headers can be known while receipts are missing;
// complete receipt sets survive even when the trace layer is still unavailable.
export async function captureBlock(rpc, height, parent, expectedHash, heavy = false, reference) {
  let raw, failure;
  try {
    raw = await rpc('eth_getBlockByNumber', [quantity(height), true]);
  } catch (e) {
    failure = diagnostic(e);
    raw = await rpc('eth_getBlockByNumber', [quantity(height), false]);
  }
  requireEvidence(
    raw && number(raw.number) === height && isHexString(raw.hash, 32) && isHexString(raw.parentHash, 32),
    'Missing canonical block data',
  );
  const block = {
    number: height,
    hash: raw.hash.toLowerCase(),
    timestamp: number(raw.timestamp),
    parent: raw.parentHash.toLowerCase(),
    txs: [],
    receipts: false,
    failure,
  };
  requireEvidence(!parent || parent === block.parent, 'Block does not extend the indexed chain');
  if (expectedHash && expectedHash !== block.hash) throw problem(409, 'reorg', 'Block changed during repair');
  if (!failure) {
    try {
      block.txs = await captureReceipts(rpc, block, raw);
      block.receipts = true;
      await captureTraces(rpc, block, heavy, reference);
      if (reference) {
        const second = await reference('eth_getBlockByNumber', [quantity(height), false]);
        requireEvidence(
          second &&
            second.hash === block.hash &&
            number(second.number) === height &&
            Array.isArray(second.transactions) &&
            second.transactions.length === block.txs.length &&
            second.transactions.every(
              (hash, i) => isHexString(hash, 32) && hash.toLowerCase() === block.txs[i].txHash,
            ),
          'Control block or transaction list disagrees',
        );
      }
    } catch (e) {
      if (e.code === 'reorg') throw e;
      block.failure = diagnostic(e);
      for (const tx of block.txs) {
        tx.rows = [];
        tx.rawOutput = '0x';
      }
    }
  }
  await ensureBlock(rpc, block);
  return block;
}
