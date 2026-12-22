import test from 'node:test';
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { Wallet, keccak256, toQuantity, toBeHex } from 'ethers';
import { compile } from '../src/compile.mjs';
import { Contracts } from '../src/contracts.mjs';
import { ExecutionIndex } from '../src/history.mjs';
import { nodeFixture, chainId } from './node.mjs';

const cli = fileURLToPath(new URL('../scripts/metadata.mjs', import.meta.url));
test('offline verification binds a linked, immutable deployment to an exact indexed creation and private revision', async (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-reproduce-'));
  const rpc = await nodeFixture(),
    account = Wallet.createRandom();
  await rpc('hardhat_setBalance', [account.address, toQuantity(10n ** 20n)]);
  const dbPath = join(dir, 'evidence.sqlite');
  const svc = new Contracts({ rpc, dbPath, chainId });
  t.after(() => {
    svc.close();
    rmSync(dir, { recursive: true, force: true });
  });
  svc.db.exec(
    `CREATE TABLE evm_project(id,project,chain);INSERT INTO evm_project VALUES(1,'ensemble',31337)`
  );
  const index = new ExecutionIndex(svc, 0);
  const entry = 'Voice.sol',
    contract = 'Voice';
  const content = `pragma solidity ^0.8.26;
    // SECRET material
    library Offset {function add(uint value) external pure returns(uint){return value+1;}}
    contract Voice {
      uint public immutable pitch;
      constructor(uint n) { pitch=n; }
      function play() public view returns(uint) {return Offset.add(pitch);}
    }`;
  const libraries = { [entry]: { Offset: toBeHex(0x1234, 20) } };
  const artifact = await compile({
    entry,
    contract,
    sources: { [entry]: content },
    libraries,
    runs: 55,
    evm_version: 'cancun',
  });
  const p = await svc.prepare({
    kind: 'deploy',
    chain_id: chainId,
    from: account.address,
    name: contract,
    bytecode: artifact.bytecode,
    abi: artifact.abi,
    args: [67],
  });
  const tx = p.transaction;
  const raw_tx = await account.signTransaction({
    type: 2,
    chainId,
    data: tx.data,
    nonce: tx.nonce,
    gasLimit: tx.gas_limit,
    maxFeePerGas: tx.max_fee_per_gas,
    maxPriorityFeePerGas: tx.max_priority_fee_per_gas,
  });
  const { tx_hash } = await svc.send({ id: p.id, raw_tx });
  const receipt = await svc.confirm({ id: p.id, tx_hash });
  const address = receipt.contract_address;
  assert.equal((await index.advance({ chain_id: chainId })).complete, true);
  function run(command, args, body, ok = true) {
    const out = spawnSync(
      process.execPath,
      [
        cli,
        command,
        '--project',
        'ensemble',
        '--chain-id',
        String(chainId),
        '--db',
        join(dir, 'meta.sqlite'),
        ...args,
      ],
      { encoding: 'utf8', input: JSON.stringify(body), env: { NODE_NO_WARNINGS: '1' } }
    );
    assert.doesNotMatch(out.stdout + out.stderr, /SECRET/);
    assert.equal(out.status, ok ? 0 : 1, out.stderr || out.stdout);
    return ok ? JSON.parse(out.stdout) : out.stderr;
  }
  const settings = { evmVersion: 'cancun', optimizer: { enabled: true, runs: 55 }, libraries };
  const compiler_input = { language: 'Solidity', sources: { [entry]: { content } }, settings };
  const declaration = {
    address,
    block_number: receipt.block_number,
    block_hash: receipt.block_hash,
    version: '1',
    previous_revision: 0,
    description: 'Voice',
    compiler_version: artifact.compiler,
    artifact_hash: artifact.artifact_hash,
    constructor_args: [67],
    compiler_input,
    runtime_code: await rpc('eth_getCode', [address, 'latest']),
  };
  const retain = ['--retain-private', '--evidence', dbPath];
  const verify = [
    '--address',
    address,
    '--entry',
    entry,
    '--contract',
    contract,
    '--evidence',
    dbPath,
    '--tx-hash',
  ];
  run('put', retain, declaration);
  const result = run('verify', [...verify, tx_hash]);
  assert.equal(result.status, 'deployment_reproduced');
  assert.equal(result.initcode_hash, keccak256(tx.data));
  assert.equal(result.code_hash, keccak256(declaration.runtime_code));
  assert.equal(result.immutable_fields, 1);
  assert.equal(result.catalogue_abi_matches, true);
  assert.equal(result.artifact_hash, artifact.artifact_hash);
  assert.match(run('verify', [...verify, toBeHex(123, 32)], undefined, false), /indexed/);
  run('put', retain, { ...declaration, previous_revision: 1, constructor_args: [68] });
  assert.match(run('verify', [...verify, tx_hash], undefined, false), /Creation input/);
  run('put', retain, {
    ...declaration,
    previous_revision: 2,
    compiler_input: undefined,
    sources: { [entry]: content },
    settings: { ...settings, libraries: undefined },
    libraries: { [entry]: { Offset: toBeHex(0x3456, 20) } },
  });
  assert.match(run('verify', [...verify, tx_hash], undefined, false), /Artifact/);
  svc.db.prepare("UPDATE evm_executions SET return_data='0x00' WHERE tx_hash=?").run(tx_hash);
  assert.match(run('verify', [...verify, tx_hash, '--revision', '1'], undefined, false), /runtime/);
});
