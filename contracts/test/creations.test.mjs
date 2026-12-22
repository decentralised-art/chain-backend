import test from 'node:test';
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { once } from 'node:events';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { Wallet, hexlify, randomBytes, toQuantity, toBeHex } from 'ethers';
import { nodeFixture, chainId } from './node.mjs';
import { serverFor } from '../src/server.mjs';

test('creation search joins external calls to the matching public declaration and keeps the project catalogue local', async (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-external-'));
  let service;
  t.after(async () => {
    await service?.close();
    rmSync(dir, { recursive: true, force: true });
  });
  const rpc = await nodeFixture(),
    account = Wallet.createRandom(),
    key = hexlify(randomBytes(32));
  await rpc('hardhat_setBalance', [account.address, toQuantity(10n ** 20n)]);
  let nonce = 0;
  async function send(to, data) {
    const raw = await account.signTransaction({
      to,
      data,
      nonce: nonce++,
      chainId,
      type: 2,
      gasLimit: 200000,
      maxFeePerGas: 10000000000n,
      maxPriorityFeePerGas: 1000000000n,
    });
    const tx = await rpc('eth_sendRawTransaction', [raw]);
    return rpc('eth_getTransactionReceipt', [tx]);
  }

  // Both deployments and the later method invocation bypass the DCN catalogue.
  const bytecode = '0x6001600c60003960016000f300';
  const deployment = await send(null, bytecode);
  const unused = await send(null, bytecode);
  const address = deployment.contractAddress;
  const selector = '0x12345678';
  await send(address, selector + '00000000');

  const metadataPath = join(dir, 'private.sqlite'),
    project = 'ensemble';
  const metadataCli = fileURLToPath(new URL('../scripts/metadata.mjs', import.meta.url));
  const privateData = 'PRIVATE_CONTENT_NEVER_EXPOSE';
  const declaration = {
    address,
    block_number: Number(deployment.blockNumber),
    block_hash: deployment.blockHash,
    description: 'First description',
    runtime_code: '0x00',
    compiler_version: '0.8.30',
    compiler_input: {
      language: 'Solidity',
      sources: { 'X.sol': { content: '// ' + privateData } },
      settings: {},
    },
    constructor_args: [privateData],
  };
  function put(version, previous_revision, extra = {}) {
    const result = spawnSync(
      process.execPath,
      [
        metadataCli,
        'put',
        '--db',
        metadataPath,
        '--project',
        project,
        '--chain-id',
        String(chainId),
        '--retain-private',
      ],
      {
        encoding: 'utf8',
        env: { NODE_NO_WARNINGS: '1' },
        input: JSON.stringify({ ...declaration, version, previous_revision, ...extra }),
      },
    );
    assert.equal(result.status, 0, result.stderr);
    return JSON.parse(result.stdout);
  }
  const first = put('1.0', 0);
  const config = { rpc, chainId, key, project, metadataPath, interval: 0, relay: false, compiler: 'off' };
  await assert.rejects(serverFor({ ...config, project: 'wrong-project' }), /Wrong metadata scope/);
  service = await serverFor(config);
  service.server.listen(0, '127.0.0.1');
  await once(service.server, 'listening');
  const base = 'http://127.0.0.1:' + service.server.address().port + '/chain/contracts/';
  async function request(path, expected = 200, body) {
    const res = await fetch(base + path, {
      method: body ? 'POST' : 'GET',
      redirect: 'error',
      headers: { 'X-DCN-Contracts-Key': key, 'X-DCN-Project': project, 'content-type': 'application/json' },
      body: body ? JSON.stringify(body) : undefined,
      signal: AbortSignal.timeout(5000),
    });
    const text = await res.text();
    assert.doesNotMatch(
      text,
      /PRIVATE_CONTENT_NEVER_EXPOSE|private_payload|compiler_input|constructor_args|runtime_code/,
    );
    const data = JSON.parse(text);
    assert.equal(res.status, expected, data.code);
    return data;
  }
  const query = 'creations?chain_id=' + chainId + '&strict=true';
  await request(query + '&used=true', 409);
  assert.equal((await request('index', 200, { chain_id: chainId })).complete, true);
  const used = await request(query + '&used=true');
  assert.equal(used.items.length, 1);
  const entry = used.items[0];
  assert.equal(entry.address, address);
  assert.equal(entry.source, 'execution_index');
  assert.equal(entry.selector, null);
  assert.equal(entry.used, true);
  assert.deepEqual(entry.metadata, {
    source: 'operator_declared',
    description: 'First description',
    version: '1.0',
    revision: 1,
    digest: first.digest,
  });
  const neverUsed = await request(query + '&used=false');
  assert.equal(neverUsed.items.length, 1);
  assert.equal(neverUsed.items[0].address, unused.contractAddress);
  assert.equal(neverUsed.items[0].metadata, undefined);

  const second = put('2.0', 1, { description: 'Public annotation' });
  put('3.0', 2, { block_hash: toBeHex(1, 32), description: 'Different fork' });
  const byMethod = query + '&selector=' + selector;
  for (const suffix of ['', '&selector_scope=usage&used=true']) {
    const page = await request(byMethod + suffix);
    assert.equal(page.items.length, 1);
    const item = page.items[0];
    assert.equal(item.matched_usage, true);
    assert.equal(item.address, address);
    assert.deepEqual(item.metadata, {
      source: 'operator_declared',
      revision: 2,
      version: '2.0',
      description: 'Public annotation',
      digest: second.digest,
    });
  }
  assert.equal((await request(byMethod + '&selector_scope=creation')).items.length, 0);
  await request(query + '&used=maybe', 400);
  await request(query + '&selector_scope=usage', 400);
  for (const filter of ['', '&q_used=true', '&q_used=false']) {
    const page = await request('deployments?chain_id=' + chainId + filter);
    assert.equal(page.total, 0);
    assert.deepEqual(page.items, []);
  }
});
