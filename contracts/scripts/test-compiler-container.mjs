// Explicit operator-only test. Uses an already installed image and a local socket.
import assert from 'node:assert/strict';
import { compile, compilers } from '../src/compile.mjs';
const image = process.env.DCN_COMPILER_IMAGE;
assert.match(image ?? '', /^sha256:[0-9a-f]{64}$/);
const input = {
  entry: 'Probe.sol',
  contract: 'Probe',
  sources: {
    'Probe.sol':
      'pragma solidity ^0.8.26; contract Probe {function read() public pure returns(uint){return 9;}}',
  },
};
for (const compiler of compilers) {
  const req = { ...input, compiler };
  const expected = await compile(req);
  const actual = await compile(req, { image });
  assert.equal(expected.artifact_hash, actual.artifact_hash);
}
const controller = new AbortController();
const job = compile(input, { image, signal: controller.signal });
setTimeout(() => controller.abort(), 30);
await assert.rejects(job, { code: 'compiler_failure' });
const ok = await compile(input, { image });
assert.ok(ok.bytecode.length > 2);
console.log('Pinned compiler checks and restart passed');
