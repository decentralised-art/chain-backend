import { ZeroAddress, isHexString } from 'ethers';
import { address, check, fields, hash, integer, problem } from './input.mjs';
import { header, number, pinned, quantity } from './rpc.mjs';
import { decodeTrace } from './trace.mjs';

// The supported local profile supplies opcode logs with full stacks and historical state.
const options = Object.freeze({ disableMemory: true, disableStorage: true });
const MAX_TX_PER_BLOCK = 4096;
const MAX_BLOCK_BYTES = 32 * 1024 * 1024;
const MAX_TRACE_ROWS = 100000;

export function assertProfile(svc) {
  if (svc.chainId !== 31337)
    throw problem(409, 'unsupported_chain', 'Execution analysis requires the local chain 31337');
}

function requireEvidence(ok, message) {
  if (!ok) throw problem(502, 'incomplete_evidence', message);
}

function output(trace) {
  requireEvidence(typeof trace.returnValue === 'string', 'Missing trace result');
  const raw = trace.returnValue.startsWith('0x') ? trace.returnValue : '0x' + trace.returnValue;
  requireEvidence(isHexString(raw, true), 'Invalid trace result');
  return raw.toLowerCase();
}

async function ensureBlock(rpc, block) {
  if ((await header(rpc, block.number)).hash !== block.hash)
    throw problem(409, 'reorg', 'Block changed while evaluating execution');
}

function decode(trace, context) {
  if (trace?.structLogs?.length > MAX_TRACE_ROWS)
    throw problem(422, 'trace_limit', 'Trace exceeds the local step budget');
  return decodeTrace(trace, context);
}

