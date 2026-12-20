import test from 'node:test';
import assert from 'node:assert/strict';
import { id, Interface, keccak256, toBeHex, ZeroAddress } from 'ethers';
import { chainId, nodeFixture } from './node.mjs';
import { Contracts } from '../src/contracts.mjs';
import { discover } from '../src/discover.mjs';

const target = toBeHex(0x1234, 20);
const implementation = toBeHex(0x1235, 20);
const beacon = toBeHex(0x1236, 20);
const owner = toBeHex(0x1237, 20);
const request = { chain_id: chainId, address: target };
const implSlot = '0x360894a13ba1a3210667c828492db98dca3e2076cc3735a920a3ca505d382bbc';
const beaconSlot = '0xa3f0ad74e5423aebfd80d3ef4346578335a9a72aeaee59ff6cb3582b35133d50';
const abiFor = (...functions) => JSON.parse(new Interface(functions).formatJson());

async function fixture(t) {
  const rpc = await nodeFixture();
  const svc = new Contracts({ rpc, dbPath: ':memory:', chainId });
  t.after(() => svc.close());
  return svc;
}

test('discovery pins runtime code, canonical clones and ERC-1967 slots including a beacon', async (t) => {
  const svc = await fixture(t);
  const code = '0x363d3d373d3d3d363d73' + implementation.slice(2) + '5af43d82803e903d91602b57fd5bf3';
  await svc.rpc('hardhat_setCode', [target, code]);
  const clone = await discover(svc, request);
  assert.equal(clone.code_hash, keccak256(code));
  assert.deepEqual(
    clone.findings.map((f) => [f.source, f.address]),
    [['clone', implementation]],
  );
  assert.deepEqual(clone.dynamic_sites, [{ pc: 31, op: 'DELEGATECALL' }]);
  assert.ok(clone.unresolved.some((s) => s.includes('No ABI')));

  await svc.rpc('evm_mine', []);
  await svc.rpc('hardhat_setCode', [target, '0x00']);
  await svc.rpc('hardhat_setStorageAt', [target, implSlot, toBeHex(implementation, 32)]);
  const proxy = await discover(svc, { ...request, abi: [] });
  assert.deepEqual(proxy.findings, [
    { source: 'implementation', address: implementation, evidence: implSlot },
  ]);
  assert.deepEqual(proxy.unresolved, []);
  await svc.rpc('evm_mine', []);
  await svc.rpc('hardhat_setStorageAt', [target, implSlot, toBeHex(0, 32)]);
  await svc.rpc('hardhat_setStorageAt', [target, beaconSlot, toBeHex(beacon, 32)]);
  // Return a canonical address word for the beacon's implementation.
  await svc.rpc('hardhat_setCode', [beacon, '0x73' + implementation.slice(2) + '60005260206000f3']);
  const result = await discover(svc, { ...request, abi: [] });
  assert.deepEqual(
    result.findings.map((f) => [f.source, f.address]),
    [
      ['beacon', beacon],
      ['beacon_implementation', implementation],
    ],
  );
  assert.deepEqual(
    (await discover(svc, { ...request, abi: [], block: proxy.block_number })).findings,
    proxy.findings,
  );
  assert.equal(svc.list({}).total, 0);
  assert.equal(svc.graph.status().tracked, 0);
});

