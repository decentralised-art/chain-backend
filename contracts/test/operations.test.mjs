import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, writeFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { tmpdir } from 'node:os';
import { once } from 'node:events';
import { Wallet, toQuantity, randomBytes, hexlify } from 'ethers';
import { serverFor } from '../src/server.mjs';
import { snapshot } from '../src/storage.mjs';
import { projectOptions, pinInventory } from '../src/projects.mjs';
import { nodeFixture, nodeHTTP, chainId } from './node.mjs';
import { rpcFor } from '../src/rpc.mjs';

const key = () => hexlify(randomBytes(24));
function directory(t) {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-ops-'));
  t.after(() => rmSync(dir, { recursive: true, force: true }));
  return dir;
}
async function requestFor(app, secret) {
  app.server.listen(0, '127.0.0.1');
  await once(app.server, 'listening');
  const url = 'http://127.0.0.1:' + app.server.address().port + '/chain/contracts/';
  return async (path, expected = 200, body, access = secret) => {
    const res = await fetch(url + path, {
      method: body ? 'POST' : 'GET',
      headers: { 'X-DCN-Contracts-Key': access, 'content-type': 'application/json' },
      body: body ? JSON.stringify(body) : undefined,
    });
    const data = await res.json();
    assert.equal(res.status, expected, JSON.stringify(data).slice(0, 200));
    if (expected === 200) assert.ok(res.headers.get('x-request-id'));
    return data;
  };
}
test('independent HTTP grants, service pause, rotation, scoped sender, and durable restore', async (t) => {
  const dir = directory(t),
    dbPath = join(dir, 'project.sqlite'),
    file = join(dir, 'switch');
  const rpc = await nodeFixture(),
    owner = Wallet.createRandom(),
    other = Wallet.createRandom();
  await rpc('hardhat_setBalance', [owner.address, toQuantity(10n ** 20n)]);
  const read = key(),
    write = key(),
    admin = key(),
    alt = key();
  const config = {
    rpc,
    chainId,
    dbPath,
    project: 'studio',
    interval: 0,
    credentials: [
      { key: read, scopes: ['read'] },
      { key: write, scopes: ['prepare', 'send', 'confirm'] },
      { key: admin, scopes: ['admin'] },
    ],
    allowedSenders: [owner.address],
    stopFile: file,
    compiler: 'off',
  };
  await assert.rejects(
    serverFor({ ...config, compiler: 'container', compilerImage: 'worker:latest' }),
    /compiler configuration/
  );
  await assert.rejects(
    serverFor({ ...config, compiler: 'local', chainId: 12345, relay: false }),
    /compilation is restricted/
  );
  const service = await serverFor(config);
  let saved;
  const prepared = {
    kind: 'deploy',
    name: 'Test',
    chain_id: chainId,
    abi: [],
    from: owner.address,
    bytecode: '0x60006000f3',
    idempotency_key: 'sample-owner-001',
  };
  try {
    const req = await requestFor(service, read);
    await assert.rejects(serverFor(config), /Writer already/);
    await req('prepare', 403, prepared);
    await req('compile', 403, {}, write);
    await req('metrics', 403);
    await req('watch', 403, {}, read);
    await req('prepare', 503, prepared, write);
    writeFileSync(file, 'enabled');
    await req('prepare', 403, { ...prepared, from: other.address }, write);
    saved = await req('prepare', 200, prepared, write);
    assert.equal((await req('prepare', 200, prepared, write)).id, saved.id);
    writeFileSync(file, 'paused');
    await req('send', 503, {}, write);
    assert.equal((await req('status', 200, { chain_id: chainId, id: saved.id }, write)).status, 'prepared');
    const metrics = await req('metrics', 200, undefined, admin);
    assert.equal(metrics.project, 'studio');
    assert.ok(metrics.rpc.eth_chainId.calls > 0);
    assert.ok(metrics.operations['POST prepare'].calls > 0);
    assert.ok(!JSON.stringify(metrics).includes(write));
    snapshot(dbPath, join(dir, 'saved.sqlite'));
    assert.throws(() => snapshot(dbPath, join(dir, 'saved.sqlite')), /fresh destination/);
  } finally {
    await service.close();
  }
  const copy = join(dir, 'restored.sqlite');
  assert.equal(snapshot(join(dir, 'saved.sqlite'), copy).intents, 1);
  await assert.rejects(serverFor({ ...config, dbPath: copy, project: 'different' }), /Project or chain/);
  const restored = await serverFor({
    ...config,
    dbPath: copy,
    credentials: [{ key: alt, scopes: ['confirm', 'read'] }],
  });
  try {
    const req = await requestFor(restored, alt);
    await req('health', 401, undefined, read);
    const p = await req('status', 200, { chain_id: chainId, idempotency_key: prepared.idempotency_key });
    assert.deepEqual(p.proposal, saved);
  } finally {
    await restored.close();
  }
  const second = await serverFor({
    ...config,
    dbPath: join(dir, 'second.sqlite'),
    project: 'second',
    allowedSenders: [other.address],
    credentials: [{ key: alt, scopes: ['confirm'] }],
  });
  try {
    const req = await requestFor(second, alt);
    await req('status', 404, { chain_id: chainId, id: saved.id });
    await req('status', 401, { chain_id: chainId, id: saved.id }, write);
  } finally {
    await second.close();
  }
});
test('profile can be pinned to a different local EVM. Liveness is distinct from readiness', async () => {
  const id = 12345,
    raw = await nodeFixture(id),
    wallet = Wallet.createRandom(),
    to = Wallet.createRandom().address;
  await raw('hardhat_setBalance', [wallet.address, toQuantity(10n ** 20n)]);
  await raw('hardhat_setCode', [to, '0x602a60005260206000f3']);
  await raw('evm_mine');
  const tx_hash = await raw('eth_sendRawTransaction', [
    await wallet.signTransaction({
      chainId: id,
      type: 2,
      nonce: 0,
      gasLimit: 60000,
      maxFeePerGas: 10000000000n,
      maxPriorityFeePerGas: 1000000000n,
      to,
    }),
  ]);
  const receipt = await raw('eth_getTransactionReceipt', [tx_hash]);
  const profile = {
    format: 'structLogs-v1',
    genesis: (await raw('eth_getBlockByNumber', ['0x0', false])).hash,
    block: Number(receipt.blockNumber),
    block_hash: receipt.blockHash,
    tx_hash,
    to,
    data: '0x',
    output: await raw('eth_call', [{ to }, 'latest']),
  };
  await raw('evm_mine');
  const token = key();
  let offline = false;
  const rpc = (...args) => {
    if (offline) throw Error('offline');
    return raw(...args);
  };
  const config = { rpc, chainId: id, confirmations: 1, key: token, interval: 0, profile };
  await assert.rejects(serverFor({ ...config, profile: { ...profile, genesis: hexlify(randomBytes(32)) } }), {
    code: 'index_identity',
  });
  await assert.rejects(
    serverFor({ ...config, profile: { ...profile, output: '0x' } }),
    /Invalid historical call/
  );
  const service = await serverFor(config);
  try {
    const req = await requestFor(service, token);
    assert.equal((await req('index', 200, { chain_id: id })).complete, true);
    const info = await req('ready');
    assert.equal(info.ready, true);
    assert.equal(info.capabilities.analysis, true);
    assert.equal(info.unknown_submissions, 0);
    assert.equal(info.watch_lag, 0);
    assert.equal(info.capabilities.relay, false);
    await req('compile', 403, {});
    assert.equal((await req('simulate', 200, { chain_id: id, to, data: '0x' })).return_data, profile.output);
    assert.equal((await req('execution?chain_id=' + id + '&tx_hash=' + tx_hash)).success, true);
    offline = true;
    assert.equal((await req('health')).status, 'ok');
    assert.equal((await req('ready')).ready, false);
  } finally {
    await service.close();
  }
});
test('inventory rejects shared project and PT accounts, duplicate grants and overlapping ports', () => {
  const a = Wallet.createRandom().address,
    b = Wallet.createRandom().address;
  const i = {
    chain_id: chainId,
    pt_senders: [],
    projects: [
      { project: 'A', port: 3001, senders: [a], access: [{ secret: 'DCN_KEY_A', scopes: ['read'] }] },
      { project: 'B', port: 3002, senders: [b], access: [{ secret: 'DCN_KEY_B', scopes: ['read'] }] },
    ],
  };
  const load = () =>
    projectOptions({ DCN_PROJECTS: JSON.stringify(i), DCN_PROJECT: 'A', DCN_KEY_A: key() }, chainId);
  assert.deepEqual(load().allowedSenders, [a]);
  i.pt_senders = [a];
  assert.throws(load, /Dedicated sender/);
  i.pt_senders = [];
  i.projects[1].senders = [a.toLowerCase()];
  assert.throws(load, /Dedicated sender/);
  i.projects[1].senders = [b];
  i.projects[1].port = 3001;
  assert.throws(load, /separate ports/);
  i.projects[1].port = 3002;
  i.projects[1].access[0].secret = 'DCN_KEY_A';
  assert.throws(load, /different secret/);
});
test('RPC bytes are measured by operation, and disk/transaction warnings survive reads', async () => {
  const node = await nodeHTTP();
  let service;
  try {
    const token = key();
    service = await serverFor({ rpc: rpcFor(node.url), chainId, key: token, interval: 0 });
    const req = await requestFor(service, token);
    await req('index?chain_id=31337');
    const metrics = await req('metrics');
    assert.ok(metrics.rpc.eth_chainId.bytes > 0);
    assert.ok(metrics.operations['GET index'].bytes > 0);
    service.svc.db.exec(`INSERT INTO evm_intents VALUES('synthetic',31337,0,'{}',NULL);
     INSERT INTO evm_outcomes VALUES ('synthetic','unknown',NULL,unixepoch()-3600)`);
    for (let i = 0; i < 2; i++) {
      const readiness = await req('ready');
      assert.equal(readiness.ready, false);
      assert.equal(readiness.unknown_submissions, 1);
      assert.ok(readiness.alerts.includes('unknown_submission'));
    }
  } finally {
    await service?.close();
    await node.close();
  }
});
test('a control node mismatch blocks preparation, alerts and recovers without automatic switching', async () => {
  const token = key(),
    rpc = await nodeFixture(),
    from = Wallet.createRandom().address;
  await rpc('hardhat_setBalance', [from, toQuantity(10n ** 20n)]);
  await rpc('evm_mine', []);
  let conflict = false,
    down = false;
  const reference = async (method, args) => {
    if (down) throw Error('offline');
    const res = await rpc(method, args);
    return conflict && method === 'eth_getBlockByNumber' && args[0] === '0x1'
      ? { ...res, hash: hexlify(randomBytes(32)) }
      : res;
  };
  const svc = await serverFor({ rpc, reference, chainId, key: token, interval: 0 });
  try {
    const req = await requestFor(svc, token);
    const payload = {
      kind: 'deploy',
      name: 'Test',
      chain_id: chainId,
      abi: [],
      from,
      bytecode: '0x60006000f3',
      idempotency_key: 'reference-test-001',
    };
    conflict = true;
    assert.equal((await req('ready')).reason, 'provider_disagreement');
    assert.equal((await req('prepare', 503, payload)).code, 'provider_disagreement');
    conflict = false;
    down = true;
    assert.equal((await req('ready')).reason, 'reference_unavailable');
    down = false;
    assert.equal((await req('prepare', 200, payload)).transaction.nonce, 0);
  } finally {
    await svc.close();
  }
});
test('persistent HTTP service writes history off the request thread, then reopens it', async (t) => {
  const node = await nodeHTTP(),
    dir = directory(t);
  const token = key(),
    config = {
      key: token,
      dbPath: join(dir, 'project.sqlite'),
      rpcURL: node.url,
      rpc: rpcFor(node.url),
      chainId,
      interval: 0,
    };
  try {
    await node.rpc('evm_mine', []);
    const first = await serverFor(config);
    try {
      const req = await requestFor(first, token);
      assert.equal((await req('index', 200, { chain_id: chainId })).indexed_through, 1);
      const report = await req('metrics');
      assert.ok(report.index_worker.calls > 0);
      assert.ok(report.index_worker.bytes > 0);
    } finally {
      await first.close();
    }
    const second = await serverFor(config);
    try {
      const req = await requestFor(second, token);
      assert.equal((await req('index?chain_id=31337')).complete, true);
    } finally {
      await second.close();
    }
  } finally {
    await node.close();
  }
});
test('conflicting account inventories fail even across separate project files and sequential restarts', async (t) => {
  const root = directory(t),
    sender = Wallet.createRandom().address;
  const config = (project, port) =>
    projectOptions(
      {
        DCN_PROJECT: project,
        DCN_PROJECTS: JSON.stringify({
          chain_id: chainId,
          projects: [{ project, senders: [sender], port, access: [] }],
        }),
      },
      chainId
    );
  const a = config('one', 8000),
    b = config('two', 8001);
  pinInventory(root, chainId, a.assignment);
  pinInventory(root, chainId, a.assignment);
  assert.throws(() => pinInventory(root, chainId, b.assignment), /inventory differs/);
  const rpc = await nodeFixture(),
    common = { chainId, rpc, key: key(), interval: 0 };
  const first = await serverFor({ ...common, project: 'one', allowedSenders: a.allowedSenders });
  try {
    await assert.rejects(
      serverFor({ ...common, project: 'two', allowedSenders: b.allowedSenders }),
      /already reserved/
    );
    await assert.rejects(serverFor({ ...common, project: 'pt', ptSenders: [sender] }), /already reserved/);
  } finally {
    await first.close();
  }
  const recovered = await serverFor({ ...common, project: 'one', allowedSenders: a.allowedSenders });
  await recovered.close();
});
test('live pre-sign check can reject a changed balance and a consumed nonce without submitting', async (t) => {
  const rpc = await nodeFixture(),
    from = Wallet.createRandom().address,
    token = key(),
    funds = toQuantity(10n ** 20n);
  await rpc('hardhat_setBalance', [from, funds]);
  const app = await serverFor({ rpc, chainId, key: token, interval: 0 });
  t.after(() => app.close());
  const call = await requestFor(app, token);
  const proposal = await call('prepare', 200, {
    chain_id: chainId,
    kind: 'deploy',
    from,
    abi: [],
    name: 'x',
    bytecode: '0x60006000f3',
  });
  const request = { chain_id: chainId, id: proposal.id, preflight: true };
  const verified = await call('status', 200, request);
  assert.equal(verified.preflight, true);
  assert.deepEqual(verified.proposal, proposal);
  await rpc('hardhat_setBalance', [from, '0x0']);
  assert.equal((await call('status', 409, request)).code, 'insufficient_funds');
  await rpc('hardhat_setBalance', [from, funds]);
  await rpc('hardhat_setNonce', [from, '0x1']);
  assert.equal((await call('status', 409, request)).code, 'nonce_used');
  assert.equal((await call('status', 200, { chain_id: chainId, id: proposal.id })).attempts, 0);
});
