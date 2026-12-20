import { createHash } from 'node:crypto';
import { check, problem } from './input.mjs';

const schema = `
CREATE TABLE IF NOT EXISTS evm_compilations (
  artifact_hash TEXT PRIMARY KEY,
  compiler TEXT NOT NULL,
  bytecode_hash TEXT NOT NULL,
  abi_digest TEXT NOT NULL,
  runtime_template_hash TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_replacements (
  original_id TEXT PRIMARY KEY REFERENCES evm_intents(id),
  replacement_id TEXT NOT NULL UNIQUE REFERENCES evm_intents(id)
);
CREATE TABLE IF NOT EXISTS evm_request_keys (
  chain_id INTEGER NOT NULL,
  request_key TEXT NOT NULL,
  digest TEXT NOT NULL,
  id TEXT NOT NULL UNIQUE REFERENCES evm_intents(id),
  PRIMARY KEY(chain_id, request_key)
);
CREATE TABLE IF NOT EXISTS evm_outcomes (
  id TEXT PRIMARY KEY REFERENCES evm_intents(id),
  state TEXT NOT NULL,
  result TEXT,
  updated_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_anchors (
  id TEXT PRIMARY KEY REFERENCES evm_intents(id),
  chain_id INTEGER NOT NULL,
  block_number INTEGER NOT NULL,
  block_hash TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS evm_anchor_tip ON evm_anchors(chain_id,block_number DESC);
CREATE TABLE IF NOT EXISTS evm_attempts (
  id TEXT NOT NULL REFERENCES evm_intents(id),
  ordinal INTEGER NOT NULL,
  tx_hash TEXT NOT NULL,
  started_at INTEGER NOT NULL,
  outcome TEXT NOT NULL,
  PRIMARY KEY(id, ordinal)
);
CREATE TABLE IF NOT EXISTS evm_recovery (
  position INTEGER PRIMARY KEY AUTOINCREMENT,
  chain_id INTEGER NOT NULL,
  id TEXT NOT NULL UNIQUE REFERENCES evm_intents(id)
);
CREATE INDEX IF NOT EXISTS evm_recovery_queue ON evm_recovery(chain_id, position);
CREATE TABLE IF NOT EXISTS evm_provenance (
  tx_hash TEXT PRIMARY KEY REFERENCES evm_intents(tx_hash),
  detail TEXT NOT NULL
);
`;

export function requestKey(key) {
  check(typeof key === 'string' && /^[a-zA-Z0-9._:-]{8,128}$/.test(key), 'Invalid idempotency_key');
  return key;
}

// The same JSON object can be serialized in any key order by different HTTP clients.
function canonical(value, depth = 0) {
  check(depth <= 128, 'Excessive argument nesting');
  if (Array.isArray(value)) return value.map((v) => canonical(v, depth + 1));
  if (value === null || typeof value !== 'object') return value;
  return Object.fromEntries(
    Object.keys(value)
      .sort()
      .map((k) => [k, canonical(value[k], depth + 1)]),
  );
}

export function fingerprint(value) {
  return createHash('sha256')
    .update(JSON.stringify(canonical(value)))
    .digest('hex');
}

export function proposalOf({ id, expires_at, transaction }) {
  const maxCost =
    BigInt(transaction.value) + BigInt(transaction.gas_limit) * BigInt(transaction.max_fee_per_gas);
  return { id, expires_at, transaction, max_cost: maxCost.toString() };
}

// One journal per project's private DB. All multi-table writes are performed
// inside the caller's transaction. No signatures or signed payloads are stored.
export class Journal {
  constructor(db, chainId) {
    this.db = db;
    this.chainId = chainId;
    db.exec(schema);
    db.prepare(
      `
      INSERT OR IGNORE INTO evm_anchors
      SELECT i.id,c.chain_id,c.block_number,c.block_hash FROM evm_contracts c JOIN evm_intents i USING(tx_hash)
      WHERE i.chain_id=? AND c.chain_id=i.chain_id
    `,
    ).run(chainId);
    db.prepare(
      `
      INSERT OR IGNORE INTO evm_recovery(chain_id,id)
      SELECT i.chain_id,i.id FROM evm_intents i LEFT JOIN evm_outcomes o USING(id)
      WHERE i.chain_id=? AND i.tx_hash IS NOT NULL AND o.id IS NULL
    `,
    ).run(chainId);
  }

