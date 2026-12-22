import test from 'node:test';
import assert from 'node:assert/strict';
import { Wallet, toQuantity, Interface } from 'ethers';
import { chainId, nodeFixture } from './node.mjs';
import { Contracts } from '../src/contracts.mjs';
import { ExecutionIndex } from '../src/history.mjs';
import { compile } from '../src/compile.mjs';
import { searchCatalogue } from '../src/catalogue.mjs';

test('catalogue combines canonical ABI, provenance and observed usage in a complete snapshot', async (t) => {
  const rpc = await nodeFixture(),
    account = Wallet.createRandom();
  const svc = new Contracts({ rpc, dbPath: ':memory:', chainId });
  t.after(() => svc.close());
  await rpc('hardhat_setBalance', [account.address, toQuantity(10n ** 20n)]);
  const history = new ExecutionIndex(svc);
  const search = (query) => searchCatalogue(svc, query, history);
  const network = { chain_id: chainId };
  async function send(body) {
    const { id, transaction: b } = await svc.prepare({ ...network, from: account.address, ...body });
    const tx_hash = await rpc('eth_sendRawTransaction', [
      await account.signTransaction({
        chainId,
        type: 2,
        to: b.to,
        nonce: b.nonce,
        data: b.data,
        value: b.value,
        gasLimit: b.gas_limit,
        maxFeePerGas: b.max_fee_per_gas,
        maxPriorityFeePerGas: b.max_priority_fee_per_gas,
      }),
    ]);
    return svc.confirm({ id, tx_hash });
  }
  const artifact = await compile({
    entry: 'Stage.sol',
    contract: 'Stage',
    sources: {
      'Stage.sol': `
    // SPDX-License-Identifier: MIT
    pragma solidity ^0.8.26;
    contract Stage {
      struct Note{ address performer; uint256 duration; }
      function play(Note[] calldata notes) external {}
      function play(uint256 pitch) external {}
      function mute(address voice) external {}
      function reset() external {}
    }`,
    },
  });
  svc.rememberCompilation(artifact);
  const { abi, bytecode, artifact_hash } = artifact;
  await send({ kind: 'deploy', name: 'Declared', abi, bytecode });
  await send({ kind: 'deploy', name: 'Compiled', abi, bytecode, artifact_hash });
  assert.equal((await search({ q_status: 'declared' })).total, 1);
  const compiled = await search({ q_method: 'play', q_abi: '(address,uint256)[]', q_status: 'compiled' });
  assert.equal(compiled.total, 1);
  assert.equal(compiled.items[0].name, 'Compiled');
  assert.equal((await search({ q_method: 'play', q_abi: 'address' })).total, 0);
  assert.equal((await search({ q_method: 'play(uint256)', q: 'declared' })).total, 1);
  assert.equal((await search({ q_abi: '' })).total, 2);
  assert.deepEqual(await search({ q_method: 'play', offset: 2 }), { total: 2, items: [] });
  for (const filter of [
    { q_method: 'play(uint)' },
    { q_abi: 'x' },
    { q_used: 'invalid' },
    { q_status: 'trusted' },
    { q_method: 'play(uint256)', q_abi: 'address' },
  ])
    await assert.rejects(search(filter), { status: 400 });
  await assert.rejects(search({ q_used: false }), { code: 'incomplete_range' });
  await history.advance(network);
  assert.equal((await search({ q_used: false })).total, 2);
  await send({
    kind: 'write',
    to: compiled.items[0].address,
    data: new Interface(abi).encodeFunctionData('reset'),
  });
  await assert.rejects(search({ q_used: true }), { code: 'incomplete_range' });
  await history.advance(network);
  assert.deepEqual(await search({ q_used: 'true' }), compiled);
  assert.equal((await search({ q_used: false })).items[0].name, 'Declared');
  svc.profileEnabled = false;
  await assert.rejects(search({ q_used: true }), { code: 'unsupported_chain' });
});