export async function simulate(svc, body) {
  assertProfile(svc);
  const ctx = await svc.callContext(body);
  const { tx, block } = ctx;
  tx.from ??= ZeroAddress;
  // Hardhat takes a numeric tag for debug_traceCall. Recheck the canonical
  // block after tracing. No signed transaction or persistent index entry.
  const trace = await svc.rpc('debug_traceCall', [tx, quantity(block.number), options]);
  const tree = decode(trace, tx);
  const success = !trace.failed;
  requireEvidence(
    typeof trace.returnValue === 'string' && Number.isSafeInteger(trace.gas) && trace.gas >= 0,
    'Missing execution output',
  );
  const raw = output(trace);
  if (success) {
    const expected = await pinned(svc.rpc, 'eth_call', [tx], block);
    requireEvidence(
      isHexString(expected, true) && expected.toLowerCase() === raw,
      'Simulation output does not match the pinned call',
    );
  }
  await ensureBlock(svc.rpc, block);
  const value = svc.callResult(success ? ctx : { ...ctx, iface: null }, raw);
  return { ...value, simulated: true, success, gas_used: String(trace.gas), ...tree };
}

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
CREATE INDEX IF NOT EXISTS evm_history_from ON evm_observations(chain_id,sender,height,tx_index,step);`;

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

// Store one contiguous prefix. A failed block never advances coverage and
// cannot expose a subset of its transactions. One serialized writer per service.
export class ExecutionIndex {
  #tail = Promise.resolve();
  constructor(svc, first = 0) {
    this.svc = svc;
    this.chain = svc.chainId;
    this.rpc = svc.rpc;
    this.db = svc.db;
    this.first = integer(first, 'first block');
    this.db.exec(schema);
  }

  #serial(fn) {
    assertProfile(this.svc);
    const job = this.#tail.then(fn);
    this.#tail = job.catch(() => {});
    return job;
  }

  #state() {
    return this.db.prepare('SELECT * FROM evm_history_config WHERE chain_id=?').get(this.chain);
  }

  #last() {
    return this.db
      .prepare('SELECT height,hash FROM evm_history_blocks WHERE chain_id=? ORDER BY height DESC LIMIT 1')
      .get(this.chain);
  }

  async #canonical() {
    const tip = await this.svc.tip();
    const genesis = this.svc.genesisHash ?? (await header(this.rpc, 0)).hash;
    this.db
      .prepare('INSERT OR IGNORE INTO evm_history_config(chain_id,genesis,first) VALUES(?,?,?)')
      .run(this.chain, genesis, this.first);
    const settings = this.#state();
    if (settings.genesis !== genesis || settings.first !== this.first)
      throw problem(
        409,
        'index_identity',
        'Use a separate data directory for a different genesis or starting block',
      );
    const end = this.#last();
    if (!end) return tip;
    // A block hash commits to its ancestors. Find the last shared block even
    // when an RPC reset shortens the chain or replaces a run of empty blocks.
    const matches = async (n) => {
      const stored = this.db
        .prepare('SELECT hash FROM evm_history_blocks WHERE chain_id=? AND height=?')
        .get(this.chain, n);
      return stored?.hash === (await header(this.rpc, n)).hash;
    };
    let high = Math.min(end.height, tip);
    let common = this.first - 1;
    if (high >= this.first && (await matches(high))) common = high;
    else {
      while (high > common + 1) {
        const mid = common + Math.floor((high - common) / 2);
        if (await matches(mid)) common = mid;
        else high = mid;
      }
    }
    if (common < end.height) {
      atomic(this.db, () => {
        this.db
          .prepare('DELETE FROM evm_history_blocks WHERE chain_id=? AND height>?')
          .run(this.chain, common);
        this.db
          .prepare('UPDATE evm_history_config SET failed_block=NULL,error=NULL WHERE chain_id=?')
          .run(this.chain);
      });
    }
    return tip;
  }

  #coverage(tip) {
    const last = this.#last(),
      state = this.#state();
    const failed = state.failed_block != null && state.failed_block <= tip;
    const count = this.db
      .prepare('SELECT count(*) AS n FROM evm_executions WHERE chain_id=?')
      .get(this.chain).n;
    return {
      chain_id: this.chain,
      from_block: this.first,
      tip,
      indexed_through: last?.height ?? null,
      block_hash: last?.hash ?? null,
      complete: !!last && last.height === tip && !failed,
      transactions: count,
      failed_block: failed ? state.failed_block : null,
      error: failed ? state.error : null,
    };
  }

  async #capture(height, parent) {
    const rpc = this.rpc;
    const raw = await rpc('eth_getBlockByNumber', [quantity(height), true]);
    requireEvidence(
      raw &&
        number(raw.number) === height &&
        isHexString(raw.hash, 32) &&
        isHexString(raw.parentHash, 32) &&
        Array.isArray(raw.transactions),
      'Missing canonical block data',
    );
    const block = {
      number: height,
      hash: raw.hash.toLowerCase(),
      timestamp: number(raw.timestamp),
      parent: raw.parentHash.toLowerCase(),
      txs: [],
    };
    requireEvidence(!parent || block.parent === parent, 'Block does not extend the indexed chain');
    if (raw.transactions.length > MAX_TX_PER_BLOCK)
      throw problem(422, 'block_limit', 'Too many transactions');
    const count = number(await rpc('eth_getBlockTransactionCountByHash', [block.hash]));
    requireEvidence(raw.transactions.length === count, 'Incomplete block transaction list');
    const seen = new Set();
    let size = 0;
    for (const [i, tx] of raw.transactions.entries()) {
      requireEvidence(
        tx &&
          isHexString(tx.hash, 32) &&
          isHexString(tx.blockHash, 32) &&
          tx.blockHash.toLowerCase() === block.hash &&
          number(tx.blockNumber) === height &&
          number(tx.transactionIndex) === i &&
          isHexString(tx.input, true) &&
          isHexString(tx.from, 20) &&
          (tx.to === null || isHexString(tx.to, 20)) &&
          typeof tx.value === 'string' &&
          /^0x[0-9a-f]{1,64}$/i.test(tx.value),
        'Transaction does not match the requested block',
      );
      const txHash = tx.hash.toLowerCase();
      requireEvidence(!seen.has(txHash), 'Duplicate transaction in block');
      seen.add(txHash);
      const receipt = await rpc('eth_getTransactionReceipt', [txHash]);
      requireEvidence(
        receipt &&
          isHexString(receipt.blockHash, 32) &&
          receipt.blockHash.toLowerCase() === block.hash &&
          isHexString(receipt.transactionHash, 32) &&
          receipt.transactionHash.toLowerCase() === txHash &&
          number(receipt.blockNumber) === height &&
          number(receipt.transactionIndex) === i &&
          [0, 1].includes(number(receipt.status)) &&
          isHexString(receipt.from, 20) &&
          (receipt.to === null || isHexString(receipt.to, 20)) &&
          receipt.from.toLowerCase() === tx.from.toLowerCase() &&
          receipt.to?.toLowerCase() === tx.to?.toLowerCase(),
        'Receipt is missing or belongs to a different block or transaction',
      );
      const success = number(receipt.status) === 1;
      if (success && receipt.to === null)
        requireEvidence(isHexString(receipt.contractAddress, 20), 'Missing creation address');
      const trace = await rpc('debug_traceTransaction', [txHash, options]);
      requireEvidence(
        Number.isSafeInteger(trace?.gas) && trace.gas === number(receipt.gasUsed),
        'Trace gas differs from receipt',
      );
      const { frames, accesses } = decode(trace, {
        from: receipt.from,
        to: receipt.to,
        contractAddress: receipt.contractAddress,
        success,
      });
      const rawOutput = output(trace);
      size += tx.input.length + rawOutput.length;
      const rows = [];
      for (const [kind, items] of [
        ['call', frames],
        ['access', accesses],
      ]) {
        for (const item of items) {
          const data = JSON.stringify(item);
          size += data.length;
          if (size > MAX_BLOCK_BYTES)
            throw problem(422, 'block_limit', 'Block exceeds decoded observation budget');
          rows.push([item.step, rows.length, kind, item.from, item.to, data]);
        }
      }
      block.txs.push({
        txHash,
        success,
        rows,
        data: tx.input.toLowerCase(),
        value: BigInt(tx.value).toString(),
        rawOutput,
        gas: String(trace.gas),
      });
    }
    await ensureBlock(rpc, block);
    return block;
  }

  #commit(block) {
    const db = this.db,
      chain = this.chain;
    const txInsert = db.prepare(
      'INSERT INTO evm_executions(chain_id,height,tx_index,tx_hash,success,data,value,return_data,gas_used) VALUES(?,?,?,?,?,?,?,?,?)',
    );
    const rowInsert =
      db.prepare(`INSERT INTO evm_observations(chain_id,height,tx_index,step,ordinal,kind,sender,target,body)
      VALUES(?,?,?,?,?,?,?,?,?)`);
    atomic(db, () => {
      db.prepare(
        'INSERT INTO evm_history_blocks(chain_id,height,hash,parent,tx_count,timestamp) VALUES(?,?,?,?,?,?)',
      ).run(chain, block.number, block.hash, block.parent, block.txs.length, block.timestamp);
      for (const [i, tx] of block.txs.entries()) {
        txInsert.run(
          chain,
          block.number,
          i,
          tx.txHash,
          Number(tx.success),
          tx.data,
          tx.value,
          tx.rawOutput,
          tx.gas,
        );
        for (const row of tx.rows) rowInsert.run(chain, block.number, i, ...row);
      }
      db.prepare('UPDATE evm_history_config SET failed_block=NULL,error=NULL WHERE chain_id=?').run(chain);
    });
  }

  advance(body) {
    fields(body, ['chain_id', 'max_blocks']);
    this.svc.assertChain(body.chain_id);
    const max = integer(body.max_blocks === undefined ? 16 : body.max_blocks, 'max_blocks', 1, 128);
    return this.#serial(async () => {
      const tip = await this.#canonical();
      let previous = this.#last();
      const start = previous ? previous.height + 1 : this.first;
      for (let n = start; n <= tip && n < start + max; n++) {
        try {
          const block = await this.#capture(n, previous?.hash);
          this.#commit(block);
          previous = block;
        } catch (e) {
          if (!e.status && e.rpcCode === undefined && !Number.isInteger(e.code)) throw e;
          const error =
            typeof e.code === 'string' && /^[a-z_]{1,48}$/.test(e.code) ? e.code : 'trace_unavailable';
          this.db
            .prepare('UPDATE evm_history_config SET failed_block=?,error=? WHERE chain_id=?')
            .run(n, error, this.chain);
          break;
        }
      }
      return this.#coverage(await this.#canonical());
    });
  }

  status() {
    return this.#serial(async () => this.#coverage(await this.#canonical()));
  }

  execution(txHash) {
    const tx_hash = hash(txHash, 'tx_hash');
    return this.#serial(async () => {
      await this.#canonical();
      const row = this.db
        .prepare(
          `SELECT t.height AS block_number,b.hash AS block_hash,b.timestamp AS block_timestamp,
             t.tx_index,t.success,t.data,t.value,t.return_data,t.gas_used
        FROM evm_executions t JOIN evm_history_blocks b USING(chain_id,height)
        WHERE chain_id=? AND tx_hash=?`,
        )
        .get(this.chain, tx_hash);
      if (!row)
        throw problem(404, 'not_indexed', 'Transaction absent from the canonical index. Check coverage.');
      const items = this.db
        .prepare(
          `SELECT kind,body FROM evm_observations WHERE chain_id=? AND height=? AND tx_index=?
        ORDER BY step,ordinal`,
        )
        .all(this.chain, row.block_number, row.tx_index);
      const result = {
        chain_id: this.chain,
        tx_hash,
        ...row,
        success: Boolean(row.success),
        frames: [],
        accesses: [],
      };
      for (const r of items) (r.kind === 'call' ? result.frames : result.accesses).push(JSON.parse(r.body));
      return result;
    });
  }

  observations(rawAddress, query = {}) {
    const root = address(rawAddress);
    const {
      direction = 'out',
      kind = 'call',
      from_block = this.first,
      to_block,
      strict = false,
      limit = 50,
      offset = 0,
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
    return this.#serial(async () => {
      const tip = await this.#canonical();
      const end = to_block ?? tip;
      check(end >= from_block, 'Invalid block range');
      const coverage = this.#coverage(tip);
      const complete =
        from_block >= this.first && coverage.indexed_through !== null && end <= coverage.indexed_through;
      if (strict && !complete)
        throw problem(409, 'incomplete_range', 'Selected range is outside verified coverage');
      const column = direction === 'out' ? 'sender' : 'target';
      const where =
        ` WHERE o.chain_id=? AND o.${column}=? AND o.height BETWEEN ? AND ?` +
        (kind === 'all' ? '' : ' AND o.kind=?');
      const args = [this.chain, root, from_block, end];
      if (kind !== 'all') args.push(kind);
      const total = this.db.prepare('SELECT count(*) AS n FROM evm_observations o' + where).get(...args).n;
      const rows = this.db
        .prepare(
          `SELECT t.tx_hash,b.hash AS block_hash,o.height AS block_number,o.tx_index,o.kind,o.body
        FROM evm_observations o JOIN evm_executions t USING(chain_id,height,tx_index)
        JOIN evm_history_blocks b USING(chain_id,height)` +
            where +
            ' ORDER BY o.height,o.tx_index,o.step,o.ordinal LIMIT ? OFFSET ?',
        )
        .all(...args, limit, offset);
      const items = rows.map(({ body, ...row }) => ({
        ...row,
        [row.kind === 'call' ? 'frame' : 'access']: JSON.parse(body),
      }));
      return {
        chain_id: this.chain,
        address: root,
        direction,
        kind,
        from_block,
        to_block: end,
        coverage,
        complete,
        total,
        truncated: offset + items.length < total,
        items,
      };
    });
  }
}
