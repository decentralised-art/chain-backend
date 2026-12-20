import { randomBytes } from 'node:crypto';
import { DatabaseSync } from 'node:sqlite';
import { Transaction, getCreateAddress, hexlify, isHexString, keccak256 } from 'ethers';
import {
  abiOf,
  address,
  bytes,
  check,
  encode,
  fields,
  hash,
  integer,
  problem,
  text,
  uint,
} from './input.mjs';
import { header, number, pinned, quantity } from './rpc.mjs';
import { DependencyGraph, validateDependencies } from './graph.mjs';

const schema = `
PRAGMA journal_mode=WAL;
PRAGMA foreign_keys=ON;
PRAGMA busy_timeout=5000;
CREATE TABLE IF NOT EXISTS evm_intents (
  id TEXT PRIMARY KEY, chain_id INTEGER NOT NULL, expires_at INTEGER NOT NULL,
  payload TEXT NOT NULL, tx_hash TEXT UNIQUE
);
CREATE INDEX IF NOT EXISTS evm_nonce_leases ON evm_intents (
  chain_id, json_extract(payload,'$.transaction.from'), json_extract(payload,'$.transaction.nonce'), expires_at
);
CREATE TABLE IF NOT EXISTS evm_orphaned_deployments (
  position INTEGER PRIMARY KEY AUTOINCREMENT,
  chain_id INTEGER NOT NULL, tx_hash TEXT NOT NULL UNIQUE REFERENCES evm_intents(tx_hash)
);
CREATE TABLE IF NOT EXISTS evm_contracts (
  chain_id INTEGER NOT NULL, address TEXT NOT NULL, name TEXT NOT NULL, owner TEXT NOT NULL,
  tx_hash TEXT NOT NULL UNIQUE, block_number INTEGER NOT NULL, block_hash TEXT NOT NULL,
  code_hash TEXT NOT NULL, abi TEXT NOT NULL, dependencies TEXT NOT NULL,
  PRIMARY KEY(chain_id,address)
);
CREATE INDEX IF NOT EXISTS evm_contract_list ON evm_contracts(chain_id,block_number DESC,address);
`;
const MAX_BYTES = 131072;
const summary = 'chain_id,address,name,owner,tx_hash,block_number,block_hash,code_hash';
const now = () => Math.floor(Date.now() / 1000);
const lower = (x) => (x == null ? null : x.toLowerCase());

function calldata(b, abi) {
  if (b.data !== undefined) {
    check(!['method', 'args', 'abi'].some((k) => k in b), 'data and typed input are exclusive');
    return { data: b.data === '0x' ? b.data : bytes(b.data, MAX_BYTES) };
  }
  const iface = abiOf(abi);
  const item = encode(
    iface,
    b.method,
    b.args === undefined ? [] : b.args,
    uint(b.value === undefined ? '0' : b.value),
  );
  bytes(item.data, MAX_BYTES);
  return { ...item, iface };
}

// Do not infer publication authority from the receipt or a supplied hash.
function sameTransaction(expected, t) {
  const values = ['chain_id', 'nonce', 'value', 'gas_limit', 'max_fee_per_gas', 'max_priority_fee_per_gas'];
  if (
    Number(t.type) !== 2 ||
    lower(t.to) !== expected.to ||
    lower(t.from) !== expected.from ||
    lower(t.data) !== expected.data ||
    (t.access_list?.length ?? 0) !== 0 ||
    !values.every((k) => t[k] != null && BigInt(t[k]) === BigInt(expected[k]))
  ) {
    throw problem(409, 'transaction_mismatch', 'The transaction does not match the prepared intent');
  }
}

function rpcTransaction(t) {
  return {
    type: Number(t.type),
    chain_id: t.chainId,
    from: t.from,
    to: t.to,
    nonce: t.nonce,
    value: t.value,
    gas_limit: t.gas,
    data: t.input,
    max_fee_per_gas: t.maxFeePerGas,
    max_priority_fee_per_gas: t.maxPriorityFeePerGas,
    access_list: t.accessList,
  };
}