test('getter selection requires an address view without arguments and a matching catalogue version', async (t) => {
  const svc = await fixture(t);
  const abi = abiFor(
    'function primary() external view returns(address)',
    'function byId(uint256) view returns(address)',
    'function modify() returns(address)',
    'function extra() view returns(address,bool)',
    'function item() view returns(bytes32)',
  );
  const runtime = '0x73' + owner.slice(2) + '60005260206000f3';
  await svc.rpc('hardhat_setCode', [target, runtime]);
  const calls = [];
  const rpc = svc.rpc;
  svc.rpc = async (method, args) => {
    if (method === 'eth_call') calls.push(args);
    return rpc(method, args);
  };
  const anchor = await rpc('eth_getBlockByNumber', ['latest', false]);
  svc.deployment = () => ({
    abi,
    code_hash: keccak256(runtime),
    address: target,
    block_number: Number(anchor.number),
    block_hash: anchor.hash,
  });
  const result = await discover(svc, request);
  assert.deepEqual(
    result.findings.filter((f) => f.source === 'getter'),
    [{ source: 'getter', address: owner, evidence: 'primary()' }],
  );
  assert.deepEqual(calls, [
    [
      { from: ZeroAddress, to: target, gas: '0x186a0', data: id('primary()').slice(0, 10) },
      { blockHash: result.block_hash, requireCanonical: true },
    ],
  ]);
  assert.equal((await discover(svc, { ...request, abi: [] })).findings.length, 1);
  svc.deployment = () => ({ abi, code_hash: keccak256('0x00') });
  assert.ok((await discover(svc, request)).unresolved.some((s) => s.includes('differs')));
  assert.equal(calls.length, 1);
  await svc.rpc('hardhat_setCode', [target, '0x60006000fd']);
  const failure = await discover(svc, { ...request, abi });
  assert.deepEqual(failure.findings, []);
  assert.ok(failure.unresolved.some((s) => s.includes('primary()')));
});

test('disassembly skips PUSH data, zero addresses, masks and Solidity metadata', async (t) => {
  const svc = await fixture(t);
  const trailer = 'fea2646970667358221220' + 'fa'.repeat(32) + '64736f6c634300081e0033';
  const literal = '73' + owner.slice(2);
  const code =
    '0x7f' +
    'f4'.repeat(32) +
    '73' +
    '00'.repeat(20) +
    '73' +
    'ff'.repeat(20) +
    literal +
    literal +
    'f1fa' +
    trailer;
  await svc.rpc('hardhat_setCode', [target, code]);
  const result = await discover(svc, { ...request, abi: [] });
  assert.deepEqual(result.dynamic_sites, [
    { pc: 117, op: 'CALL' },
    { pc: 118, op: 'STATICCALL' },
  ]);
  assert.deepEqual(result.findings, [
    { source: 'literal', address: owner, evidence: 'PUSH20 candidate at byte 75' },
  ]);
  assert.equal(result.truncated, false);
});

test('inspection caps getters, literal addresses and dynamic sites and rejects missing code or reorgs', async (t) => {
  const svc = await fixture(t);
  for (const body of [
    { field: 'unknown' },
    { block: -1 },
    { block: 'pending' },
    { abi: null },
    { address: '0x12' },
    { chain_id: 1 },
  ]) {
    await assert.rejects(discover(svc, { ...request, ...body }), { status: 400 });
  }
  await assert.rejects(discover(svc, request), { status: 404 });
  const large =
    '0x00' +
    'f4'.repeat(257) +
    Array.from({ length: 129 }, (_, i) => '73' + toBeHex(i + 1, 20).slice(2)).join('');
  await svc.rpc('hardhat_setCode', [target, large]);
  const abi = abiFor(...Array.from({ length: 17 }, (_, i) => 'function a' + i + '() pure returns(address)'));
  const rpc = svc.rpc;
  let callCount = 0;
  svc.rpc = async (method, args) => {
    if (method === 'eth_call') callCount++;
    return rpc(method, args);
  };
  const result = await discover(svc, { ...request, abi });
  assert.equal(callCount, 16);
  assert.equal(result.truncated, true);
  assert.equal(result.dynamic_sites.length, 256);
  assert.equal(result.findings.length, 128);
  svc.rpc = async (method, args) => {
    const data = await rpc(method, args);
    if (method === 'eth_getBlockByNumber' && args[0] !== 'latest') data.hash = toBeHex(10, 32);
    return data;
  };
  await assert.rejects(discover(svc, { ...request, abi: [] }), { status: 409, code: 'reorg' });
});
