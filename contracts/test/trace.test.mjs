import test from 'node:test';
import assert from 'node:assert/strict';
import { Interface, Wallet, toBeHex, toQuantity } from 'ethers';
import { chainId, nodeFixture } from './node.mjs';
import { decodeTrace } from '../src/trace.mjs';
import { compile } from '../src/compile.mjs';

const options = { disableMemory: true, disableStorage: true };
const sender = toBeHex(111, 20);
const target = toBeHex(222, 20);
const zeroSlot = toBeHex(0, 32);

const source = `// SPDX-License-Identifier: MIT
pragma solidity ^0.8.26;
contract Voice {
    uint256 public pitch;
    constructor(uint256 initial) { pitch = initial; }
    function play(uint256 next) external { pitch = next; }
    function scratch(Voice other) external {
        other.play(71);
        revert();
    }
}
contract Factory {
    uint256 public pitch;
    function build() external {
        Voice first = new Voice(60);
        Voice second = new Voice{salt: bytes32(uint256(5))}(68);
        (bool ok,) = address(first).delegatecall(abi.encodeCall(Voice.play, (53)));
        require(ok);
        try first.scratch(second) { revert(); } catch {}
        require(second.pitch() == 68);
        (bool empty,) = address(0x456).call("");
        require(empty);
    }
    function reject(Voice voice) external {
        voice.play(17);
        revert();
    }
}`;

test('Hardhat factory traces preserve creation contexts, nested rollbacks and delegatecall storage', async () => {
  const { abi, bytecode } = await compile({
    entry: 'Stage.sol',
    sources: { 'Stage.sol': source },
    contract: 'Factory',
  });
  const rpc = await nodeFixture();
  const wallet = Wallet.createRandom();
  const from = wallet.address;
  const iface = new Interface(abi);
  await rpc('hardhat_setBalance', [from, toQuantity(10n ** 20n)]);
  async function send(to, data, nonce) {
    const raw = await wallet.signTransaction({
      type: 2,
      from,
      to,
      nonce,
      chainId,
      data,
      gasLimit: 2_000_000,
      maxPriorityFeePerGas: 1_000_000_000n,
      maxFeePerGas: 10_000_000_000n,
    });
    const hash = await rpc('eth_sendRawTransaction', [raw]);
    const receipt = await rpc('eth_getTransactionReceipt', [hash]);
    const trace = await rpc('debug_traceTransaction', [hash, options]);
    return decodeTrace(trace, {
      from,
      to,
      contractAddress: receipt.contractAddress,
      success: receipt.status === '0x1',
    });
  }

  const deployment = await send(null, bytecode, 0);
  const factory = deployment.frames[0].to;
  assert.equal(deployment.frames[0].op, 'CREATE');
  assert.equal(factory, deployment.frames[0].context);
  assert.equal(deployment.frames[0].from, from.toLowerCase());

  const { frames, accesses } = await send(factory, iface.encodeFunctionData('build'), 1);
  assert.deepEqual(
    frames.map((f) => [f.op, f.path]),
    [
      ['TX', []],
      ['CREATE', [0]],
      ['CREATE2', [1]],
      ['DELEGATECALL', [2]],
      ['CALL', [3]],
      ['CALL', [3, 0]],
      ['STATICCALL', [4]],
      ['CALL', [5]],
    ],
  );
  const [, first, second, delegate, failed, nested, read, empty] = frames;
  assert.ok(first.to && second.to && first.to !== second.to);
  assert.deepEqual([delegate.from, delegate.to, delegate.context], [factory, first.to, factory]);
  assert.deepEqual([failed.success, failed.reverted], [false, true]);
  assert.deepEqual(
    [nested.from, nested.to, nested.success, nested.reverted],
    [first.to, second.to, true, true],
  );
  assert.equal(read.to, second.to);
  assert.equal(read.reverted, false);
  assert.deepEqual([empty.entered, empty.success, empty.to], [false, true, toBeHex(0x456, 20)]);
  assert.deepEqual(
    accesses.filter((a) => a.op === 'SSTORE').map((a) => [a.path, a.from, a.to, a.slot, a.reverted]),
    [
      [[0], first.to, first.to, zeroSlot, false],
      [[1], second.to, second.to, zeroSlot, false],
      [[2], factory, factory, zeroSlot, false],
      [[3, 0], second.to, second.to, zeroSlot, true],
    ],
  );
  assert.ok(accesses.some((a) => a.op === 'SLOAD' && a.from === second.to));

  const attempt = { from, to: factory, data: iface.encodeFunctionData('reject', [second.to]) };
  const failedTrace = await rpc('debug_traceCall', [attempt, 'latest', options]);
  const reverted = decodeTrace(failedTrace, attempt);
  assert.deepEqual(
    reverted.frames.map((f) => [f.success, f.reverted]),
    [
      [false, true],
      [true, true],
    ],
  );
  assert.ok(reverted.accesses.some((a) => a.op === 'SSTORE' && a.value === toBeHex(17, 32)));
  assert.ok(reverted.accesses.every((a) => a.reverted));
});

