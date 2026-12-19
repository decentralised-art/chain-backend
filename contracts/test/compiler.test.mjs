import test from 'node:test';
import assert from 'node:assert/strict';
import { compile, compilers } from '../src/compile.mjs';
import { id } from 'ethers';

const unit = (code) => '// SPDX-License-Identifier: MIT\npragma solidity ^0.8.26;\n' + code;
const request = {
  entry: 'test/Store.sol',
  contract: 'Store',
  sources: {
    'test/Store.sol': unit('import "../Data.sol"; contract Store is Data { }'),
    'Data.sol': unit('contract Data { string public title; }'),
  },
};

test('pinned compilers resolve imports from memory and return code and ABI', async () => {
  for (const compiler of compilers) {
    const out = await compile({ ...request, compiler });
    assert.equal(out.compiler, compiler);
    assert.equal(out.abi[0].name, 'title');
    assert.match(out.bytecode, /^0x[0-9a-f]{10,}$/i);
    assert.equal(out.source_hashes['Data.sol'], id(request.sources['Data.sol']));
  }
});
test('rejects filesystem paths, remote imports, invalid flags, abstract and invalid contracts', async () => {
  for (const props of [
    { entry: '../X.sol' },
    { compiler: 'latest' },
    { optimizer: 'yes' },
    { runs: -2 },
    { extra: '' },
    { via_ir: 'true' },
    { evm_version: 'future' },
    { sources: { 'test/Store.sol': 3 } },
    { sources: { 'test/Store.sol': 'X'.repeat(1048577) } },
  ])
    await assert.rejects(compile({ ...request, ...props }), (e) => [400, 413].includes(e.status));
  for (const source of [
    'import "https://invalid.example/a.sol"; contract Store {}',
    'interface Store {function id() external;}',
    'not a contract',
  ])
    await assert.rejects(compile({ ...request, sources: { 'test/Store.sol': unit(source) } }), {
      status: 422,
    });
});
