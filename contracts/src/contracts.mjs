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
import { reserveWallets } from './projects.mjs';
import { checkReference } from './reference.mjs';
import { Journal, fingerprint, proposalOf, requestKey } from './journal.mjs';
import { versionAt } from './discover.mjs';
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
    uint(b.value === undefined ? '0' : b.value)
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
  #release;
  #sending = new Map();
  #confirming = new Map();
  #journal;
  #allowedSenders;

  constructor({
    rpc,
    dbPath,
    chainId,
    genesisHash,
    reference,
    allowedSenders,
    confirmations = 0,
    ttl = 900,
    maxGas = 30000000,
  }) {
    this.chainId = integer(chainId, 'chain ID', 1);
    this.genesisHash = genesisHash === undefined ? undefined : hash(genesisHash, 'genesisHash');
    this.confirmations = integer(confirmations, 'confirmation depth', 0, 10000);
    this.ttl = integer(ttl, 'TTL', 1, 86400);
    this.maxGas = BigInt(integer(maxGas, 'gas ceiling', 21000, 1000000000));
    if (allowedSenders !== undefined) {
      check(Array.isArray(allowedSenders), 'Expected allowed senders');
      this.#allowedSenders = new Set(allowedSenders.map(address));
    }
    this.rpc = rpc;
    this.reference = reference;
    this.db = new DatabaseSync(dbPath);
    this.db.exec(schema);
    this.#journal = new Journal(this.db, chainId);
    this.graph = new DependencyGraph(this.db, chainId, rpc, { reference });
    try {
      this.#release = reserveWallets(chainId, allowedSenders ?? []);
    } catch (error) {
      this.db.close();
      throw error;
    }
  }

  close() {
    this.#release?.();
    this.db.close();
  }

  async verifyChain(needTip = false) {
    if (number(await this.rpc('eth_chainId', [])) !== this.chainId)
      throw problem(503, 'wrong_network', 'RPC is not on the configured chain');
    if (this.genesisHash && (await header(this.rpc, 0)).hash !== this.genesisHash)
      throw problem(409, 'index_identity', 'RPC genesis hash differs from the configured chain');
    if (needTip || this.reference) {
      const tip = Math.max(0, number(await this.rpc('eth_blockNumber', [])) - this.confirmations);
      if (this.reference) await checkReference(this.rpc, this.reference, this.chainId, this.genesisHash, tip);
      return tip;
    }
  }

  #checkSender(sender) {
    if (this.#allowedSenders && !this.#allowedSenders.has(sender))
      throw problem(403, 'sender_not_allowed', 'The account is not assigned to this project');
  }

  assertChain(chain) {
    check(chain === this.chainId, 'chain_id differs from configured network', 'wrong_network');
  }

  async tip() {
    return this.verifyChain(true);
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

  // Periodic reconciliation runs independently of confirmation and graph queries.
  #serialize(fn) {
    const job = this.#ledger.then(fn);
    this.#ledger = job.catch(() => {});
    return job;
  }

  syncLedger() {
    return this.#serialize(async () => {
      const tip = await this.tip();
      await this.#reconcile(tip);
      return tip;
    });
  }

  async sync() {
    const tip = await this.syncLedger();
    return this.graph.sync(tip);
  }

  async follow(b) {
    fields(b, ['chain_id', 'address', 'from_block', 'abi', 'dependencies']);
    this.assertChain(b.chain_id);
    const owner = address(b.address);
    const start = integer(b.from_block, 'from_block');
    validateDependencies(b.abi, b.dependencies);
    check(
      b.dependencies.length > 0 && b.dependencies.every((rule) => !('address' in rule)),
      'Follow requires dynamic dependencies without initial address declarations'
    );
    const tip = await this.tip();
    check(start <= tip, 'from_block exceeds confirmed tip');
    const anchor = await header(this.rpc, start);
    if ((await pinned(this.rpc, 'eth_getCode', [owner], anchor)) === '0x')
      throw problem(404, 'no_code', 'Address has no contract code at the starting block');
    this.#write(() => this.graph.register(owner, b.abi, b.dependencies, anchor));
    await this.graph.sync(tip, owner);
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
    const info = this.db.prepare('SELECT detail FROM evm_provenance WHERE tx_hash=?').get(row.tx_hash);
    return {
      ...row,
      abi: JSON.parse(row.abi),
      dependencies: JSON.parse(row.dependencies),
      ...(info && { provenance: JSON.parse(info.detail) }),
    };
  }

  async assertCatalogueABI(deployment, block, code) {
    const unavailable = () =>
      problem(409, 'abi_version_unknown', 'Supply an explicit ABI for this block or use raw data');
    if (
      !Number.isSafeInteger(deployment.block_number) ||
      block.number < deployment.block_number ||
      !isHexString(code, true) ||
      keccak256(code) !== deployment.code_hash
    )
      throw unavailable();
    const at =
      block.number === deployment.block_number ? block : await header(this.rpc, deployment.block_number);
    if (at.hash !== deployment.block_hash) throw unavailable();
    const version = await versionAt(this.rpc, deployment.address, code, block);
    const bound = deployment.provenance;
    if (
      bound?.version_status === 'unknown' ||
      version.implementation !== bound?.implementation ||
      version.implementation_code_hash !== bound?.implementation_code_hash ||
      version.beacon !== bound?.beacon
    )
      throw unavailable();
  }

  async callContext(b) {
    fields(b, ['chain_id', 'to', 'data', 'abi', 'method', 'args', 'from', 'value', 'block']);
    this.assertChain(b.chain_id);
    const to = address(b.to);
    const deployment = b.data === undefined && b.abi === undefined ? this.deployment(to) : undefined;
    const abi = deployment?.abi ?? b.abi;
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
    if (deployment) await this.assertCatalogueABI(deployment, block, code);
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

  // The trusted compile handler supplies its own compiler result. No user
  // source, inputs, paths or private keys are ever written by this method.
  rememberCompilation(artifact) {
    this.db
      .prepare('INSERT OR IGNORE INTO evm_compilations VALUES (?,?,?,?,?)')
      .run(
        hash(artifact.artifact_hash),
        artifact.compiler,
        keccak256(artifact.bytecode),
        fingerprint(artifact.abi),
        keccak256(artifact.runtime_template)
      );
  }

  async #pendingAncestor(id) {
    const original = this.intent(id);
    const tx = original.tx_hash && (await this.rpc('eth_getTransactionByHash', [original.tx_hash]));
    if (!tx || lower(tx.hash) !== original.tx_hash || tx.blockHash !== null)
      throw problem(409, 'not_pending', 'A fee replacement requires a known pending transaction');
    sameTransaction(original.transaction, rpcTransaction(tx));
    return original;
  }

  #checkRecovery() {
    if (this.recoveryBlocked)
      throw problem(503, 'recovery_blocked', 'Reconcile restored wallets before issuing or relaying intents');
  }

  async #checkFunds(tx, replacement) {
    const balance = await this.rpc('eth_getBalance', [tx.from, replacement ? 'latest' : 'pending']);
    if (!/^0x[0-9a-f]{1,64}$/i.test(balance)) throw problem(502, 'bad_rpc_data', 'Invalid account balance');
    if (BigInt(balance) < BigInt(tx.value) + BigInt(tx.gas_limit) * BigInt(tx.max_fee_per_gas))
      throw problem(409, 'insufficient_funds', 'Balance does not cover value and maximum transaction fee');
  }

  async prepare(b) {
    this.#checkRecovery();
    const common = ['idempotency_key', 'replace_id', 'kind', 'chain_id', 'from', 'abi', 'args', 'value'];
    const creation = b.kind === 'deploy';
    check(creation || b.kind === 'write', 'kind should be deploy or write');
    fields(
      b,
      common.concat(
        creation ? ['name', 'bytecode', 'dependencies', 'artifact_hash'] : ['to', 'method', 'data']
      )
    );
    this.assertChain(b.chain_id);
    const from = address(b.from);
    this.#checkSender(from);
    const key = b.idempotency_key === undefined ? undefined : requestKey(b.idempotency_key);
    const digest = key ? fingerprint(b) : undefined;
    const existing = key && this.#journal.find(key, digest);
    if (existing) return proposalOf(this.intent(existing));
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
      if (b.artifact_hash !== undefined) {
        publication.artifact_hash = hash(b.artifact_hash, 'artifact_hash');
        const built = this.db
          .prepare('SELECT * FROM evm_compilations WHERE artifact_hash=?')
          .get(publication.artifact_hash);
        if (built) {
          if (keccak256(code) !== built.bytecode_hash || fingerprint(b.abi) !== built.abi_digest)
            throw problem(
              409,
              'artifact_mismatch',
              'Claimed local compilation does not match creation bytecode and ABI'
            );
          publication.compilation = {
            compiler: built.compiler,
            creation_hash: built.bytecode_hash,
            runtime_template_hash: built.runtime_template_hash,
          };
        }
      }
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
    const replaces = b.replace_id === undefined ? null : hash(b.replace_id, 'replace_id');
    if (replaces) {
      const prior = await this.#pendingAncestor(replaces);
      const old = prior.transaction;
      if (
        old.from !== from ||
        old.data !== data ||
        old.to !== to ||
        old.value !== transaction.value ||
        fingerprint(prior.publication) !== fingerprint(publication) ||
        BigInt(old.gas_limit) < BigInt(gas) ||
        BigInt(old.gas_limit) > ceiling
      )
        throw problem(
          409,
          'replacement_mismatch',
          'A repriced transaction must preserve the previous intent'
        );
      // Generate a new proposal with fresh caps. The original signed bytes
      // and the original approval cannot authorize this replacement.
      const bump = (before, estimate) => {
        const minimum = (BigInt(before) * 125n) / 100n + 1n;
        return minimum > BigInt(estimate) ? minimum : BigInt(estimate);
      };
      transaction.nonce = old.nonce;
      transaction.gas_limit = old.gas_limit;
      const priority = bump(old.max_priority_fee_per_gas, tip);
      transaction.max_priority_fee_per_gas = priority.toString();
      transaction.max_fee_per_gas = bump(
        old.max_fee_per_gas,
        2n * BigInt(base.baseFeePerGas) + priority
      ).toString();
    }
    await this.#checkFunds(transaction, replaces);
    this.#checkRecovery();
    const id = hexlify(randomBytes(32));
    let expires_at, replay;
    // The intent is the lease. A write transaction protects the first available
    // nonce across multiple workers sharing this database, including after restart.
    this.#write(() => {
      // Another worker may have committed between the first lookup and the RPC responses.
      replay = key && this.#journal.find(key, digest);
      if (replay) return;
      const timestamp = now();
      expires_at = timestamp + this.ttl;
      // A lease expires independently of the durable intent. Externally
      // signed transactions can still be included long after its expiry.
      if (replaces) {
        const earlier = this.db
          .prepare(
            `SELECT i.expires_at FROM evm_replacements r JOIN evm_intents i
          ON i.id=r.replacement_id WHERE r.original_id=?`
          )
          .get(replaces);
        if (earlier && earlier.expires_at > timestamp)
          throw problem(409, 'replacement_exists', 'A replacement is already prepared for this transaction');
      } else {
        const unresolved = this.db
          .prepare(
            `SELECT 1 FROM evm_intents i LEFT JOIN evm_outcomes o USING(id)
        WHERE i.chain_id=? AND json_extract(i.payload,'$.transaction.from')=?
        AND json_extract(i.payload,'$.transaction.nonce')>=?
        AND i.tx_hash IS NOT NULL
        AND (o.state IS NULL OR o.state IN ('unknown','pending','included','orphaned')) LIMIT 1`
          )
          .get(this.chainId, from, transaction.nonce);
        if (unresolved)
          throw problem(
            409,
            'unresolved_nonce',
            'Resolve prior uncertain submissions with this wallet before preparing again'
          );
        const leases = this.db
          .prepare(
            `
        SELECT json_extract(payload,'$.transaction.nonce') AS nonce FROM evm_intents
        WHERE chain_id=? AND json_extract(payload,'$.transaction.from')=?
          AND json_extract(payload,'$.transaction.nonce')>=? AND expires_at>?
        ORDER BY nonce
      `
          )
          .all(this.chainId, from, transaction.nonce, timestamp);
        for (const lease of leases) {
          if (lease.nonce > transaction.nonce) break;
          if (lease.nonce === transaction.nonce) transaction.nonce++;
        }
      }
      integer(transaction.nonce, 'nonce');
      this.db
        .prepare('INSERT INTO evm_intents (id,chain_id,expires_at,payload) VALUES (?,?,?,?)')
        .run(id, this.chainId, expires_at, JSON.stringify({ transaction, publication, replaces }));
      if (replaces) this.db.prepare('INSERT OR REPLACE INTO evm_replacements VALUES(?,?)').run(replaces, id);
      if (key) this.#journal.remember(key, digest, id);
    });
    return proposalOf(replay ? this.intent(replay) : { id, expires_at, transaction });
  }

  async preflight(b) {
    this.#checkRecovery();
    const before = this.status(b);
    const intent = this.intent(before.id);
    const tx = intent.transaction;
    this.#checkSender(tx.from);
    if (!['prepared', 'unknown'].includes(before.status))
      throw problem(
        409,
        'proposal_inactive',
        'Only a current preparation or an uncertain transaction can be checked'
      );
    await this.verifyChain();
    const pending = number(await this.rpc('eth_getTransactionCount', [tx.from, 'pending']));
    if (pending < tx.nonce) throw problem(409, 'nonce_gap', 'Resolve earlier nonces before signing');
    if (intent.replaces) await this.#pendingAncestor(intent.replaces);
    else if (pending > tx.nonce) throw problem(409, 'nonce_used', 'Nonce consumed. Reconcile this wallet.');
    if (before.status === 'unknown' && (await this.rpc('eth_getTransactionByHash', [before.tx_hash])))
      throw problem(409, 'submission_recorded', 'Transaction known. Confirm it before retrying.');
    await this.#checkFunds(tx, intent.replaces);
    this.#checkRecovery();
    const current = this.status(b);
    if (
      current.status !== before.status ||
      current.tx_hash !== before.tx_hash ||
      current.attempts !== before.attempts
    )
      throw problem(409, 'proposal_changed', 'Proposal changed during preflight');
    return { ...current, preflight: true };
  }

  status(b) {
    fields(b, ['chain_id', 'id', 'idempotency_key']);
    this.assertChain(b.chain_id);
    check((b.id === undefined) !== (b.idempotency_key === undefined), 'Supply either id or idempotency_key');
    const id = b.id === undefined ? this.#journal.find(b.idempotency_key) : hash(b.id, 'id');
    if (!id) throw problem(404, 'unknown_intent', 'No prepared intent');
    return this.#journal.status(this.intent(id));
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
    this.#checkRecovery();
    fields(b, ['id', 'raw_tx', 'retry_unknown']);
    const retry = b.retry_unknown === undefined ? undefined : integer(b.retry_unknown, 'retry_unknown', 1);
    const intent = this.intent(b.id);
    const raw = bytes(b.raw_tx, MAX_BYTES + 4096, 'raw_tx');
    const tx = signedTransaction(raw);
    sameTransaction(intent.transaction, tx);
    this.#checkSender(intent.transaction.from);
    if (intent.tx_hash && intent.tx_hash !== tx.hash)
      throw problem(409, 'intent_conflict', 'Different transaction bound');
    const current = this.#sending.get(intent.id);
    if (current) {
      if (tx.hash !== current.hash)
        throw problem(409, 'intent_conflict', 'Different relay already in progress');
      return current.task;
    }
    const task = this.#relay(intent, raw, tx, retry).finally(() => this.#sending.delete(intent.id));
    this.#sending.set(intent.id, { hash: tx.hash, task });
    return task;
  }

  async #relay(intent, raw, tx, retry) {
    await this.verifyChain();
    const result = { status: 'pending', tx_hash: tx.hash, id: intent.id };
    const pending = number(await this.rpc('eth_getTransactionCount', [intent.transaction.from, 'pending']));
    if (intent.tx_hash || pending > tx.nonce || retry !== undefined) {
      const known = await this.rpc('eth_getTransactionByHash', [tx.hash]);
      if (known) {
        if (lower(known.hash) !== tx.hash) throw problem(502, 'bad_rpc_data', 'Unexpected transaction');
        sameTransaction(intent.transaction, rpcTransaction(known));
        if (known.blockHash && this.#journal.outcome(intent.id)?.status !== 'pending') {
          const seen = await this.confirm({ id: intent.id, tx_hash: tx.hash });
          return { ...result, status: seen.status };
        }
        this.#write(() => {
          this.bind(intent.id, tx.hash);
          const outcome = this.#journal.outcome(intent.id);
          if (!outcome || ['prepared', 'unknown', 'orphaned'].includes(outcome.status))
            this.#journal.store(intent.id, 'pending', null, true);
          else result.status = outcome.status;
        });
        return result;
      }
    }
    if (retry !== undefined) {
      const state = this.#journal.status(intent);
      if (intent.tx_hash !== tx.hash || state.status !== 'unknown' || state.attempts !== retry)
        throw problem(409, 'retry_conflict', 'Retry requires the exact latest unknown attempt');
      // A stale transaction lookup cannot authorize replay over an included receipt.
      const observed = await this.confirm({ id: intent.id, tx_hash: tx.hash });
      if (observed.status !== 'unknown') return { ...result, status: observed.status };
    } else if (intent.expires_at <= now()) throw problem(409, 'expired', 'Prepare again or confirm by hash');
    if (pending < tx.nonce) throw problem(409, 'nonce_gap', 'Submit earlier nonces first, then retry');
    if (intent.replaces) await this.#pendingAncestor(intent.replaces);
    else if (pending > tx.nonce) throw problem(409, 'nonce_used', 'The nonce was consumed. Prepare again');
    await this.#checkFunds(intent.transaction, intent.replaces);
    this.#checkRecovery();
    let ordinal;
    this.#write(() => {
      this.bind(intent.id, tx.hash);
      ordinal = this.#journal.claim(intent.id, tx.hash, retry);
    });
    try {
      const sent = await this.rpc('eth_sendRawTransaction', [raw]);
      if (lower(sent) !== tx.hash)
        throw problem(502, 'wrong_hash', 'Node returned the wrong transaction hash');
    } catch (err) {
      // Only a structured validation rejection is definitive. Transport
      // errors and earlier ambiguous attempts must keep the nonce reserved.
      if (
        (err.code === 'rpc_rejected' || Number.isInteger(err.code)) &&
        /insufficient funds|doesn.t have enough funds/i.test(err.message)
      ) {
        this.#write(() => this.#journal.rejected(intent.id, ordinal, retry));
        throw problem(409, 'insufficient_funds', 'Node rejected the transaction for insufficient funds');
      }
      if (!/already known|known transaction:/i.test(err.message)) throw err;
    }
    this.#write(() => this.#journal.accepted(intent.id, ordinal));
    result.status = this.#journal.outcome(intent.id).status;
    return result;
  }

  #orphan(row) {
    const removed = this.db
      .prepare('DELETE FROM evm_contracts WHERE chain_id=? AND tx_hash=? AND block_hash=?')
      .run(this.chainId, row.tx_hash, row.block_hash);
    if (removed.changes) {
      this.graph.removeDeployment(row.address, row.tx_hash);
      this.db.prepare('DELETE FROM evm_provenance WHERE tx_hash=?').run(row.tx_hash);
    }
    const match = this.db
      .prepare(
        `SELECT a.id FROM evm_anchors a JOIN evm_intents i USING(id)
      WHERE i.tx_hash=? AND a.chain_id=? AND a.block_hash=?`
      )
      .get(row.tx_hash, this.chainId, row.block_hash);
    if (match) this.#journal.store(match.id, 'orphaned', null, true);
  }

  // The confirmation depth can shrink without changing a single block.
  // Local snapshots are the only profile where an explicit height rewind
  // is a supported chain operation, and even there the block must be gone.
  async #rewound(height, tip) {
    if (height <= tip) return false;
    const latest = await header(this.rpc, 'latest');
    if (
      this.chainId === 31337 &&
      !this.reference &&
      latest.number < height &&
      latest.number <= tip + this.confirmations
    )
      return true;
    throw problem(503, 'inconsistent_tip', 'RPC is behind a confirmed receipt. Refresh before continuing');
  }

  async #canonicalBlock(height) {
    const block = await header(this.rpc, height);
    if (this.reference && (await header(this.reference, height)).hash !== block.hash)
      throw problem(503, 'provider_disagreement', 'Nodes disagree about the receipt block');
    return block;
  }

  async assertCatalogue(tip) {
    const point = this.#journal.checkpoint();
    if (point.number === null) return null;
    const confirmed = tip ?? (await this.tip());
    if (
      point.verified !== point.revision ||
      point.number > confirmed ||
      (await this.#canonicalBlock(point.number)).hash !== point.hash ||
      this.#journal.checkpoint().revision !== point.revision
    )
      throw problem(503, 'catalogue_stale', 'Catalogue needs canonical reconciliation');
    return { number: point.number, hash: point.hash };
  }

  async #verifyAnchors(tip) {
    const point = this.#journal.checkpoint();
    if (point.number === null) return;
    const rewind = await this.#rewound(point.number, tip);
    const head = await this.#canonicalBlock(Math.min(tip, point.number));
    if (!rewind && point.verified === point.revision && head.hash === point.hash) return;

    // Unverified imports, concurrent confirmations and branch changes need
    // a scan. Check each distinct height once with bounded concurrency.
    const rows = this.db
      .prepare(
        `SELECT c.address,i.tx_hash,a.block_number,a.block_hash
      FROM evm_anchors a JOIN evm_intents i USING(id) LEFT JOIN evm_contracts c ON c.tx_hash=i.tx_hash
      WHERE a.chain_id=? ORDER BY a.block_number DESC`
      )
      .all(this.chainId);
    const heights = [...new Set(rows.map((r) => r.block_number))].filter((n) => n < head.number);
    const canonical = new Map([[head.number, head.hash]]);
    for (let i = 0; i < heights.length; i += 8) {
      const blocks = await Promise.all(heights.slice(i, i + 8).map((n) => this.#canonicalBlock(n)));
      for (const block of blocks) canonical.set(block.number, block.hash);
    }
    if ((await this.#canonicalBlock(head.number)).hash !== head.hash)
      throw problem(409, 'reorg', 'Chain changed during catalogue reconciliation');
    this.#write(() => {
      if (this.#journal.checkpoint().revision !== point.revision)
        throw problem(503, 'catalogue_stale', 'Catalogue changed during reconciliation');
      for (const row of rows) if (canonical.get(row.block_number) !== row.block_hash) this.#orphan(row);
      this.#journal.certify();
    });
  }

  async #reconcile(tip) {
    await this.#verifyAnchors(tip);
    // Includes stamped relay attempts, interrupted enrichment, submitted
    // external transactions, old schema rows and reorgs. Never re-sign here.
    for (const job of this.#journal.due()) {
      if (!this.#journal.rotate(job)) continue;
      try {
        await this.#observe(this.intent(job.id), job.tx_hash, tip);
      } catch (err) {
        if (!err.status && !Number.isInteger(err.code)) throw err;
        console.warn('EVM receipt reconciliation deferred', err.code);
      }
    }
    const point = this.#journal.checkpoint();
    if (point.verified !== point.revision) await this.#verifyAnchors(tip);
  }

  async confirm(b) {
    fields(b, ['id', 'tx_hash']);
    const intent = this.intent(b.id);
    const txHash = hash(b.tx_hash, 'tx_hash');
    if (intent.tx_hash && intent.tx_hash !== txHash)
      throw problem(409, 'intent_conflict', 'Different transaction bound');
    return this.#observe(intent, txHash, await this.tip());
  }

  #observe(intent, txHash, tip) {
    const current = this.#confirming.get(intent.id);
    if (current) {
      if (current.hash !== txHash)
        throw problem(409, 'intent_conflict', 'Different confirmation in progress');
      return current.task;
    }
    const task = this.#record(intent, txHash, tip).finally(() => this.#confirming.delete(intent.id));
    this.#confirming.set(intent.id, { hash: txHash, task });
    return task;
  }

  // A missing receipt is not evidence that the transaction was dropped.
  // Require a canonical block containing another hash for the same nonce.
  async #replacement(transaction, txHash, tip) {
    const { from, nonce } = transaction;
    const countAt = async (n) => number(await this.rpc('eth_getTransactionCount', [from, quantity(n)]));
    if ((await countAt(tip)) <= nonce) return false;
    let low = 0,
      high = tip;
    while (low < high) {
      const mid = low + Math.floor((high - low) / 2);
      if ((await countAt(mid)) > nonce) high = mid;
      else low = mid + 1;
    }
    const block = await this.rpc('eth_getBlockByNumber', [quantity(low), true]);
    const found = block?.transactions?.find((t) => lower(t.from) === from && number(t.nonce) === nonce);
    if (!found || !isHexString(found.hash, 32) || lower(found.hash) === txHash) return false;
    if (
      (await this.#canonicalBlock(low)).hash !== lower(block.hash) ||
      lower(found.blockHash) !== lower(block.hash)
    )
      throw problem(409, 'reorg', 'Replacement block changed');
    return { number: low, hash: lower(block.hash) };
  }

  async #missing(intent, txHash, tip) {
    let tx;
    try {
      tx = await this.rpc('eth_getTransactionByHash', [txHash]);
    } catch (error) {
      // If the endpoint cannot answer an optional pending lookup, an
      // unbound caller-provided hash remains unverified, never pending.
      if (intent.tx_hash) throw error;
      return { id: intent.id, tx_hash: txHash, status: 'unknown' };
    }
    if (tx) {
      if (lower(tx.hash) !== txHash) throw problem(502, 'bad_rpc_data', 'Unexpected pending transaction');
      sameTransaction(intent.transaction, rpcTransaction(tx));
    }
    const old = this.#journal.outcome(intent.id);
    const result = { id: intent.id, tx_hash: txHash, status: 'unknown' };
    const replacement = !tx && (await this.#replacement(intent.transaction, txHash, tip));
    if (tx && !tx.blockHash) result.status = 'pending';
    else if (replacement) result.status = 'replaced';
    else if (old?.status === 'orphaned') result.status = 'orphaned';
    // Do not bind a caller-supplied hash without checking the signed payload.
    if (!tx && !intent.tx_hash) return result;
    if (old?.confirmation?.block_hash && ['mined', 'reverted', 'included'].includes(old.status)) {
      const { block_number, block_hash, contract_address } = old.confirmation;
      const height = old.status === 'included' ? (await header(this.rpc, 'latest')).number : tip;
      if (
        !(await this.#rewound(block_number, height)) &&
        (await this.#canonicalBlock(block_number)).hash === block_hash
      )
        throw problem(503, 'incomplete_receipt', 'Previously observed receipt is temporarily unavailable');
      if (result.status === 'unknown') result.status = 'orphaned';
      this.#write(() => this.#orphan({ tx_hash: txHash, block_hash, address: contract_address }));
    }
    this.#write(() => {
      this.bind(intent.id, txHash);
      this.#journal.store(intent.id, result.status, result, result.status !== 'replaced');
      // A replacement may itself be orphaned. Its block is evidence for
      // the status only, and is never attributed to the old receipt.
      if (replacement) this.#journal.anchor(intent.id, replacement);
    });
    return result;
  }

  async #record(intent, txHash, tip) {
    const receipt = await this.rpc('eth_getTransactionReceipt', [txHash]);
    if (!receipt) return this.#missing(intent, txHash, tip);
    const block = await this.#canonicalBlock(number(receipt.blockNumber));
    if (block.hash !== lower(receipt.blockHash) || lower(receipt.transactionHash) !== txHash)
      throw problem(409, 'reorg', 'Receipt does not match the canonical block');
    const submitted = await this.rpc('eth_getTransactionByHash', [txHash]);
    if (!submitted || lower(submitted.hash) !== txHash || lower(submitted.blockHash) !== block.hash)
      throw problem(409, 'unconfirmed', 'Transaction not present at receipt block');
    sameTransaction(intent.transaction, rpcTransaction(submitted));
    const status = number(receipt.status);
    if (status !== 0 && status !== 1) throw problem(502, 'bad_rpc_data', 'Unexpected receipt status');
    const success = status === 1;
    const deployed = lower(receipt.contractAddress);
    const catalogue = Boolean(success && intent.publication);
    if (
      catalogue &&
      getCreateAddress({ from: submitted.from, nonce: submitted.nonce }).toLowerCase() !== deployed
    )
      throw problem(409, 'deployment_mismatch', 'Unexpected contract address');
    const result = {
      id: intent.id,
      tx_hash: txHash,
      status: block.number > tip ? 'included' : success ? 'mined' : 'reverted',
      block_number: block.number,
      block_hash: block.hash,
      contract_address: deployed,
      gas_used: BigInt(receipt.gasUsed).toString(),
      logs: receipt.logs.map((l) => ({
        address: lower(l.address),
        topics: l.topics,
        data: l.data,
        index: number(l.logIndex),
      })),
    };

    // Commit the chain outcome first. A failed enrichment is separately
    // retryable, and must never turn a valid receipt into a failed transaction.
    const previous = this.#journal.outcome(intent.id)?.confirmation;
    if (previous?.block_hash && ['mined', 'reverted'].includes(previous.status)) {
      const rewind = await this.#rewound(previous.block_number, tip);
      if (
        !rewind &&
        previous.block_hash !== block.hash &&
        (await this.#canonicalBlock(previous.block_number)).hash === previous.block_hash
      )
        throw problem(409, 'reorg', 'Previous receipt still belongs to the canonical branch');
    }
    const unchanged = previous?.block_hash === block.hash && previous?.status === result.status;
    if (
      unchanged &&
      previous.catalogue_status === 'registered' &&
      previous.observation_status === 'registered'
    )
      return previous;
    const point = this.#journal.checkpoint();
    // Extend the verified prefix only if both it and this receipt belong
    // to the current branch. Otherwise reconciliation will rescan it.
    const verified =
      point.number === null ||
      (point.revision === point.verified &&
        point.number <= tip &&
        (point.hash === block.hash || (await this.#canonicalBlock(point.number)).hash === point.hash));
    this.#write(() => {
      const stable = verified && point.revision === this.#journal.checkpoint().revision;
      this.bind(intent.id, txHash);
      const prior = this.db.prepare('SELECT * FROM evm_contracts WHERE tx_hash=?').get(txHash);
      if (prior && (prior.block_hash !== block.hash || result.status !== 'mined')) this.#orphan(prior);
      this.#journal.store(intent.id, result.status, result, catalogue || result.status === 'included');
      if (stable) this.#journal.certify();
    });
    if (!catalogue || result.status === 'included') return result;

    let retry = false;
    try {
      const code = await pinned(this.rpc, 'eth_getCode', [deployed], block);
      if (code === '0x') {
        result.catalogue_status = 'empty_code';
        result.warnings = ['empty_runtime'];
      } else {
        const { abi, name, dependencies, artifact_hash, compilation } = intent.publication;
        const codeHash = keccak256(code);
        const info = {
          owner_role: 'deployer',
          abi_status: 'declared',
          block_number: block.number,
          code_hash: codeHash,
          ...(artifact_hash && { artifact_hash, artifact_status: compilation ? 'compiled' : 'declared' }),
          ...(compilation && {
            compiler: compilation.compiler,
            creation_hash: compilation.creation_hash,
            initcode_hash: keccak256(intent.transaction.data),
            runtime_template_hash: compilation.runtime_template_hash,
            runtime_template_matches: compilation.runtime_template_hash === codeHash,
          }),
        };
        try {
          Object.assign(info, await versionAt(this.rpc, deployed, code, block), { version_status: 'known' });
        } catch (error) {
          if (error.code === 'reorg') throw error;
          info.version_status = 'unknown';
          result.warnings = ['abi_version_unknown'];
        }
        if ((await this.#canonicalBlock(block.number)).hash !== block.hash)
          throw problem(409, 'reorg', 'Deployment block changed');
        this.#write(() => {
          const prior = this.db
            .prepare('SELECT * FROM evm_contracts WHERE chain_id=? AND address=?')
            .get(this.chainId, deployed);
          if (prior && (prior.tx_hash !== txHash || prior.block_hash !== block.hash)) this.#orphan(prior);
          this.db
            .prepare(
              'INSERT OR REPLACE INTO evm_contracts (' +
                summary +
                ',abi,dependencies) VALUES (?,?,?,?,?,?,?,?,?,?)'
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
              JSON.stringify(dependencies)
            );
          this.db
            .prepare('INSERT OR REPLACE INTO evm_provenance VALUES(?,?)')
            .run(txHash, JSON.stringify(info));
          this.db
            .prepare('DELETE FROM evm_orphaned_deployments WHERE chain_id=? AND tx_hash=?')
            .run(this.chainId, txHash);
        });
        result.catalogue_status = 'registered';
        const conflicts = [];
        try {
          this.#write(() => {
            for (const rule of dependencies) {
              this.db.exec('SAVEPOINT declare_role');
              try {
                this.graph.register(deployed, abi, [rule], { ...block, tx_hash: txHash });
              } catch (error) {
                this.db.exec('ROLLBACK TO declare_role');
                if (error.code !== 'role_conflict') throw error;
                conflicts.push(rule.role);
              } finally {
                this.db.exec('RELEASE declare_role');
              }
            }
          });
          result.observation_status = conflicts.length ? 'conflict' : 'registered';
          if (conflicts.length) {
            result.dependency_conflicts = conflicts;
            (result.warnings ??= []).push('role_conflict');
          }
        } catch {
          result.observation_status = 'failed';
          (result.warnings ??= []).push('observation_failed');
          retry = true;
        }
      }
    } catch (error) {
      if (error.code === 'reorg') {
        if ((await this.#canonicalBlock(block.number)).hash !== block.hash)
          this.#write(() => this.#orphan({ tx_hash: txHash, block_hash: block.hash, address: deployed }));
        throw error;
      }
      retry = true;
      result.catalogue_status = 'failed';
      result.warnings = ['catalogue_unavailable'];
    }
    this.#write(() => {
      const current = this.#journal.outcome(intent.id);
      if (current?.confirmation?.block_hash !== block.hash)
        throw problem(409, 'reorg', 'Receipt changed during enrichment');
      this.#journal.store(intent.id, result.status, result, retry);
    });
    return result;
  }
}