test('Hardhat read-only simulations expose transient slots, external state and destruction recipient', async () => {
  const rpc = await nodeFixture();
  const request = { from: sender, to: target };
  const trace = async () => decodeTrace(await rpc('debug_traceCall', [request, 'latest', options]), request);
  assert.deepEqual((await trace()).frames, [
    {
      path: [],
      op: 'TX',
      step: 0,
      from: sender,
      to: target,
      context: target,
      entered: false,
      success: true,
      reverted: false,
    },
  ]);
  // Write transient slot 2, read it, inspect account 0x1234, then select that recipient.
  const code = '0x600160025d60025c50475061123431506112343b506112343f505f5f5f6112343c611234ff';
  await rpc('hardhat_setCode', [target, code]);
  const result = await trace();
  const other = toBeHex(0x1234, 20);
  assert.deepEqual(
    result.accesses.map((a) => [a.op, a.to, a.slot]),
    [
      ['TSTORE', target, toBeHex(2, 32)],
      ['TLOAD', target, toBeHex(2, 32)],
      ['SELFBALANCE', target, null],
      ['BALANCE', other, null],
      ['EXTCODESIZE', other, null],
      ['EXTCODEHASH', other, null],
      ['EXTCODECOPY', other, null],
      ['SELFDESTRUCT', other, null],
    ],
  );
  assert.equal(result.accesses[0].value, toBeHex(1, 32));
  assert.ok(result.accesses.slice(1).every((a) => a.value === null));
  assert.ok(result.accesses.every((a) => a.from === target && !a.reverted));
  assert.equal(await rpc('eth_getCode', [target, 'latest']), code);
});

test('stack words, failed creation, CALLCODE and nested storage retain distinct contexts', () => {
  const decode = (structLogs) => decodeTrace({ failed: false, structLogs }, { from: sender, to: target });
  const result = decode([
    { depth: 1, op: 'CALLCODE', stack: ['0', '0', '0', '0', '0', '0x1234', '9'] },
    { depth: 2, op: 'SLOAD', stack: ['4'] },
    { depth: 2, op: 'STOP', stack: ['0'] },
    // The top stack word is the successful CALLCODE result before CREATE.
    { depth: 1, op: 'CREATE', stack: ['1', '0', '0', '1'] },
    { depth: 2, op: 'SSTORE', stack: ['1', '4'] },
    { depth: 2, op: 'REVERT', stack: ['0', '0'] },
    { depth: 1, op: 'STOP', stack: ['0'] },
  ]);
  assert.equal(result.frames[1].success, true);
  assert.equal(result.frames[1].to, toBeHex(0x1234, 20));
  assert.equal(result.frames[1].context, target);
  assert.equal(result.frames[2].to, null);
  assert.equal(result.accesses[0].to, target);
  assert.equal(result.accesses[0].slot, toBeHex(4, 32));
  assert.deepEqual([result.accesses[1].to, result.accesses[1].reverted], [null, true]);
});

test('incomplete and excessive traces fail explicitly without partial results', () => {
  const decode = (logs) => decodeTrace({ failed: false, structLogs: logs }, { from: sender, to: target });
  const stop = { depth: 1, op: 'STOP', stack: ['1'] };
  const call = { depth: 1, op: 'STATICCALL', stack: ['0', '0', '0', '0', '1', '9'] };
  const read = { depth: 1, op: 'SLOAD', stack: ['0'] };
  for (const logs of [
    null,
    [null],
    [{ depth: 1, op: 'STOP' }],
    [{ ...stop, depth: 2 }],
    [read],
    [call, { ...stop, depth: 2 }],
    [{ ...read, stack: ['xyz'] }, stop],
    [call, { ...stop, stack: ['3'] }],
    [call, { ...stop, stack: [] }],
    [{ ...stop, depth: 1025 }],
  ]) {
    assert.throws(() => decode(logs), { status: 422, code: 'invalid_trace' });
  }
  assert.throws(() => decodeTrace({ failed: true, structLogs: [] }, { success: true }), {
    code: 'invalid_trace',
  });
  assert.throws(() => decode([...Array(16385).fill(read), stop]), { status: 422, code: 'trace_limit' });
  assert.throws(
    () => decode([...Array(4096).fill({ ...call, stack: ['0', '0', '0', '0', '1', '1'] }), stop]),
    { status: 422, code: 'trace_limit' },
  );
});

test('nested failed prefixes and missing parent continuation are rejected independently', () => {
  const decode = (structLogs) => decodeTrace({ failed: false, structLogs }, { from: sender, to: target });
  const call = { depth: 1, pc: 10, op: 'STATICCALL', stack: ['0', '0', '0', '0', '1234', '9'] };
  const failed = { depth: 1, pc: 11, op: 'STOP', stack: ['0'] };
  const read = { depth: 2, pc: 0, op: 'SLOAD', stack: ['0'] };
  const reverted = { depth: 2, pc: 1, op: 'REVERT', stack: ['0', '0'] };
  assert.throws(() => decode([call, read, failed]), { code: 'invalid_trace' });
  assert.throws(() => decode([call, read, reverted, { ...failed, pc: 12 }]), { code: 'invalid_trace' });
  assert.equal(decode([call, read, reverted, failed]).accesses[0].reverted, true);
});
