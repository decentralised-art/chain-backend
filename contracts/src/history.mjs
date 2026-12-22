import { address, check, fields, hash, integer, problem } from './input.mjs';
import { header } from './rpc.mjs';
import { assertProfile, captureBlock, diagnostic, ensureBlock } from './history-tracing.mjs';
export { assertProfile, simulate } from './history-tracing.mjs';

const schema = `
CREATE TABLE IF NOT EXISTS evm_history_config (
  chain_id INTEGER PRIMARY KEY, genesis TEXT NOT NULL, first INTEGER NOT NULL,
  failed_block INTEGER, error TEXT
);
CREATE TABLE IF NOT EXISTS evm_history_blocks (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, hash TEXT NOT NULL, parent TEXT NOT NULL,
  tx_count INTEGER NOT NULL, timestamp INTEGER NOT NULL, PRIMARY KEY(chain_id,height)
);
CREATE TABLE IF NOT EXISTS evm_executions (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, tx_index INTEGER NOT NULL,
  tx_hash TEXT NOT NULL, success INTEGER NOT NULL,
  data TEXT NOT NULL, value TEXT NOT NULL, return_data TEXT NOT NULL, gas_used TEXT NOT NULL,
  PRIMARY KEY(chain_id,height,tx_index), UNIQUE(chain_id,tx_hash),
  FOREIGN KEY(chain_id,height) REFERENCES evm_history_blocks(chain_id,height) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS evm_observations (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, tx_index INTEGER NOT NULL,
  step INTEGER NOT NULL, ordinal INTEGER NOT NULL, kind TEXT NOT NULL,
  sender TEXT, target TEXT, body TEXT NOT NULL,
  PRIMARY KEY(chain_id,height,tx_index,step,ordinal),
  FOREIGN KEY(chain_id,height,tx_index) REFERENCES evm_executions(chain_id,height,tx_index) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS evm_history_to ON evm_observations(chain_id,target,height,tx_index,step);
CREATE INDEX IF NOT EXISTS evm_history_from ON evm_observations(chain_id,sender,height,tx_index,step);
CREATE TABLE IF NOT EXISTS evm_history_progress (
  chain_id INTEGER PRIMARY KEY,
  revision INTEGER NOT NULL,
  transactions INTEGER NOT NULL,
  receipt_count INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_history_evidence (
  chain_id INTEGER PRIMARY KEY,
  profile INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_invocations (
  chain_id INTEGER NOT NULL,height INTEGER NOT NULL,tx_index INTEGER NOT NULL,step INTEGER NOT NULL,
  target TEXT NOT NULL, selector TEXT,
  PRIMARY KEY(chain_id,height,tx_index,step),
  FOREIGN KEY(chain_id,height,tx_index) REFERENCES evm_executions(chain_id,height,tx_index) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS evm_invocation_target ON evm_invocations(chain_id,target,height,tx_index,step);
CREATE INDEX IF NOT EXISTS evm_invocation_selector ON evm_invocations(chain_id,selector,target,height,tx_index,step);
CREATE TABLE IF NOT EXISTS evm_history_gaps (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL,
  error TEXT NOT NULL, attempts INTEGER NOT NULL, category TEXT NOT NULL, receipts INTEGER NOT NULL,
  next_retry INTEGER NOT NULL, first_seen INTEGER NOT NULL,
  PRIMARY KEY(chain_id,height),
  FOREIGN KEY(chain_id,height) REFERENCES evm_history_blocks(chain_id,height) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS evm_retry_schedule ON evm_history_gaps(chain_id,next_retry,height);
CREATE TABLE IF NOT EXISTS evm_created (
  chain_id INTEGER NOT NULL,height INTEGER NOT NULL,tx_index INTEGER NOT NULL,step INTEGER NOT NULL,
  target TEXT NOT NULL, sender TEXT NOT NULL, selector TEXT, body TEXT NOT NULL,
  PRIMARY KEY(chain_id,height,tx_index,step),
  FOREIGN KEY(chain_id,height,tx_index) REFERENCES evm_executions(chain_id,height,tx_index) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS evm_created_target ON evm_created(chain_id,target,height,tx_index,step);
CREATE INDEX IF NOT EXISTS evm_created_sender ON evm_created(chain_id,sender,height,tx_index,step);
CREATE INDEX IF NOT EXISTS evm_created_selector ON evm_created(chain_id,selector,height,tx_index,step);`;

