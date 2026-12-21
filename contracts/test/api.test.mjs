import test from 'node:test';
import { nativeServer } from './native-server.mjs';
import assert from 'node:assert/strict';
import { randomBytes } from 'node:crypto';
import { mkdirSync, mkdtempSync, realpathSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { tmpdir } from 'node:os';
import { createServer } from 'node:http';
import { Wallet, Interface, keccak256, toQuantity, hexlify } from 'ethers';
import { chainId, nodeHTTP } from './node.mjs';
import { rpcFor, localURL, pinned } from '../src/rpc.mjs';
import { serverFor } from '../src/server.mjs';

const native = Boolean(process.env.DCN_NATIVE_TEST_BINARY);
const key = hexlify(randomBytes(32));
const version = '0.8.29';
const source = `// SPDX-License-Identifier: MIT
pragma solidity 0.8.29;
contract Store {
    address public source;
    string public label;
    event Changed(address indexed next);
    struct Row {string text; bool ok;}
    Row[] public rows;
    constructor(string memory title,address origin) payable { label=title; select(origin); }
    function select(address next) public {source=next;emit Changed(next);}
    function add(Row memory x) external {rows.push(x);}
    function list() external view returns(Row[] memory) {return rows;}
    function context() external payable returns(address,uint256){return (msg.sender,msg.value);}
    function fail() external pure {revert("not available");}
    receive() external payable {}
}`;
const build = { sources: { 'Store.sol': source }, entry: 'Store.sol', contract: 'Store', compiler: version };

async function listen(server) {
  await new Promise((ok, fail) => server.once('error', fail).listen(0, '127.0.0.1', ok));
  return 'http://127.0.0.1:' + server.address().port;
}
async function fixture(t, config = {}) {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-local-'));
  const network = await nodeHTTP();
  const wallet = Wallet.createRandom();
  const rpc = rpcFor(network.url);
  await rpc('hardhat_setBalance', [wallet.address, toQuantity(10n ** 20n)]);
  let app, root;
  const restart = async () => {
    if (app) await app.close();
    if (native) {
      app = await nativeServer(dir, network.url, key, config);
      root = app.root;
      return;
    }
    app = await serverFor({ chainId, rpc, key, dbPath: join(dir, 'local.sqlite'), interval: 0, ...config });
    root = await listen(app.server);
  };
  t.after(async () => {
    await app?.close();
    await network.close();
    rmSync(dir, { recursive: true, force: true });
  });
  await restart();
  async function request(path, data, status = 200, headers = {}) {
    const response = await fetch(root + '/chain/contracts' + path, {
      headers: { 'X-DCN-Contracts-Key': key, 'Content-Type': 'application/json', ...headers },
      ...(data === undefined ? {} : { method: 'POST', body: JSON.stringify(data) }),
    });
    const result = await response.json();
    assert.equal(response.status, status, JSON.stringify(result).slice(0, 320));
    return result;
  }
  const prepare = (tx, status) =>
    request('/prepare', { chain_id: chainId, from: wallet.address, ...tx }, status);
  async function sign({ transaction: tx }, override = {}) {
    return wallet.signTransaction({
      type: tx.type,
      chainId: tx.chain_id,
      to: tx.to,
      data: tx.data,
      nonce: tx.nonce,
      gasLimit: tx.gas_limit,
      maxFeePerGas: tx.max_fee_per_gas,
      maxPriorityFeePerGas: tx.max_priority_fee_per_gas,
      value: tx.value,
      ...override,
    });
  }
  async function submit(tx) {
    const p = await prepare(tx);
    const raw_tx = await sign(p);
    const sent = await request('/send', { id: p.id, raw_tx });
    assert.equal(sent.tx_hash, keccak256(raw_tx));
    return request('/confirm', { id: p.id, tx_hash: sent.tx_hash });
  }
  return {
    request,
    submit,
    sign,
    prepare,
    rpc,
    restart,
    wallet,
    get root() {
      return root;
    },
  };
}

test('loopback gateway keeps existing PT route, strips service key, rejects bad inputs', async (t) => {
  const pt = createServer((req, res) => {
    assert.equal(req.url, '/execute?mode=1');
    assert.equal(req.headers.authorization, 'Bearer pt-test');
    assert.equal(req.headers['x-dcn-contracts-key'], undefined);
    res.writeHead(202, { 'Content-Type': 'application/json' });
    req.pipe(res);
  });
  const ptURL = await listen(pt);
  t.after(() => pt.close());
  const { request, root } = await fixture(t, { ptURL });
  if (native) {
    const normal = await fetch(root + '/version');
    const alias = await fetch(root + '/chain/version');
    assert.equal(normal.status, 200);
    assert.deepEqual(await normal.json(), await alias.json());
  } else {
  const old = await fetch(root + '/chain/execute?mode=1', {
    method: 'POST',
    headers: { Authorization: 'Bearer pt-test', 'X-DCN-Contracts-Key': key },
    body: '{"example":true}',
  });
  assert.equal(old.status, 202);
  assert.deepEqual(await old.json(), { example: true });
  }
  await request('/health', undefined, 401, { 'X-DCN-Contracts-Key': 'wrong' });
  assert.equal((await request('/health')).chain_id, chainId);
  await request('/compile', {}, 415, { 'Content-Type': 'text/plain' });
  await request('/call', { chain_id: 1, to: Wallet.createRandom().address, data: '0x' }, 400);
  await request('/deployments?chain_id=31337&limit=1&limit=2', undefined, 400);
  await request('/deployments?chain_id=31337&offset=-1', undefined, 400);
  await request('/deployments?chain_id=31337&limit=0', undefined, 400);
  await request('/compile', { sources: { 'X.sol': 'x'.repeat(2100000) } }, 413);
  await request('/does-not-exist?chain_id=31337', undefined, 404);
  assert.throws(() => localURL('https://invalid.example', 'URL'));
});

test('native ETH value, raw and typed writes, tuple arrays, persisted catalogue and independent graph history', async (t) => {
  const { wallet, request, submit, rpc, restart, prepare } = await fixture(t);
  const { abi, bytecode } = await request('/compile', build);
  const origin = Wallet.createRandom().address;
  const dep = { role: 'source', getter: 'source()', event: 'Changed(address)', field: 'next' };
  const spec = {
    kind: 'deploy',
    name: 'Test β',
    abi,
    bytecode,
    args: ['Łódź', origin],
    value: '3',
    dependencies: [dep],
  };
  await prepare({ ...spec, dependencies: [dep, dep] }, 400);
  const receipt = await submit(spec);
  assert.equal(receipt.status, 'mined');
  const to = receipt.contract_address;
  assert.equal(BigInt(await rpc('eth_getBalance', [to, 'latest'])), 3n);
  const call = (query, status) => request('/call', { chain_id: chainId, to, ...query }, status);
  assert.deepEqual((await call({ method: 'label' })).result, ['Łódź']);
  assert.deepEqual((await call({ method: 'context', from: wallet.address, value: '17' })).result, [
    wallet.address,
    '17',
  ]);
  await call({ method: 'fail' }, 422);
  await call({ method: 'label', data: '0x' }, 400);
  await call({ method: 'label', to: wallet.address, abi }, 404);
  await call({ method: 'label', value: '-2' }, 400);
  const args = [['Zażółć', true]];
  await call({ method: 'add', args: [['Zażółć', 'false']] }, 400);
  await call({ method: 'add', args: [{ text: 'Zażółć', ok: false }] });
  await call({ method: 'add', args });
  assert.deepEqual((await call({ method: 'list' })).result, [[]]);
  await submit({ kind: 'write', to, abi, method: 'add', args });
  assert.deepEqual((await call({ method: 'list' })).result, [args]);
  const data = new Interface(abi).encodeFunctionData('select', [wallet.address]);
  const update = await submit({ kind: 'write', to, data });
  assert.equal(update.logs.length, 1);
  assert.equal((await call({ data: '0x' })).return_data, '0x');
  await submit({ kind: 'write', to, data: '0x', value: '55' });
  assert.equal(BigInt(await rpc('eth_getBalance', [to, 'latest'])), 58n);
  await restart();
  const list = await request('/deployments?chain_id=31337&q=Test');
  assert.equal(list.total, 1);
  assert.equal(list.items[0].address, to);
  assert.equal((await request('/deployments?chain_id=31337&q_method=select&q_abi=address')).total, 1);
  assert.equal((await request('/deployments?chain_id=31337&q_method=select&q_abi=uint256')).total, 0);
  await request('/deployments?chain_id=31337&q_used=maybe', undefined, 400);
  assert.equal((await request('/deployments/' + to + '?chain_id=31337')).abi.length, abi.length);
  const prefix = '/dependencies/' + to + '?chain_id=31337';
  assert.deepEqual(
    (await request(prefix + '&history=true')).edges.map((e) => e.to),
    [origin.toLowerCase(), wallet.address.toLowerCase()]
  );
  assert.equal(
    (await request(prefix + '&at_block=' + receipt.block_number)).edges[0].to,
    origin.toLowerCase()
  );
  assert.equal(
    (await request('/dependencies/' + wallet.address + '?chain_id=31337&direction=in')).edges[0].from,
    to
  );
  assert.equal((await request('/watch?chain_id=31337')).tracked, 1);
});

test('checks sender and signed payload, replays safely, accepts external broadcast after finality', async (t) => {
  const { prepare, request, sign, rpc } = await fixture(t, { confirmations: 1 });
  const { abi, bytecode } = await request('/compile', build);
  const spec = {
    kind: 'deploy',
    name: 'external',
    args: ['X', Wallet.createRandom().address],
    abi,
    bytecode,
  };
  const p = await prepare(spec);
  const id = p.id;
  await request('/send', { id, raw_tx: '0x12' }, 400);
  for (const override of [
    { chainId: 1 },
    { nonce: 19 },
    { data: '0x12' },
    { value: 1 },
    { gasLimit: 1000000 },
  ]) {
    await request('/send', { id, raw_tx: await sign(p, override) }, 409);
  }
  const raw_tx = await sign(p);
  const tx_hash = await rpc('eth_sendRawTransaction', [raw_tx]);
  assert.equal((await request('/confirm', { id, tx_hash })).status, 'included');
  await rpc('evm_mine', []);
  const confirmed = await request('/confirm', { id, tx_hash });
  assert.equal(confirmed.status, 'mined');
  assert.deepEqual(await request('/confirm', { id, tx_hash }), confirmed);
  assert.equal((await request('/send', { id, raw_tx })).tx_hash, tx_hash);
  await request('/confirm', { id, tx_hash: hexlify(randomBytes(32)) }, 409);
  const other = await prepare(spec);
  await request('/confirm', { id: other.id, tx_hash }, 409);
  assert.equal((await request('/deployments?chain_id=31337')).total, 1);
});

test('bounded traffic and canonical block fallback', async (t) => {
  const { request } = await fixture(t, { rpm: 1 });
  await request('/health');
  await request('/health', undefined, 429);
  const hash = hexlify(randomBytes(32));
  const unsupported = async (method, args) => {
    if (method === 'eth_getBlockByNumber') return { hash, number: '0x4' };
    if (typeof args.at(-1) === 'object') throw Object.assign(Error(), { rpcCode: -32602 });
    return '0x1234';
  };
  assert.equal(await pinned(unsupported, 'eth_call', [{}], { hash, number: 4 }), '0x1234');
  await assert.rejects(pinned(unsupported, 'eth_call', [{}], { hash: hexlify(randomBytes(32)), number: 4 }), {
    status: 409,
  });
});

test('after restart the watcher catches another account changing state without DCN', async (t) => {
  const { request, submit, rpc, restart } = await fixture(t, { interval: 200 });
  const { abi, bytecode } = await request('/compile', build);
  const old = Wallet.createRandom().address;
  const outsider = Wallet.createRandom();
  const { contract_address: to } = await submit({
    kind: 'deploy',
    name: 'Watched',
    abi,
    bytecode,
    args: ['A', old],
    dependencies: [{ role: 'source', getter: 'source()', event: 'Changed(address)', field: 'next' }],
  });
  await restart();
  const path = '/dependencies/' + to + '?chain_id=31337&history=true';
  assert.deepEqual(
    (await request(path)).edges.map((e) => e.to),
    [old.toLowerCase()]
  );
  await rpc('hardhat_setBalance', [outsider.address, toQuantity(10n ** 20n)]);
  const raw = await outsider.signTransaction({
    type: 2,
    chainId,
    nonce: 0,
    to,
    data: new Interface(abi).encodeFunctionData('select', [outsider.address]),
    gasLimit: 100000,
    maxFeePerGas: 10000000000n,
    maxPriorityFeePerGas: 1000000000n,
  });
  const txHash = await rpc('eth_sendRawTransaction', [raw]);
  let history;
  for (let n = 0; n < 40; n++) {
    history = (await request(path)).edges;
    if (history.length >= 2) break;
    await new Promise((resolve) => setTimeout(resolve, 100));
  }
  assert.deepEqual(
    history.map((e) => e.to),
    [old.toLowerCase(), outsider.address.toLowerCase()]
  );
  assert.equal(history[1].source, 'event');
  assert.equal(history[1].tx_hash, txHash);
  assert.equal((await request('/watch?chain_id=31337')).failed, 0);
});

test('accepts complete initcode from another compiler without ABI and raw read', async (t) => {
  const { request, submit, rpc } = await fixture(t);
  // Return runtime code that always returns 42.
  const bytecode = '0x600a600c600039600a6000f3602a60005260206000f3';
  const { contract_address: to } = await submit({
    kind: 'deploy',
    name: 'Opaque',
    abi: [],
    bytecode,
    value: '42',
  });
  assert.equal(BigInt(await rpc('eth_getBalance', [to, 'latest'])), 42n);
  const read = await request('/call', { chain_id: chainId, to, data: '0xaabbccdd' });
  assert.equal(BigInt(read.return_data), 42n);
  assert.deepEqual(read.result, []);
});

test('follow backfills an outside deployment, never claims ownership and rejects conflicting rules atomically', async (t) => {
  const { request, rpc, wallet, restart } = await fixture(t);
  const { abi, bytecode } = await request('/compile', build);
  const iface = new Interface(abi);
  const initial = Wallet.createRandom().address;
  const external = async (nonce, data, to) => {
    const signed = await wallet.signTransaction({
      to,
      nonce,
      data,
      chainId,
      type: 2,
      gasLimit: 2000000,
      maxPriorityFeePerGas: 1000000000n,
      maxFeePerGas: 10000000000n,
    });
    const tx = await rpc('eth_sendRawTransaction', [signed]);
    return rpc('eth_getTransactionReceipt', [tx]);
  };
  const creation = await external(0, bytecode + iface.encodeDeploy(['outside', initial]).slice(2));
  const address = creation.contractAddress;
  const from_block = Number(creation.blockNumber);
  await external(1, iface.encodeFunctionData('select', [wallet.address]), address);
  const role = { role: 'source', event: 'Changed(address)', field: 'next' };
  const follow = { chain_id: chainId, address, from_block, abi, dependencies: [role] };
  await request('/follow', { ...follow, from_block: 0 }, 404);
  await request('/follow', { ...follow, from_block: 3 }, 400);
  await request('/follow', { ...follow, dependencies: [] }, 400);
  await request('/follow', { ...follow, dependencies: [{ ...role, address: initial }] }, 400);
  const status = await request('/follow', follow);
  assert.match(status.roles[0].start_hash, /^0x[0-9a-f]{64}$/);
  assert.deepEqual(status.roles, [
    {
      role: 'source',
      version: 1,
      from_block,
      indexed_through: 2,
      failed: false,
      disabled: false,
      start_hash: status.roles[0].start_hash,
    },
  ]);
  assert.equal((await request('/deployments?chain_id=31337')).total, 0);
  assert.deepEqual(
    (await request('/dependencies/' + address + '?chain_id=31337&history=true')).edges.map((e) => e.to),
    [initial.toLowerCase(), wallet.address.toLowerCase()]
  );
  await restart();
  assert.deepEqual(await request('/follow', follow), status);
  await request('/follow', { ...follow, from_block: 2 }, 409);
  await request(
    '/follow',
    {
      ...follow,
      dependencies: [
        { ...role, role: 'other' },
        { role: 'source', getter: 'source()' },
      ],
    },
    409
  );
  assert.deepEqual(await request('/watch?chain_id=31337&address=' + address), status);
  assert.equal((await request('/watch?chain_id=31337&address=' + initial)).tracked, 0);
});

test('HTTP analysis routes guard the network, read-only simulation and filtered evidence after re-inclusion', async (t) => {
  const { request, rpc, sign, prepare, restart } = await fixture(t);
  const chain = { chain_id: chainId };
  const base = '?chain_id=' + chainId;
  await request('/index', chain, 401, { 'X-DCN-Contracts-Key': 'other' });
  await request('/index', { chain_id: 1 }, 400);
  await request('/index', { ...chain, max_blocks: 0 }, 400);
  await request('/index', { ...chain, max_blocks: 129 }, 400);
  await request('/index', { ...chain, rpc: 'not-allowed' }, 400);
  await request('/index' + base + '&strict=false', undefined, 400);
  await request('/execution' + base + '&tx_hash=0x00', undefined, 400);
  const p = await prepare({
    kind: 'deploy',
    name: 'Value',
    abi: [],
    bytecode: '0x600a600c600039600a6000f3602a60005260206000f3',
  });
  const raw = await sign(p);
  const fork = await rpc('evm_snapshot', []);
  const tx_hash = await rpc('eth_sendRawTransaction', [raw]);
  const initial = await request('/confirm', { id: p.id, tx_hash });
  const address = initial.contract_address;
  const incoming = '/observations/' + address + base + '&direction=in';
  const details = '/execution' + base + '&tx_hash=' + tx_hash;
  await request(incoming + '&strict=true', undefined, 409);
  await request(incoming + '&limit=201', undefined, 400);
  await request(incoming + '&kind=unexpected', undefined, 400);
  await request(incoming + '&strict=yes', undefined, 400);
  await request(incoming + '&direction=in', undefined, 400);
  await request(incoming + '&from_block=2&to_block=1', undefined, 400);
  await request(details, undefined, 404);
  assert.equal((await request('/index', chain)).transactions, 1);
  assert.equal((await request(incoming + '&strict=true')).items[0].frame.op, 'CREATE');
  const before = await request(details);
  assert.equal(before.block_number, initial.block_number);
  await request('/simulate', { ...chain, to: address, data: '0x', method: 'get()' }, 400);
  const simulation = await request('/simulate', { ...chain, to: address, data: '0x' });
  assert.equal(simulation.simulated, true);
  assert.equal(BigInt(simulation.return_data), 42n);
  assert.equal(simulation.frames[0].from, '0x' + '0'.repeat(40));
  assert.equal(
    (await request('/discover', { ...chain, address })).code_hash,
    (await request('/deployments/' + address + base)).code_hash
  );
  assert.equal((await request('/index' + base)).transactions, 1);
  await restart();
  assert.deepEqual(await request(details), before);
  await rpc('evm_revert', [fork]);
  await rpc('evm_mine', []);
  assert.equal((await request('/index', chain)).transactions, 0);
  await request(details, undefined, 404);
  await request('/deployments/' + address + base, undefined, 404);
  assert.equal((await request(incoming + '&strict=true')).total, 0);
  assert.equal(await rpc('eth_sendRawTransaction', [raw]), tx_hash);
  assert.equal((await request('/index', chain)).complete, true);
  const after = await request(details);
  assert.equal(after.block_number, 2);
  assert.notEqual(after.block_hash, before.block_hash);
  assert.equal((await request('/deployments/' + address + base)).block_hash, after.block_hash);
  assert.equal((await request(incoming + '&strict=true')).total, 1);
});

test('timer indexes third-party transactions without any manual indexing or confirmation', async (t) => {
  const { request, rpc } = await fixture(t, { interval: 200, confirmations: 1 });
  const outsider = Wallet.createRandom();
  const to = Wallet.createRandom().address;
  await rpc('hardhat_setBalance', [outsider.address, toQuantity(10n ** 20n)]);
  const raw = await outsider.signTransaction({
    to,
    nonce: 0,
    chainId,
    type: 2,
    gasLimit: 21000,
    value: 42,
    maxPriorityFeePerGas: 1000000000n,
    maxFeePerGas: 10000000000n,
  });
  const tx = await rpc('eth_sendRawTransaction', [raw]);
  const path = '/execution?chain_id=31337&tx_hash=' + tx;
  await new Promise((resolve) => setTimeout(resolve, 250));
  await request(path, undefined, 404);
  await rpc('evm_mine', []);
  for (let n = 0; n < 40; n++) {
    if ((await request('/index?chain_id=31337')).transactions === 1) break;
    await new Promise((resolve) => setTimeout(resolve, 100));
  }
  assert.equal((await request(path)).frames[0].to, to.toLowerCase());
});

if (native) {
  test('C++ reopens a Node ledger and recovery journal without reserving a second nonce', async (t) => {
    const dir = realpathSync(mkdtempSync(join(tmpdir(), 'dcn-resume-')));
    const network = await nodeHTTP();
    let app;
    t.after(async () => {
      await app?.close();
      await network.close();
      rmSync(dir, { recursive: true, force: true });
    });
    const from = Wallet.createRandom().address;
    const rpc = rpcFor(network.url);
    await rpc('hardhat_setBalance', [from, toQuantity(10n ** 20n)]);
    const db = join(dir, 'db');
    mkdirSync(db, { mode: 0o700 });
    const opts = {
      key, rpc, chainId, dbPath: join(db, 'contracts.sqlite'), journalDir: join(db, 'journal'), interval: 0,
    };
    const intent = {
      kind: 'deploy', chain_id: chainId, name: 'Resume', from, bytecode: '0x60006000f3', abi: [],
      idempotency_key: 'resume-existing-001',
    };
    app = await serverFor(opts);
    const proposal = await app.svc.prepare(intent);
    await app.close();
    app = undefined;
    app = await nativeServer(dir, network.url, key);
    const prepare = async (tx) => {
      const response = await fetch(app.root + '/chain/contracts/prepare', {
        headers: { 'X-DCN-Contracts-Key': key, 'Content-Type': 'application/json' },
        method: 'POST', body: JSON.stringify(tx),
      });
      const result = await response.json();
      assert.equal(response.status, 200, JSON.stringify(result).slice(0, 320));
      return result;
    };
    assert.deepEqual(await prepare(intent), proposal);
    const second = { ...intent, from: Wallet.createRandom().address, idempotency_key: 'resume-existing-002' };
    await rpc('hardhat_setBalance', [second.from, toQuantity(10n ** 20n)]);
    const nativeProposal = await prepare(second);
    await app.close();
    app = undefined;
    app = await serverFor(opts);
    assert.deepEqual(await app.svc.prepare(second), nativeProposal);
  });

  test('C++ and the reference compiler return the same four Solidity artifacts', async (t) => {
    const { request } = await fixture(t);
    const { compile } = await import('../src/compile.mjs');
    for (const compiler of ['0.8.26', '0.8.28', '0.8.29', '0.8.30']) {
      const input = { ...build, sources: { 'Store.sol': source.replace(version, compiler) }, compiler };
      // Compare wire values. JSON does not retain the prototype of the source map.
      const expected = JSON.parse(JSON.stringify(await compile(input)));
      assert.deepEqual(await request('/compile', input), expected);
    }
  });
}
