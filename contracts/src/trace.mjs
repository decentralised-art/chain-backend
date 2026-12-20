import { problem } from './input.mjs';

const FRAME_LIMIT = 4096;
const ACCESS_LIMIT = 16384;
const CALLS = new Set(['CALL', 'STATICCALL', 'CALLCODE', 'DELEGATECALL']);
const CREATIONS = new Set(['CREATE', 'CREATE2']);
const STORAGE = new Set(['SLOAD', 'SSTORE', 'TLOAD', 'TSTORE']);
const ACCOUNT = new Set([
  'BALANCE',
  'SELFBALANCE',
  'EXTCODESIZE',
  'EXTCODEHASH',
  'EXTCODECOPY',
  'SELFDESTRUCT',
]);
const NORMAL_EXIT = new Set(['RETURN', 'STOP', 'SELFDESTRUCT']);

function validExit(log, success) {
  if (success) return NORMAL_EXIT.has(log.op) && !log.error;
  // A failure flag by itself is not evidence that the final opcode was seen.
  return (
    (log.op === 'REVERT' && log.stack.length >= 2) ||
    log.op === 'INVALID' ||
    (typeof log.error === 'string' && log.error.length > 0) ||
    (Number.isSafeInteger(log.gasCost) && Number.isSafeInteger(log.gas) && log.gasCost > log.gas)
  );
}

function valid(condition, reason) {
  if (!condition) throw problem(422, 'invalid_trace', reason);
}

function account(value) {
  if (value == null) return null;
  valid(typeof value === 'string' && /^0x[0-9a-f]{40}$/i.test(value), 'Invalid frame address');
  return value.toLowerCase();
}

function word(stack, position = -1) {
  const value = stack.at(position);
  valid(
    typeof value === 'string' && /^(?:0x)?[0-9a-f]{1,64}$/i.test(value),
    'Missing or invalid EVM stack word',
  );
  return '0x' + value.toLowerCase().replace(/^0x/, '').padStart(64, '0');
}

function addressWord(stack, position) {
  return '0x' + word(stack, position).slice(-40);
}

// structLogs describe the machine immediately before each instruction. The first
// resumed instruction of the caller exposes the child's result on its stack.
function resolveChild(child, stack) {
  const result = word(stack);
  if (CREATIONS.has(child.op)) {
    valid(/^0x0{24}/.test(result), 'Invalid creation result');
    child.success = BigInt(result) !== 0n;
    if (child.success) child.to = '0x' + result.slice(-40);
  } else {
    valid(/^0x0{63}[01]$/.test(result), 'Invalid call result');
    child.success = result.endsWith('1');
  }
}

// The preorder pass runs after CREATE addresses and all enclosing outcomes
// are known. A successful child may still be rolled back by its parent.
function finish(nodes, reads, sender) {
  const frames = nodes.map(({ frame, parent }) => {
    frame.from = parent ? parent.frame.context : sender;
    frame.context = frame.op === 'DELEGATECALL' || frame.op === 'CALLCODE' ? frame.from : frame.to;
    frame.reverted = !frame.success || Boolean(parent?.frame.reverted);
    return frame;
  });
  const accesses = reads.map(({ frame, step, op, slot, target, value }) => ({
    path: frame.path,
    op,
    from: frame.context,
    to: target ?? frame.context,
    slot,
    value,
    step,
    reverted: frame.reverted,
  }));
  return { frames, accesses };
}

/**
 * Decode the default Hardhat opcode trace with stacks enabled. No memory dumps,
 * calldata, storage values, ABI or source annotations are required. "entered"
 * means the trace contains bytecode steps for this frame. Empty accounts and
 * native precompiles can succeed without any child steps.
 */
export function decodeTrace(trace, { from, to, contractAddress, success } = {}) {
  valid(
    Array.isArray(trace?.structLogs) && typeof trace.failed === 'boolean',
    'Expected a full opcode trace',
  );
  valid(success === undefined || success === !trace.failed, 'Trace and receipt have different outcomes');
  const logs = trace.structLogs;
  const sender = account(from);
  const root = {
    frame: {
      path: [],
      op: to == null ? 'CREATE' : 'TX',
      to: account(to ?? contractAddress),
      step: 0,
      entered: logs.length > 0,
      success: !trace.failed,
    },
    children: 0,
  };
  const nodes = [root];
  const accesses = [];
  const active = [root];
  let pending;
  for (let step = 0; step < logs.length; step++) {
    const { depth, op, stack } = logs[step] ?? {};
    valid(Number.isInteger(depth) && depth >= 1 && depth <= 1024, 'Invalid EVM depth');
    valid(
      typeof op === 'string' && op.length > 0 && Array.isArray(stack) && stack.length <= 1024,
      'Expected an opcode with stack data',
    );

    if (depth === active.length + 1 && pending) {
      pending.frame.entered = true;
      active.push(pending);
    } else if (depth === active.length - 1) {
      // An exceptional call opcode can abort its containing frame before a
      // new depth is entered. Its attempted child stays unsuccessful.
      const finished = active.pop().frame;
      resolveChild(finished, stack);
      valid(validExit(logs[step - 1], finished.success), 'Missing child exit');
      const caller = logs[finished.step];
      if (caller.pc !== undefined) valid(logs[step].pc === caller.pc + 1, 'Missing caller continuation');
    } else {
      valid(depth === active.length, 'Unexpected frame depth change');
      if (pending) resolveChild(pending.frame, stack);
    }
    pending = undefined;

    const current = active.at(-1);
    if (CALLS.has(op) || CREATIONS.has(op)) {
      if (nodes.length >= FRAME_LIMIT) throw problem(422, 'trace_limit', 'Trace exceeds 4096 frames');
      pending = {
        parent: current,
        children: 0,
        frame: {
          path: [...current.frame.path, current.children++],
          op,
          to: CALLS.has(op) ? addressWord(stack, -2) : null,
          entered: false,
          success: false,
          step,
        },
      };
      nodes.push(pending);
    } else if (STORAGE.has(op) || ACCOUNT.has(op)) {
      if (accesses.length >= ACCESS_LIMIT) throw problem(422, 'trace_limit', 'Trace exceeds 16384 accesses');
      accesses.push({
        frame: current.frame,
        step,
        op,
        slot: STORAGE.has(op) ? word(stack) : null,
        value: op === 'SSTORE' || op === 'TSTORE' ? word(stack, -2) : null,
        target: ACCOUNT.has(op) && op !== 'SELFBALANCE' ? addressWord(stack) : null,
      });
    }
  }
  valid(active.length === 1, 'Trace ends in a nested frame');
  valid(!logs.length || validExit(logs.at(-1), !trace.failed), 'Missing root exit');
  return finish(nodes, accesses, sender);
}