function signedTransaction(raw) {
  let tx;
  try {
    tx = Transaction.from(raw);
    if (!tx.isSigned() || !tx.from || !tx.hash || tx.serialized !== raw) throw Error();
  } catch {
    throw problem(400, 'bad_transaction', 'Expected a signed transaction in canonical encoding');
  }
  return {
    type: tx.type,
    chain_id: tx.chainId,
    from: tx.from,
    to: tx.to,
    nonce: tx.nonce,
    value: tx.value,
    gas_limit: tx.gasLimit,
    data: tx.data,
    max_fee_per_gas: tx.maxFeePerGas,
    max_priority_fee_per_gas: tx.maxPriorityFeePerGas,
    access_list: tx.accessList,
    hash: tx.hash,
  };
}

export class Contracts {
  #ledger = Promise.resolve();
  #verifiedCatalogue = false;

  constructor({ rpc, dbPath, chainId, genesisHash, confirmations = 0, ttl = 900, maxGas = 30000000 }) {
    this.chainId = integer(chainId, 'chain ID', 1);
    this.genesisHash = genesisHash === undefined ? undefined : hash(genesisHash, 'genesisHash');
    this.confirmations = integer(confirmations, 'confirmation depth', 0, 10000);
    this.ttl = integer(ttl, 'TTL', 1, 86400);
    this.maxGas = BigInt(integer(maxGas, 'gas ceiling', 21000, 1000000000));
    this.rpc = rpc;
    this.db = new DatabaseSync(dbPath);
    this.db.exec(schema);
    this.graph = new DependencyGraph(this.db, chainId, rpc);
  }

  close() {
    this.db.close();
  }

  async verifyChain() {
    if (number(await this.rpc('eth_chainId', [])) !== this.chainId)
      throw problem(503, 'wrong_network', 'RPC is not on the configured chain');
    if (this.genesisHash && (await header(this.rpc, 0)).hash !== this.genesisHash)
      throw problem(409, 'index_identity', 'RPC genesis hash differs from the configured chain');
  }

  assertChain(chain) {
    check(chain === this.chainId, 'chain_id differs from configured network', 'wrong_network');
  }

  async tip() {
    await this.verifyChain();
    return Math.max(0, number(await this.rpc('eth_blockNumber', [])) - this.confirmations);
  }