function atomic(db, fn) {
  db.exec('BEGIN IMMEDIATE');
  try {
    fn();
    db.exec('COMMIT');
  } catch (e) {
    db.exec('ROLLBACK');
    throw e;
  }
}

// Read cursors pin a closed range and a history revision. An append past the
// range is harmless, while a reorg or a repaired gap invalidates the cursor.
function readCursor(value, filter, revision) {
  if (value === undefined) return null;
  let c;
  try {
    if (typeof value === 'string' && value.length <= 2048 && /^[a-zA-Z0-9_-]+$/.test(value))
      c = JSON.parse(Buffer.from(value, 'base64url').toString('utf8'));
  } catch {
    /* Invalid cursor. */
  }
  check(
    c &&
      c.filter === filter &&
      Array.isArray(c.key) &&
      c.key.length === 4 &&
      c.key.every((x) => Number.isSafeInteger(x) && x >= 0),
    'Invalid history cursor',
  );
  integer(c.end, 'cursor block');
  integer(c.last, 'cursor height');
  if (c.revision !== revision)
    throw problem(409, 'stale_cursor', 'Indexed history changed. Restart the query.');
  return c;
}

function pageCursor(filter, revision, end, last, anchor, rows, truncated) {
  if (!truncated) return null;
  const row = rows.at(-1);
  const key = [row.block_number, row.tx_index, row.step, row.ordinal];
  return Buffer.from(JSON.stringify({ filter, revision, end, last, anchor, key })).toString('base64url');
}

export class ExecutionIndex {
  #tail = Promise.resolve();
  constructor(svc, first = 0, { initialize = true } = {}) {
    this.svc = svc;
    this.chain = svc.chainId;
    this.rpc = svc.rpc;
    this.reference = svc.reference;
    this.db = svc.db;
    this.first = integer(first, 'first block');
    const { db, chain } = this;
    db.exec('PRAGMA busy_timeout=5000');
    if (!initialize) return;
    db.exec(schema);
    atomic(db, () => {
      if (
        !db
          .prepare('PRAGMA table_info(evm_history_gaps)')
          .all()
          .some((column) => column.name === 'first_seen')
      ) {
        db.exec('ALTER TABLE evm_history_gaps ADD COLUMN first_seen INTEGER NOT NULL DEFAULT 0');
        db.prepare('UPDATE evm_history_gaps SET first_seen=?').run(Date.now());
      }
      if (svc.genesisHash)
        db.prepare('INSERT OR IGNORE INTO evm_history_config(chain_id,genesis,first) VALUES(?,?,?)').run(
          chain,
          svc.genesisHash,
          this.first,
        );
      const created = db.prepare('INSERT OR IGNORE INTO evm_history_progress VALUES (?,1,0,0)').run(chain);
      const evidence = db.prepare('SELECT profile FROM evm_history_evidence WHERE chain_id=?').get(chain);
      if (evidence && ![1, 2].includes(evidence.profile))
        throw problem(409, 'index_profile', 'Unknown history evidence version');
      const profile = this.reference ? 2 : 1;
      if (!created.changes && evidence?.profile === profile) return;
      db.prepare('INSERT OR REPLACE INTO evm_history_evidence VALUES (?,?)').run(chain, profile);
      // A primary-only checkpoint must be replayed before it can advertise
      // comparison. Already compared traces also satisfy primary-only policy.
      if (!created.changes && evidence?.profile === 2 && profile === 1) {
        this.#recount();
        return;
      }
      for (const table of ['evm_created', 'evm_invocations', 'evm_observations'])
        db.prepare('DELETE FROM ' + table + ' WHERE chain_id=?').run(chain);
      // Receipts alone do not verify writes or empty traces. Require replay
      // for populated blocks without an evidence checkpoint.
      db.prepare(
        `INSERT OR IGNORE INTO evm_history_gaps
        SELECT chain_id,height,'legacy_retrace',0,'evidence',1,0,? FROM evm_history_blocks
        WHERE chain_id=? AND tx_count>0`,
      ).run(Date.now(), chain);
      this.#recount();
    });
  }

