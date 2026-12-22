import test from 'node:test';
import assert from 'node:assert/strict';
import { compile, compilers } from '../src/compile.mjs';
import { mkdtempSync, writeFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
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
test('aborting compilation under contention releases the child and never returns source text', async () => {
  const stop = new AbortController();
  const jobs = Array.from({ length: 3 }, () => compile(request, { signal: stop.signal }));
  setTimeout(() => stop.abort(), 20);
  for (const result of await Promise.allSettled(jobs)) {
    assert.equal(result.status, 'rejected');
    assert.equal(result.reason.code, 'compiler_failure');
  }
  assert.ok((await compile(request)).bytecode.startsWith('0x'));
  await assert.rejects(
    compile({ ...request, sources: { [request.entry]: 'contract PrivateSourceMarker { invalid' } }),
    (e) => e.status === 422 && !e.message.includes('PrivateSourceMarker')
  );
});
test('isolated worker contract pins image, denies egress and limits logs, CPU, files and processes', async (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-compile-'));
  const image = 'sha256:' + '1'.repeat(64);
  const old = process.env.PATH;
  t.after(() => {
    process.env.PATH = old;
    rmSync(dir, { recursive: true, force: true });
  });
  process.env.PATH = dir;
  await assert.rejects(compile(request, { image }), { code: 'compiler_failure' });
  const flags = [
    'run',
    '--rm',
    '--pull=never',
    '--network=none',
    '--read-only',
    '--cap-drop=ALL',
    '--user=65534:65534',
    '--ulimit=nofile=64:64',
    '--security-opt=no-new-privileges',
    '--pids-limit=32',
    '--memory=512m',
    '--memory-swap=512m',
    '--cpus=1',
    '--log-driver=none',
    image,
    'timeout',
    '28',
  ];
  // This fake CLI verifies the process boundary only. It never uses the Docker daemon.
  writeFileSync(
    join(dir, 'docker'),
    '#!' +
      process.execPath +
      '\n' +
      [
        'const args=process.argv.slice(2);',
        'if(!' +
          JSON.stringify(flags) +
          ".every(f=>args.includes(f)) || process.env.DOCKER_HOST!=='unix:///var/run/docker.sock')process.exit(2);",
        "if(args.some(x=>x.startsWith('--volume')||x.startsWith('--mount'))||args.some(a=>a.includes('pragma'))) process.exit(3);",
        "const input=JSON.parse(require('node:fs').readFileSync(0,'utf8'));",
        "if(!input.sources['test/Store.sol'])process.exit(4);",
        "console.log(JSON.stringify({errors:[{severity:'error',type:'ParserError',formattedMessage:'PrivateSourceMarker'}]}));",
      ].join('\n'),
    { mode: 0o700 }
  );
  await assert.rejects(
    compile(request, { image }),
    (e) => e.code === 'compilation_error' && e.message === 'error ParserError'
  );
});