  find(key, expected) {
    const row = this.db
      .prepare('SELECT digest,id FROM evm_request_keys WHERE chain_id=? AND request_key=?')
      .get(this.chainId, requestKey(key));
    if (row && expected && row.digest !== expected)
      throw problem(409, 'idempotency_conflict', 'This idempotency key already refers to another request');
    return row?.id;
  }

  remember(key, digest, id) {
    this.db.prepare('INSERT INTO evm_request_keys VALUES(?,?,?,?)').run(this.chainId, key, digest, id);
  }

  outcome(id) {
    const row = this.db.prepare('SELECT state,result FROM evm_outcomes WHERE id=?').get(id);
    return row && { status: row.state, confirmation: row.result ? JSON.parse(row.result) : undefined };
  }

  status(intent) {
    const { id, expires_at, tx_hash } = intent;
    const outcome = this.outcome(id);
    const attempts = this.db.prepare('SELECT count(*) AS n FROM evm_attempts WHERE id=?').get(id).n;
    const status =
      outcome?.status ??
      (tx_hash ? 'unknown' : expires_at <= Math.floor(Date.now() / 1000) ? 'expired' : 'prepared');
    return {
      chain_id: this.chainId,
      id,
      status,
      proposal: proposalOf(intent),
      attempts,
      ...(tx_hash && { tx_hash }),
      ...(outcome?.confirmation && { confirmation: outcome.confirmation }),
    };
  }

  store(id, state, result = null, retry = false) {
    this.db
      .prepare(
        `INSERT INTO evm_outcomes VALUES(?,?,?,unixepoch())
      ON CONFLICT(id) DO UPDATE SET state=excluded.state,result=excluded.result,updated_at=excluded.updated_at`,
      )
      .run(id, state, result ? JSON.stringify(result) : null);
    if (['mined', 'reverted'].includes(state))
      this.db
        .prepare('INSERT OR REPLACE INTO evm_anchors VALUES(?,?,?,?)')
        .run(id, this.chainId, result.block_number, result.block_hash);
    else this.db.prepare('DELETE FROM evm_anchors WHERE id=?').run(id);
    if (retry)
      this.db.prepare('INSERT OR IGNORE INTO evm_recovery(chain_id,id) VALUES (?,?)').run(this.chainId, id);
    else this.db.prepare('DELETE FROM evm_recovery WHERE id=?').run(id);
  }

  // Reserve the relay in SQLite before crossing the RPC boundary. A crash
  // leaves an uncertain submission for the receipt worker, never a new send.
  claim(id, txHash) {
    const row = this.db.prepare('SELECT max(ordinal) AS n FROM evm_attempts WHERE id=?').get(id);
    if (row.n != null || this.outcome(id))
      throw problem(
        409,
        'submission_recorded',
        'Already submitted. Check status and confirm this exact hash.',
      );
    this.db.prepare("INSERT INTO evm_attempts VALUES(?,1,?,unixepoch(),'unknown')").run(id, txHash);
    this.store(id, 'unknown', null, true);
  }

  accepted(id) {
    this.db.prepare("UPDATE evm_attempts SET outcome='accepted' WHERE id=?").run(id);
    if (this.outcome(id)?.status === 'unknown') this.store(id, 'pending', null, true);
  }

  due() {
    return this.db
      .prepare(
        `SELECT q.id,q.position,i.tx_hash FROM evm_recovery q JOIN evm_intents i USING(id)
      WHERE q.chain_id=? ORDER BY q.position LIMIT 16`,
      )
      .all(this.chainId);
  }

  rotate({ id, position }) {
    // Move to the end without losing a job if the process exits.
    return this.db
      .prepare(
        `INSERT OR REPLACE INTO evm_recovery(chain_id,id)
      SELECT chain_id,id FROM evm_recovery WHERE id=? AND position=?`,
      )
      .run(id, position).changes;
  }
}