  #state() {
    return this.db.prepare('SELECT * FROM evm_history_config WHERE chain_id=?').get(this.chain);
  }

  #checkEvidence() {
    const current = this.db
      .prepare('SELECT profile FROM evm_history_evidence WHERE chain_id=?')
      .get(this.chain);
    if (current?.profile !== (this.reference ? 2 : 1))
      throw problem(409, 'index_profile', 'Trace policy changed. Reopen this index.');
  }

  #progress() {
    this.#checkEvidence();
    return this.db.prepare('SELECT * FROM evm_history_progress WHERE chain_id=?').get(this.chain);
  }

  #last() {
    return this.db
      .prepare('SELECT height,hash FROM evm_history_blocks WHERE chain_id=? ORDER BY height DESC LIMIT 1')
      .get(this.chain);
  }

  #stored(n) {
    return this.db
      .prepare('SELECT hash FROM evm_history_blocks WHERE chain_id=? AND height=?')
      .get(this.chain, n)?.hash;
  }

  #counts(end) {
    return this.db
      .prepare(
        `SELECT coalesce(sum(CASE WHEN g.height IS NULL THEN b.tx_count ELSE 0 END),0) transactions,
      coalesce(sum(b.tx_count),0) receipt_count FROM evm_history_blocks b
      LEFT JOIN evm_history_gaps g USING(chain_id,height) WHERE b.chain_id=? AND b.height<=?`,
      )
      .get(this.chain, end);
  }

  #recount() {
    const totals = this.#counts(Number.MAX_SAFE_INTEGER);
    this.db
      .prepare(
        `UPDATE evm_history_progress SET transactions=?,receipt_count=?,revision=revision+1 WHERE chain_id=?`,
      )
      .run(totals.transactions, totals.receipt_count, this.chain);
  }

  // Determine the largest verified local prefix without changing persistent data.
  async #view() {
    const tip = await this.svc.tip();
    const genesis = this.svc.genesisHash ?? (await header(this.rpc, 0)).hash;
    const settings = this.#state();
    if (settings && (settings.genesis !== genesis || settings.first !== this.first))
      throw problem(
        409,
        'index_identity',
        'Use a separate data directory for a different genesis or starting block',
      );
    const progress = this.#progress();
    const end = this.#last();
    const view = { genesis, tip, progress, last: this.first - 1, source_state: 'current' };
    if (!end) return view;
    let high = Math.min(end.height, tip);
    if (high < this.first) return { ...view, source_state: 'provider_behind' };
    const anchor = await header(this.rpc, high);
    if (this.#stored(high) === anchor.hash) {
      return { ...view, last: high, source_state: high < end.height ? 'provider_behind' : 'current' };
    }
    let low = this.first - 1;
    while (high > low + 1) {
      const mid = low + Math.floor((high - low) / 2);
      if (this.#stored(mid) === (await header(this.rpc, mid)).hash) low = mid;
      else high = mid;
    }
    return { ...view, last: low, source_state: 'reorg_pending', anchor };
  }

  // Every SQLite result below is materialized synchronously. A writer can
  // await a remote trace without delaying a read of already published data.
  #reading;
  async #read(fn) {
    assertProfile(this.svc);
    for (let n = 0; n < 3; n++) {
      // Coalesce only checks that are still in flight. Never cache the tip
      // between requests or share the writer's pending work.
      this.#reading ??= this.#view().finally(() => {
        this.#reading = undefined;
      });
      const view = { ...(await this.#reading) };
      // The worker can commit between any two SQLite statements. Pin only
      // synchronous reads, never a transaction spanning an awaited RPC.
      this.db.exec('BEGIN');
      try {
        const progress = this.#progress();
        if (view.progress.revision !== progress.revision) continue;
        const current = this.#last()?.height ?? this.first - 1;
        view.progress = progress;
        if (current !== view.last && view.source_state === 'current') {
          view.progress = { ...this.#counts(view.last), revision: progress.revision };
        }
        return fn(view, this.#coverage(view));
      } finally {
        this.db.exec('ROLLBACK');
      }
    }
    throw problem(409, 'index_busy', 'The index changed during this read. Retry.');
  }

  async #reconcile(view) {
    const { chain, db } = this;
    if (view.source_state === 'provider_behind') return false;
    if (view.source_state === 'reorg_pending') {
      // A low tip by itself cannot justify deleting already indexed data.
      // Verify a conflicting branch twice and its parent before rewinding.
      await ensureBlock(this.rpc, view.anchor);
      if (view.last >= this.first)
        await ensureBlock(this.rpc, { number: view.last, hash: this.#stored(view.last) });
      atomic(db, () => {
        db.prepare('DELETE FROM evm_history_blocks WHERE chain_id=? AND height>?').run(chain, view.last);
        db.prepare('UPDATE evm_history_config SET failed_block=NULL,error=NULL WHERE chain_id=?').run(chain);
        this.#recount();
      });
    }
    db.prepare('INSERT OR IGNORE INTO evm_history_config(chain_id,genesis,first) VALUES(?,?,?)').run(
      chain,
      view.genesis,
      this.first,
    );
    return true;
  }

  #coverage(view) {
    const { progress, source_state, tip, last } = view;
    const stale = source_state !== 'current';
    const state = this.#state();
    const gaps = this.db
      .prepare(
        `SELECT height AS block_number,error,attempts,category,receipts
      FROM evm_history_gaps WHERE chain_id=? AND height<=? ORDER BY height LIMIT 64`,
      )
      .all(this.chain, last)
      .map((g) => ({ ...g, receipts: Boolean(g.receipts) }));
    const gap_count =
      gaps.length === 64
        ? this.db
            .prepare('SELECT count(*) n FROM evm_history_gaps WHERE chain_id=? AND height<=?')
            .get(this.chain, last).n
        : gaps.length;
    const firstGap = gaps[0];
    const oldest = firstGap
      ? this.db
          .prepare('SELECT min(first_seen) started FROM evm_history_gaps WHERE chain_id=? AND height<=?')
          .get(this.chain, last).started
      : null;
    const through = firstGap ? firstGap.block_number - 1 : last;
    const missingReceipt = this.db
      .prepare('SELECT min(height) h FROM evm_history_gaps WHERE chain_id=? AND height<=? AND receipts=0')
      .get(this.chain, last).h;
    const verified = (height) => (height < this.first ? null : height);
    const failed = state?.failed_block != null && state.failed_block <= tip && state.failed_block > last;
    const count = stale ? this.#counts(last) : progress;
    return {
      chain_id: this.chain,
      from_block: this.first,
      tip,
      indexed_through: verified(through),
      verified_through: {
        headers: verified(last),
        receipts: verified(missingReceipt === null ? last : missingReceipt - 1),
        frames: verified(through),
        accesses: verified(through),
      },
      block_hash: through >= this.first ? this.#stored(through) : null,
      complete: !stale && through === tip && through >= this.first && !failed,
      transactions: count.transactions,
      receipt_count: count.receipt_count,
      failed_block: firstGap?.block_number ?? (failed ? state.failed_block : null),
      error: firstGap?.error ?? (failed ? state.error : null),
      scanned_through: last >= this.first ? last : null,
      revision: progress.revision,
      stale,
      source_state,
      evidence_source: this.reference ? 'compared' : 'primary',
      oldest_gap_seconds: oldest === null ? null : Math.max(0, Math.floor((Date.now() - oldest) / 1000)),
      gap_count,
      gaps,
    };
  }

  #commit(block, previous) {
    const { db, chain } = this;
    const insertTx = db.prepare(`INSERT INTO evm_executions
      (chain_id,height,tx_index,tx_hash,success,data,value,return_data,gas_used) VALUES(?,?,?,?,?,?,?,?,?)`);
    const insertRow = db.prepare(`INSERT INTO evm_observations
      (chain_id,height,tx_index,step,ordinal,kind,sender,target,body) VALUES(?,?,?,?,?,?,?,?,?)`);
    const create = db.prepare('INSERT INTO evm_created VALUES(?,?,?,?,?,?,?,?)');
    const invoke = db.prepare('INSERT INTO evm_invocations VALUES(?,?,?,?,?,?)');
    atomic(db, () => {
      this.#checkEvidence();
      const height = block.number;
      const keepReceipts = previous?.receipts && !block.receipts;
      if (!keepReceipts) {
        if (previous)
          db.prepare('DELETE FROM evm_history_blocks WHERE chain_id=? AND height=?').run(chain, height);
        db.prepare(
          `INSERT INTO evm_history_blocks (chain_id,height,hash,parent,tx_count,timestamp)
           VALUES(?,?,?,?,?,?)`,
        ).run(chain, height, block.hash, block.parent, block.txs.length, block.timestamp);
        for (const [i, t] of block.txs.entries()) {
          insertTx.run(chain, height, i, t.txHash, Number(t.success), t.data, t.value, t.rawOutput, t.gas);
          const selector = t.to && t.data.length >= 10 ? t.data.slice(0, 10) : null;
          for (const row of t.rows) {
            insertRow.run(chain, height, i, ...row);
            if (row[2] !== 'call') continue;
            const frame = JSON.parse(row[5]);
            if (!frame.success || frame.reverted || !frame.to || !frame.from) continue;
            if (frame.op === 'CREATE' || frame.op === 'CREATE2') {
              create.run(chain, height, i, frame.step, frame.to, frame.from, selector, row[5]);
            } else {
              // There is no calldata for an inner frame in the memory-free profile.
              invoke.run(chain, height, i, frame.step, frame.to, frame.op === 'TX' ? selector : null);
            }
          }
        }
        db.prepare(
          `UPDATE evm_history_progress SET transactions=transactions+?,receipt_count=receipt_count+?,
          revision=revision+? WHERE chain_id=?`,
        ).run(
          block.failure ? 0 : block.txs.length,
          block.txs.length - (previous?.tx_count ?? 0),
          previous ? 1 : 0,
          chain,
        );
      }
      if (block.failure) {
        const { error, category } = block.failure;
        const attempts = (previous?.attempts ?? 0) + 1;
        const wait = attempts === 1 ? 0 : Math.min(3600, 2 ** Math.min(12, attempts));
        db.prepare('INSERT OR REPLACE INTO evm_history_gaps VALUES (?,?,?,?,?,?,?,?)').run(
          chain,
          height,
          error,
          attempts,
          category,
          Number(keepReceipts || block.receipts),
          Date.now() + wait * 1000,
          previous?.first_seen ?? Date.now(),
        );
      }
      if (!previous)
        db.prepare('UPDATE evm_history_config SET failed_block=NULL,error=NULL WHERE chain_id=?').run(chain);
    });
  }

  async #repair(limit, force) {
    if (!limit) return 0;
    const { db, chain } = this;
    const rows = db
      .prepare(
        `SELECT g.*,b.hash,b.parent,b.tx_count FROM evm_history_gaps g
      JOIN evm_history_blocks b USING(chain_id,height)
      WHERE chain_id=? AND (? OR (next_retry<=? AND (category!='limit' OR attempts<2)))
      ORDER BY attempts,height LIMIT ?`,
      )
      .all(chain, Number(force), Date.now(), limit);
    let used = 0,
      heavy = false;
    for (const g of rows) {
      // Try at most one expensive block per batch. A second limit violation
      // requires explicit operator action, leaving later blocks available.
      const expensive = g.category === 'limit';
      if (expensive && heavy) continue;
      heavy ||= expensive;
      ++used;
      try {
        const block = await captureBlock(this.rpc, g.height, g.parent, g.hash, expensive, this.reference);
        this.#commit(block, g);
      } catch (e) {
        if (e.code === 'reorg' || e.code === 'index_profile') throw e;
        const { error, category } = diagnostic(e);
        db.prepare(
          `UPDATE evm_history_gaps SET error=?,category=?,attempts=attempts+1,next_retry=?
          WHERE chain_id=? AND height=?`,
        ).run(error, category, Date.now() + 5000, chain, g.height);
      }
    }
    return used;
  }

  advance(body) {
    fields(body, ['chain_id', 'max_blocks', 'retry_heavy']);
    this.svc.assertChain(body.chain_id);
    assertProfile(this.svc);
    const max = integer(body.max_blocks === undefined ? 16 : body.max_blocks, 'max_blocks', 1, 128);
    check(body.retry_heavy === undefined || typeof body.retry_heavy === 'boolean', 'Invalid retry_heavy');
    const job = this.#tail.then(async () => {
      const view = await this.#view();
      if (!(await this.#reconcile(view))) return this.#coverage(view);
      const start = view.last + 1;
      const repairBudget = start > view.tip || body.retry_heavy ? max : Math.floor(max / 4);
      const spent = await this.#repair(repairBudget, body.retry_heavy === true);
      let parent = this.#stored(view.last);
      for (let n = start; n <= view.tip && n < start + max - spent; n++) {
        try {
          const block = await captureBlock(this.rpc, n, parent, null, false, this.reference);
          this.#commit(block, null);
          parent = block.hash;
        } catch (e) {
          // Without a trustworthy header no descendant can be anchored.
          if (e.code === 'index_profile') throw e;
          const { error } = diagnostic(e);
          this.db
            .prepare('UPDATE evm_history_config SET failed_block=?,error=? WHERE chain_id=?')
            .run(n, error, this.chain);
          break;
        }
      }
      return this.status();
    });
    this.#tail = job.catch(() => {});
    return job;
  }

  status() {
    return this.#read((view, coverage) => coverage);
  }

  async execution(txHash, { receipt_only = false } = {}) {
    const tx_hash = hash(txHash, 'tx_hash');
    check(typeof receipt_only === 'boolean', 'Invalid receipt_only');
    return this.#read(({ last }, coverage) => {
      const row = this.db
        .prepare(
          `SELECT t.height AS block_number,b.hash AS block_hash,b.timestamp AS block_timestamp,
        t.tx_index,t.success,t.data,t.value,t.return_data,t.gas_used,(g.height IS NULL) trace_available
        FROM evm_executions t JOIN evm_history_blocks b USING(chain_id,height)
        LEFT JOIN evm_history_gaps g USING(chain_id,height)
        WHERE t.chain_id=? AND t.tx_hash=? AND t.height<=?`,
        )
        .get(this.chain, tx_hash, last);
      if (!row) throw problem(404, 'not_indexed', 'Transaction absent from verified index. Check coverage.');
      if (!row.trace_available && !receipt_only)
        throw problem(409, 'trace_pending', 'Receipt available. Trace incomplete.');
      const result = {
        chain_id: this.chain,
        tx_hash,
        ...row,
        success: Boolean(row.success),
        stale: coverage.stale,
        source_state: coverage.source_state,
        trace_available: Boolean(row.trace_available),
        receipt_only,
        frames: [],
        accesses: [],
      };
      if (receipt_only) {
        delete result.return_data;
        return result;
      }
      const rows = this.db
        .prepare(
          `SELECT kind,body FROM evm_observations WHERE chain_id=? AND height=? AND tx_index=?
        ORDER BY step,ordinal`,
        )
        .all(this.chain, row.block_number, row.tx_index);
      for (const r of rows) (r.kind === 'call' ? result.frames : result.accesses).push(JSON.parse(r.body));
      return result;
    });
  }

  #countsByRange = new Map();

  #page(view, coverage, query, filter) {
    const c = readCursor(query.cursor, filter, coverage.revision);
    if (c && (c.last > view.last || c.end > view.tip || c.anchor !== this.#stored(c.last)))
      throw problem(409, 'stale_cursor', 'Requested snapshot cannot be verified');
    const end = c?.end ?? query.to_block ?? view.tip;
    const last = c?.last ?? Math.min(end, view.last);
    const start = query.from_block ?? this.first;
    check(end >= start && last <= end && last <= view.last, 'Invalid block range');
    const gap = this.db
      .prepare(
        `SELECT height FROM evm_history_gaps
      WHERE chain_id=? AND height BETWEEN ? AND ? LIMIT 1`,
      )
      .get(this.chain, start, end);
    const complete = start >= this.first && end <= last && !gap && !coverage.stale;
    if (query.strict && !complete)
      throw problem(409, 'incomplete_range', 'Selected range is outside verified coverage');
    return { start, end, last, complete, key: c?.key ?? [-1, -1, -1, -1] };
  }

  async observations(rawAddress, query = {}) {
    const root = address(rawAddress);
    const {
      direction = 'out',
      kind = 'call',
      from_block = this.first,
      to_block,
      strict = false,
      limit = 50,
      offset = 0,
      cursor,
    } = query;
    check(
      ['out', 'in'].includes(direction) && ['call', 'access', 'all'].includes(kind),
      'Unknown direction or kind',
    );
    check(typeof strict === 'boolean', 'Invalid strict flag');
    integer(from_block, 'from_block');
    integer(limit, 'limit', 1, 200);
    integer(offset, 'offset');
    if (to_block !== undefined) integer(to_block, 'to_block');
    check(!cursor || offset === 0, 'Use cursor or offset');
    const filter = JSON.stringify([
      this.chain,
      this.first,
      root,
      direction,
      kind,
      from_block,
      to_block,
      strict,
    ]);
    return this.#read((view, coverage) => {
      const { start, end, last, complete, key } = this.#page(view, coverage, query, filter);
      const column = direction === 'out' ? 'sender' : 'target';
      const where =
        ` WHERE o.chain_id=? AND o.${column}=? AND o.height BETWEEN ? AND ?
          AND NOT EXISTS (SELECT 1 FROM evm_history_gaps g WHERE g.chain_id=o.chain_id AND g.height=o.height)` +
        (kind === 'all' ? '' : ' AND o.kind=?');
      const args = [this.chain, root, start, last];
      if (kind !== 'all') args.push(kind);
      const cacheKey = JSON.stringify([filter, last, coverage.revision]);
      let total = this.#countsByRange.get(cacheKey);
      if (total === undefined) {
        total = this.db.prepare('SELECT count(*) AS n FROM evm_observations o' + where).get(...args).n;
        if (this.#countsByRange.size >= 256) this.#countsByRange.clear();
        this.#countsByRange.set(cacheKey, total);
      }
      const rows = this.db
        .prepare(
          `SELECT t.tx_hash,b.hash AS block_hash,o.height AS block_number,o.tx_index,o.step,o.ordinal,o.kind,o.body
        FROM evm_observations o JOIN evm_executions t USING(chain_id,height,tx_index)
        JOIN evm_history_blocks b USING(chain_id,height)` +
            where +
            ` AND (o.height,o.tx_index,o.step,o.ordinal)>(?,?,?,?)
          ORDER BY o.height,o.tx_index,o.step,o.ordinal LIMIT ? OFFSET ?`,
        )
        .all(...args, ...key, limit + 1, offset);
      const truncated = rows.length > limit;
      if (truncated) rows.pop();
      const items = rows.map(({ body, step, ordinal, ...row }) => ({
        ...row,
        [row.kind === 'call' ? 'frame' : 'access']: JSON.parse(body),
      }));
      return {
        chain_id: this.chain,
        address: root,
        direction,
        kind,
        from_block: start,
        to_block: end,
        coverage,
        complete,
        total,
        truncated,
        next_cursor: pageCursor(filter, coverage.revision, end, last, this.#stored(last), rows, truncated),
        items,
      };
    });
  }

  async creations(query = {}) {
    const {
      creator,
      address: target,
      selector,
      selector_scope = 'any',
      used,
      limit = 50,
      strict = false,
    } = query;
    check(['any', 'creation', 'usage'].includes(selector_scope), 'Invalid selector_scope');
    check(selector !== undefined || selector_scope === 'any', 'Selector scope requires a selector');
    check(used === undefined || typeof used === 'boolean', 'Invalid used flag');
    integer(limit, 'limit', 1, 200);
    check(typeof strict === 'boolean', 'Invalid strict flag');
    check(
      selector === undefined || (typeof selector === 'string' && /^0x[0-9a-f]{8}$/i.test(selector)),
      'Invalid selector',
    );
    const filters = {
      sender: creator === undefined ? undefined : address(creator),
      target: target === undefined ? undefined : address(target),
    };
    const method = selector?.toLowerCase() ?? null;
    const filter = JSON.stringify([
      this.chain,
      this.first,
      'creations',
      filters,
      method,
      selector_scope,
      used,
      strict,
    ]);
    return this.#read((view, coverage) => {
      const { end, last, complete, key } = this.#page(view, coverage, query, filter);
      // Restrict each use to the lifetime of this creation on the pinned branch.
      // An address may have been destroyed and later created again.
      const invocation = (match) => `EXISTS (
        SELECT 1 FROM evm_invocations i WHERE i.chain_id=c.chain_id AND i.target=c.target
        AND (i.height,i.tx_index,i.step)>(c.height,c.tx_index,c.step) AND i.height<=?
        ${match ? 'AND i.selector=?' : ''}
        AND NOT EXISTS (
          SELECT 1 FROM evm_created n WHERE n.chain_id=c.chain_id AND n.target=c.target
          AND (n.height,n.tx_index,n.step)>(c.height,c.tx_index,c.step)
          AND (n.height,n.tx_index,n.step)<(i.height,i.tx_index,i.step)
        ))`;
      let where = ' WHERE c.chain_id=? AND c.height<=?';
      const args = [last, last, method, this.chain, last];
      for (const [name, value] of Object.entries(filters)) {
        if (value !== undefined) {
          where += ' AND c.' + name + '=?';
          args.push(value);
        }
      }
      if (method) {
        if (selector_scope === 'usage') where += ' AND matched_usage=1';
        else {
          where +=
            selector_scope === 'creation' ? ' AND c.selector=?' : ' AND (c.selector=? OR matched_usage=1)';
          args.push(method);
        }
      }
      if (used !== undefined) {
        where += ' AND used=?';
        args.push(Number(used));
      }
      const rows = this.db
        .prepare(
          `SELECT t.tx_hash,b.hash block_hash,c.height block_number,c.tx_index,c.step,0 ordinal,
          c.sender creator,c.target address,c.selector,c.body,
          ${invocation(false)} used,${invocation(true)} matched_usage FROM evm_created c
          JOIN evm_executions t USING(chain_id,height,tx_index) JOIN evm_history_blocks b USING(chain_id,height)` +
            where +
            ' AND (c.height,c.tx_index,c.step)>(?,?,?) ORDER BY c.height,c.tx_index,c.step LIMIT ?',
        )
        .all(...args, ...key.slice(0, 3), limit + 1);
      const truncated = rows.length > limit;
      if (truncated) rows.pop();
      const items = rows.map(({ body, step, ordinal, used, matched_usage, ...row }) => ({
        ...row,
        used: Boolean(used),
        matched_usage: Boolean(matched_usage),
        frame: JSON.parse(body),
      }));
      return {
        chain_id: this.chain,
        coverage,
        complete,
        truncated,
        next_cursor: pageCursor(filter, coverage.revision, end, last, this.#stored(last), rows, truncated),
        items,
      };
    });
  }
}