  #write(fn) {
    this.db.exec('BEGIN IMMEDIATE');
    try {
      fn();
      this.db.exec('COMMIT');
    } catch (error) {
      this.db.exec('ROLLBACK');
      throw error;
    }
  }

  // Serialize catalogue changes and scans without holding SQLite locks during RPC.
  #serialize(fn) {
    const job = this.#ledger.then(fn);
    this.#ledger = job.catch(() => {});
    return job;
  }

  sync() {
    return this.#serialize(async () => {
      const tip = await this.tip();
      await this.#reconcile(tip);
      return this.graph.sync(tip);
    });
  }

  follow(b) {
    return this.#serialize(() => this.#follow(b));
  }

  async #follow(b) {
    fields(b, ['chain_id', 'address', 'from_block', 'abi', 'dependencies']);
    this.assertChain(b.chain_id);
    const owner = address(b.address);
    const start = integer(b.from_block, 'from_block');
    validateDependencies(b.abi, b.dependencies);
    check(
      b.dependencies.length > 0 && b.dependencies.every((rule) => !('address' in rule)),
      'Follow requires dynamic dependencies without initial address declarations',
    );
    const tip = await this.tip();
    check(start <= tip, 'from_block exceeds confirmed tip');
    const anchor = await header(this.rpc, start);
    if ((await pinned(this.rpc, 'eth_getCode', [owner], anchor)) === '0x')
      throw problem(404, 'no_code', 'Address has no contract code at the starting block');
    await this.#reconcile(tip);
    this.#write(() => this.graph.register(owner, b.abi, b.dependencies, anchor));
    await this.graph.sync(tip);
    return this.graph.status(owner);
  }

  list({ q = '', limit = 25, offset = 0 }) {
    check(typeof q === 'string' && q.length <= 128, 'Invalid q');
    integer(limit, 'limit', 1, 100);
    integer(offset, 'offset');
    const where =
      ' FROM evm_contracts WHERE chain_id=? AND (instr(lower(name),lower(?)) OR instr(address,lower(?)))';
    const params = [this.chainId, q, q];
    const total = this.db.prepare('SELECT count(*) AS n' + where).get(...params).n;
    const items = this.db
      .prepare('SELECT ' + summary + where + ' ORDER BY block_number DESC,address LIMIT ? OFFSET ?')
      .all(...params, limit, offset);
    return { total, items };
  }

  deployment(to) {
    const row = this.db
      .prepare('SELECT * FROM evm_contracts WHERE chain_id=? AND address=?')
      .get(this.chainId, address(to));
    if (!row)
      throw problem(404, 'unknown_contract', 'No deployment here. Provide the ABI for a direct call.');
    return { ...row, abi: JSON.parse(row.abi), dependencies: JSON.parse(row.dependencies) };
  }

  async callContext(b) {
    fields(b, ['chain_id', 'to', 'data', 'abi', 'method', 'args', 'from', 'value', 'block']);
    this.assertChain(b.chain_id);
    const to = address(b.to);
    const abi = b.data === undefined && b.abi === undefined ? this.deployment(to).abi : b.abi;
    const { iface, fragment, data } = calldata(b, abi);
    const tx = { to, data, gas: quantity(this.maxGas) };
    if ('from' in b) tx.from = address(b.from);
    if ('value' in b) tx.value = quantity(uint(b.value));
    const tag = b.block === undefined ? 'latest' : b.block;
    if (!['latest', 'safe', 'finalized'].includes(tag)) integer(tag, 'block');
    await this.verifyChain();
    const block = await header(this.rpc, tag);
    const code = await pinned(this.rpc, 'eth_getCode', [to], block);
    if (code === '0x') throw problem(404, 'no_code', 'Address has no contract code at this block');
    return { tx, block, iface, fragment };
  }

  callResult({ tx: { to, data }, block, iface, fragment }, raw) {
    if (!isHexString(raw, true) || raw.length > 2 + MAX_BYTES * 2)
      throw problem(422, 'bad_return_data', 'Result invalid or exceeds 128 KiB');
    let result = [];
    if (iface) {
      try {
        result = iface.decodeFunctionResult(fragment, raw).toArray(true);
      } catch {
        throw problem(422, 'abi_mismatch', 'Return data did not match the ABI');
      }
    }
    return {
      chain_id: this.chainId,
      to,
      block_number: block.number,
      block_hash: block.hash,
      data,
      return_data: raw,
      result,
    };
  }

  async call(b) {
    const context = await this.callContext(b);
    const raw = await pinned(this.rpc, 'eth_call', [context.tx], context.block);
    return this.callResult(context, raw);
  }

  async prepare(b) {
    const common = ['kind', 'chain_id', 'from', 'abi', 'args', 'value'];
    const creation = b.kind === 'deploy';
    check(creation || b.kind === 'write', 'kind should be deploy or write');
    fields(b, common.concat(creation ? ['name', 'bytecode', 'dependencies'] : ['to', 'method', 'data']));
    this.assertChain(b.chain_id);
    const from = address(b.from);
    const value = uint(b.value === undefined ? '0' : b.value);
    let data,
      to = null,
      publication = null;
    if (creation) {
      const abi = abiOf(b.abi);
      const code = bytes(b.bytecode, MAX_BYTES, 'bytecode');
      const args = b.args === undefined ? [] : b.args;
      if (b.abi.length === 0) {
        check(Array.isArray(args) && args.length === 0, 'Complete initcode takes no separate arguments');
        data = code;
      } else {
        data = code + encode(abi, null, args, value, true).data.slice(2);
      }
      bytes(data, MAX_BYTES);
      const dependencies = b.dependencies === undefined ? [] : b.dependencies;
      validateDependencies(b.abi, dependencies);
      publication = { name: text(b.name, 'name'), abi: b.abi, dependencies };
    } else {
      to = address(b.to);
      data = calldata(b, b.abi).data;
    }
    await this.verifyChain();
    if (to && (await this.rpc('eth_getCode', [to, 'latest'])) === '0x')
      throw problem(404, 'no_code', 'No code at requested address');
    const tx = { from, ...(to ? { to } : {}), data, value: quantity(value) };
    const [gas, nonce, base, tip] = await Promise.all([
      this.rpc('eth_estimateGas', [tx]),
      this.rpc('eth_getTransactionCount', [from, 'pending']),
      this.rpc('eth_getBlockByNumber', ['latest', false]),
      this.rpc('eth_maxPriorityFeePerGas', []),
    ]);
    if (!base?.baseFeePerGas) throw problem(422, 'no_base_fee', 'This endpoint requires EIP-1559');
    const fee = 2n * BigInt(base.baseFeePerGas) + BigInt(tip);
    const ceiling = BigInt(base.gasLimit) < this.maxGas ? BigInt(base.gasLimit) : this.maxGas;
    if (BigInt(gas) > ceiling) throw problem(422, 'gas_limit', 'Estimated gas exceeds limit');
    const padded = (BigInt(gas) * 120n + 99n) / 100n;
    const limit = padded < ceiling ? padded : ceiling;
    const transaction = {
      type: 2,
      chain_id: this.chainId,
      from,
      to,
      data,
      value: value.toString(),
      nonce: number(nonce),
      gas_limit: limit.toString(),
      max_fee_per_gas: fee.toString(),
      max_priority_fee_per_gas: BigInt(tip).toString(),
    };
    const id = hexlify(randomBytes(32));
    let expires_at;
    // The intent is the lease. A write transaction protects the first available
    // nonce across multiple workers sharing this database, including after restart.
    this.#write(() => {
      const timestamp = now();
      expires_at = timestamp + this.ttl;
      this.db
        .prepare('DELETE FROM evm_intents WHERE chain_id=? AND expires_at < ? AND tx_hash IS NULL')
        .run(this.chainId, timestamp - 86400);
      const leases = this.db
        .prepare(
          `
        SELECT json_extract(payload,'$.transaction.nonce') AS nonce FROM evm_intents
        WHERE chain_id=? AND json_extract(payload,'$.transaction.from')=?
          AND json_extract(payload,'$.transaction.nonce')>=? AND expires_at>?
        ORDER BY nonce
      `,
        )
        .all(this.chainId, from, transaction.nonce, timestamp);
      for (const lease of leases) {
        if (lease.nonce > transaction.nonce) break;
        if (lease.nonce === transaction.nonce) transaction.nonce++;
      }
      integer(transaction.nonce, 'nonce');
      this.db
        .prepare('INSERT INTO evm_intents (id,chain_id,expires_at,payload) VALUES (?,?,?,?)')
        .run(id, this.chainId, expires_at, JSON.stringify({ transaction, publication }));
    });
    return { id, expires_at, transaction, max_cost: (value + limit * fee).toString() };
  }

  intent(id) {
    const row = this.db
      .prepare('SELECT * FROM evm_intents WHERE id=? AND chain_id=?')
      .get(hash(id, 'id'), this.chainId);
    if (!row) throw problem(404, 'unknown_intent', 'No prepared intent');
    return { ...row, ...JSON.parse(row.payload) };
  }

  bind(id, txHash) {
    try {
      const update = this.db
        .prepare('UPDATE evm_intents SET tx_hash=? WHERE id=? AND (tx_hash IS NULL OR tx_hash=?)')
        .run(txHash, id, txHash);
      if (update.changes) return;
    } catch (e) {
      if (!String(e.message).includes('UNIQUE constraint')) throw e;
    }
    throw problem(409, 'intent_conflict', 'Transaction or intent is already assigned');
  }

  async send(b) {
    fields(b, ['id', 'raw_tx']);
    const intent = this.intent(b.id);
    const raw = bytes(b.raw_tx, MAX_BYTES + 4096, 'raw_tx');
    const tx = signedTransaction(raw);
    sameTransaction(intent.transaction, tx);
    await this.verifyChain();
    const result = { status: 'pending', tx_hash: tx.hash, id: intent.id };
    const pending = number(await this.rpc('eth_getTransactionCount', [intent.transaction.from, 'pending']));
    if (intent.tx_hash || pending > tx.nonce) {
      if (await this.rpc('eth_getTransactionByHash', [tx.hash])) {
        this.bind(intent.id, tx.hash);
        return result;
      }
    }
    if (intent.expires_at <= now()) throw problem(409, 'expired', 'Prepare again or confirm by hash');
    if (pending < tx.nonce) throw problem(409, 'nonce_gap', 'Submit earlier nonces first, then retry');
    if (pending > tx.nonce) throw problem(409, 'nonce_used', 'The nonce was consumed. Prepare again');
    this.bind(intent.id, tx.hash);
    try {
      const sent = await this.rpc('eth_sendRawTransaction', [raw]);
      if (lower(sent) !== tx.hash)
        throw problem(502, 'wrong_hash', 'Node returned the wrong transaction hash');
    } catch (err) {
      if (!/already known|known transaction:/i.test(err.message)) throw err;
    }
    return result;
  }

  #orphan(row) {
    const removed = this.db
      .prepare(
        `
      DELETE FROM evm_contracts WHERE chain_id=? AND tx_hash=? AND block_hash=?
    `,
      )
      .run(this.chainId, row.tx_hash, row.block_hash);
    if (!removed.changes) return;
    this.graph.removeDeployment(row.address, row.tx_hash);
    this.db
      .prepare('INSERT OR IGNORE INTO evm_orphaned_deployments(chain_id,tx_hash) VALUES (?,?)')
      .run(this.chainId, row.tx_hash);
  }

  async #reconcile(tip, exclude = null) {
    const latest = this.db
      .prepare(
        `
      SELECT block_number,block_hash FROM evm_contracts WHERE chain_id=? ORDER BY block_number DESC LIMIT 1
    `,
      )
      .get(this.chainId);
    // A verified canonical deployment block commits to the whole prefix.
    // Check the full catalogue on startup, and again if that anchor changes.
    if (
      latest &&
      (!this.#verifiedCatalogue ||
        latest.block_number > tip ||
        (await header(this.rpc, latest.block_number)).hash !== latest.block_hash)
    ) {
      const rows = this.db
        .prepare(
          `
        SELECT address,tx_hash,block_hash,block_number FROM evm_contracts
        WHERE chain_id=? ORDER BY block_number DESC
      `,
        )
        .all(this.chainId);
      const stale = [];
      let block;
      for (const row of rows) {
        if (row.block_number <= tip) {
          if (block?.number !== row.block_number) block = await header(this.rpc, row.block_number);
          if (block.hash === row.block_hash) continue;
        }
        stale.push(row);
      }
      this.#write(() => {
        for (const row of stale) this.#orphan(row);
      });
    }
    this.#verifiedCatalogue = true;

    // A previously confirmed CREATE can reappear at another height. Rotate
    // absent receipts to the back so they cannot starve the rest of the queue.
    const retry = this.db
      .prepare(
        `
      SELECT p.tx_hash,i.id FROM evm_orphaned_deployments p JOIN evm_intents i ON p.tx_hash=i.tx_hash
      WHERE p.chain_id=? AND p.tx_hash IS NOT ? ORDER BY p.position LIMIT 16
    `,
      )
      .all(this.chainId, exclude);
    for (const { id, tx_hash } of retry) {
      this.db
        .prepare(
          `
        INSERT OR REPLACE INTO evm_orphaned_deployments(chain_id,tx_hash)
        SELECT chain_id,tx_hash FROM evm_orphaned_deployments WHERE chain_id=? AND tx_hash=?
      `,
        )
        .run(this.chainId, tx_hash);
      try {
        await this.#record(this.intent(id), tx_hash, tip);
      } catch (err) {
        // A missing archive range or a temporarily inconsistent RPC must not
        // prevent unrelated confirmations. The durable entry remains queued.
        if (!err.status) throw err;
        console.warn('Could not reconcile an orphaned deployment', err.code);
      }
    }
  }

  confirm(b) {
    return this.#serialize(() => this.#confirm(b));
  }

  async #confirm(b) {
    fields(b, ['id', 'tx_hash']);
    const intent = this.intent(b.id);
    const txHash = hash(b.tx_hash, 'tx_hash');
    if (intent.tx_hash && intent.tx_hash !== txHash)
      throw problem(409, 'intent_conflict', 'Different transaction bound');
    const tip = await this.tip();
    await this.#reconcile(tip, txHash);
    const result = await this.#record(intent, txHash, tip);
    await this.graph.sync(tip);
    return result;
  }

  async #record(intent, txHash, tip) {
    const pending = { status: 'pending', id: intent.id, tx_hash: txHash };
    const receipt = await this.rpc('eth_getTransactionReceipt', [txHash]);
    if (!receipt || number(receipt.blockNumber) > tip) return pending;
    const block = await header(this.rpc, number(receipt.blockNumber));
    if (block.hash !== lower(receipt.blockHash) || lower(receipt.transactionHash) !== txHash)
      throw problem(409, 'reorg', 'Receipt does not match the canonical block');
    const submitted = await this.rpc('eth_getTransactionByHash', [txHash]);
    if (!submitted || lower(submitted.hash) !== txHash || lower(submitted.blockHash) !== block.hash)
      throw problem(409, 'unconfirmed', 'Transaction not present at receipt block');
    sameTransaction(intent.transaction, rpcTransaction(submitted));
    const success = number(receipt.status) === 1;
    const deployed = lower(receipt.contractAddress);
    let codeHash;
    if (success && intent.publication) {
      const expected = getCreateAddress({ from: submitted.from, nonce: submitted.nonce }).toLowerCase();
      if (expected !== deployed) throw problem(409, 'deployment_mismatch', 'Unexpected contract address');
      const code = await pinned(this.rpc, 'eth_getCode', [deployed], block);
      if (code === '0x') throw problem(422, 'no_code', 'No runtime code at deployed address');
      codeHash = keccak256(code);
    }
    const logs = receipt.logs.map((l) => ({
      address: lower(l.address),
      topics: l.topics,
      data: l.data,
      index: number(l.logIndex),
    }));
    this.#write(() => {
      this.bind(intent.id, txHash);
      if (codeHash) {
        const { abi, name, dependencies } = intent.publication;
        const prior = this.db
          .prepare(
            `
          SELECT address,tx_hash,block_hash,block_number FROM evm_contracts WHERE chain_id=? AND address=?
        `,
          )
          .get(this.chainId, deployed);
        if (prior) {
          if (
            prior.tx_hash === txHash &&
            prior.block_hash === block.hash &&
            prior.block_number === block.number
          )
            return;
          this.#orphan(prior);
        }
        this.db
          .prepare(
            'INSERT INTO evm_contracts (' + summary + ',abi,dependencies) ' + 'VALUES (?,?,?,?,?,?,?,?,?,?)',
          )
          .run(
            this.chainId,
            deployed,
            name,
            intent.transaction.from,
            txHash,
            block.number,
            block.hash,
            codeHash,
            JSON.stringify(abi),
            JSON.stringify(dependencies),
          );
        this.graph.register(deployed, abi, dependencies, { ...block, tx_hash: txHash });
        this.db
          .prepare('DELETE FROM evm_orphaned_deployments WHERE chain_id=? AND tx_hash=?')
          .run(this.chainId, txHash);
      }
    });
    return {
      ...pending,
      status: success ? 'mined' : 'reverted',
      block_number: block.number,
      block_hash: block.hash,
      contract_address: deployed,
      gas_used: BigInt(receipt.gasUsed).toString(),
      logs,
    };
  }
}
