import { Interface, ZeroAddress } from 'ethers';
import { header, number as parseNumber, pinned, quantity } from './rpc.mjs';
import { abiOf, address, check as validate, problem } from './input.mjs';

const MAX_EDGES = 500;
const LOG_SPAN = 256;
const GETTER_SPAN = 32;
const MAX_LOGS = 4096;
const MAX_SAFE = Number.MAX_SAFE_INTEGER;
const HASH = /^0x[0-9a-f]{64}$/i;
const ROLE = /^[a-zA-Z0-9_.-]{1,64}$/;
const KEYS = new Set(['role', 'address', 'getter', 'event', 'field']);

function check(value, message) {
  validate(value, message, 'invalid_dependency');
}

function position(n) {
  return Number.isSafeInteger(n) && n >= 0;
}

function decodeRules(abi, rules) {
  check(Array.isArray(rules) && rules.length <= 32, 'Expected at most 32 dependencies');
  const roles = new Set();
  const iface = abiOf(abi);
  return rules.map((rule) => {
    check(
      rule && typeof rule === 'object' && !Array.isArray(rule) && Object.keys(rule).every((k) => KEYS.has(k)),
      'Invalid dependency fields',
    );
    check(
      typeof rule.role === 'string' && ROLE.test(rule.role) && !roles.has(rule.role),
      'Use unique roles of 1–64 ASCII letters, digits, dot, underscore or hyphen',
    );
    roles.add(rule.role);
    check(
      rule.address !== undefined || rule.getter !== undefined || rule.event !== undefined,
      'Dependency requires address, getter or event',
    );
    check(
      (rule.event === undefined) === (rule.field === undefined),
      'Event and field must be provided together',
    );
    const spec = { role: rule.role, initial: rule.address === undefined ? null : address(rule.address) };
    for (const key of ['getter', 'event', 'field']) {
      if (rule[key] !== undefined) {
        check(
          typeof rule[key] === 'string' && rule[key].trim() && rule[key].length <= 512,
          'Invalid dependency ' + key,
        );
      }
    }
    let fn, event;
    try {
      if (rule.getter) fn = iface.getFunction(rule.getter);
      if (rule.event) event = iface.getEvent(rule.event);
    } catch {
      check(false, 'Invalid or ambiguous dependency signature');
    }
    if (rule.getter) {
      check(
        fn && !fn.inputs.length && fn.outputs.length === 1 && fn.outputs[0].type === 'address',
        'Dependency getter must have zero arguments and a single address result',
      );
      spec.selector = fn.selector;
    }
    if (rule.event) {
      check(event && !event.anonymous, 'Dependency requires a non-anonymous ABI event');
      const fields = event.inputs.filter((p) => p.name === rule.field);
      check(fields.length === 1 && fields[0].type === 'address', 'Expected a unique named address field');
      spec.event = event.format('full');
      spec.fieldIndex = event.inputs.indexOf(fields[0]);
    }
    return spec;
  });
}

export function validateDependencies(abi, rules) {
  decodeRules(abi, rules);
}

// Intervals are [start_block, end_block). An event stream may change a role
// more than once in one block. Such intermediate rows are history only.
const schema = `
CREATE TABLE IF NOT EXISTS evm_dependency_edges (
    chain_id INTEGER NOT NULL,
    owner TEXT NOT NULL,
    role TEXT NOT NULL,
    target TEXT,
    evidence TEXT NOT NULL,
    start_block INTEGER NOT NULL,
    block_hash TEXT NOT NULL,
    end_block INTEGER,
    tx_hash TEXT,
    sequence INTEGER NOT NULL,
    PRIMARY KEY (chain_id, owner, role, start_block, sequence),
    CHECK (end_block IS NULL OR end_block >= start_block)
);
CREATE UNIQUE INDEX IF NOT EXISTS evm_dependency_current
    ON evm_dependency_edges (chain_id, owner, role) WHERE end_block IS NULL;
CREATE INDEX IF NOT EXISTS evm_dependency_reverse
    ON evm_dependency_edges (chain_id, target, end_block, start_block);
CREATE INDEX IF NOT EXISTS evm_dependency_forward
    ON evm_dependency_edges (chain_id, owner, end_block, start_block);
CREATE TABLE IF NOT EXISTS evm_dependency_watches (
    chain_id INTEGER NOT NULL,
    owner TEXT NOT NULL,
    role TEXT NOT NULL,
    spec TEXT NOT NULL,
    start_block INTEGER NOT NULL,
    start_hash TEXT NOT NULL,
    tx_hash TEXT,
    cursor INTEGER,
    cursor_hash TEXT,
    failure INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (chain_id, owner, role)
);
CREATE TABLE IF NOT EXISTS evm_graph_migrations (
    name TEXT PRIMARY KEY
);`;

// A cursor for event-assisted sampling cannot certify full getter coverage.
function migrateSampling(db) {
  db.exec('BEGIN IMMEDIATE');
  try {
    const applied = db
      .prepare("INSERT OR IGNORE INTO evm_graph_migrations VALUES ('every-block-getter')")
      .run();
    if (applied.changes) {
      db.exec(`
        DELETE FROM evm_dependency_edges
        WHERE (chain_id,owner,role) IN (
          SELECT chain_id,owner,role FROM evm_dependency_watches
          WHERE json_extract(spec,'$.selector') IS NOT NULL AND json_extract(spec,'$.event') IS NOT NULL
        );
        UPDATE evm_dependency_watches SET cursor=NULL,cursor_hash=NULL
        WHERE json_extract(spec,'$.selector') IS NOT NULL AND json_extract(spec,'$.event') IS NOT NULL;
      `);
    }
    db.exec('COMMIT');
  } catch (error) {
    db.exec('ROLLBACK');
    throw error;
  }
}

export class DependencyGraph {
  #db;
  #chain;
  #rpc;
  #tip = null;
  #tail = Promise.resolve();

  constructor(db, chainId, rpc) {
    check(position(chainId) && chainId > 0, 'Invalid chain id');
    this.#db = db;
    this.#chain = chainId;
    this.#rpc = rpc;
    db.exec(schema);
    migrateSampling(db);
  }

  // Called in the same transaction that removes a noncanonical catalogue entry.
  // Watches added independently by /follow are tied to their own block hash.
  removeDeployment(owner, txHash) {
    this.#db.prepare('DELETE FROM evm_dependency_edges WHERE chain_id=? AND owner=?').run(this.#chain, owner);
    this.#db
      .prepare('DELETE FROM evm_dependency_watches WHERE chain_id=? AND owner=? AND tx_hash=?')
      .run(this.#chain, owner, txHash);
    this.#db
      .prepare(
        `UPDATE evm_dependency_watches SET cursor=NULL,cursor_hash=NULL,failure=1
      WHERE chain_id=? AND owner=?`,
      )
      .run(this.#chain, owner);
  }

  // The caller commits all registrations for an address in one transaction.
  register(rawAddress, abi, rules, { number, hash, tx_hash = null }) {
    const owner = address(rawAddress);
    check(
      position(number) && HASH.test(hash) && (tx_hash === null || HASH.test(tx_hash)),
      'Invalid block evidence',
    );
    const specs = decodeRules(abi, rules);
    if (!specs.length) return;
    const existing = new Map(
      this.#db
        .prepare(
          `
      SELECT role,spec,start_block,start_hash,tx_hash FROM evm_dependency_watches WHERE chain_id=? AND owner=?
    `,
        )
        .all(this.#chain, owner)
        .map((row) => [row.role, row]),
    );
    const declared = new Set(
      this.#db
        .prepare(
          `
      SELECT DISTINCT role FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND evidence='declared'
    `,
        )
        .all(this.#chain, owner)
        .map((row) => row.role),
    );
    const roles = new Set([...existing.keys(), ...declared, ...specs.map((s) => s.role)]);
    check(roles.size <= 32, 'An address may have at most 32 roles');
    const watch = this.#db.prepare(`
      INSERT INTO evm_dependency_watches (chain_id,owner,role,spec,start_block,start_hash,tx_hash)
      VALUES (?,?,?,?,?,?,?)`);
    for (const spec of specs) {
      const current = existing.get(spec.role);
      if (current) {
        if (
          current.spec === JSON.stringify(spec) &&
          current.start_block === number &&
          current.start_hash === hash
        ) {
          // A caller can start following a public transaction before the owner confirms it.
          if (tx_hash && !current.tx_hash) {
            this.#db
              .prepare(
                `
              UPDATE evm_dependency_watches SET tx_hash=?
              WHERE chain_id=? AND owner=? AND role=? AND tx_hash IS NULL
            `,
              )
              .run(tx_hash, this.#chain, owner, spec.role);
          }
          continue;
        }
        throw problem(409, 'role_conflict', 'Role already has a different rule or starting block');
      }
      if (!tx_hash && declared.has(spec.role))
        throw problem(409, 'role_conflict', 'Role is a fixed deployment declaration');
      if (spec.selector || spec.event) {
        watch.run(this.#chain, owner, spec.role, JSON.stringify(spec), number, hash, tx_hash);
      }
      if (spec.initial) {
        this.#record(owner, spec.role, {
          target: spec.initial,
          evidence: 'declared',
          number,
          hash,
          tx_hash,
          sequence: -1,
        });
      }
    }
  }

  #record(owner, role, item) {
    const key = [this.#chain, owner, role];
    const current = this.#db
      .prepare(
        `
      SELECT target,evidence FROM evm_dependency_edges
      WHERE chain_id=? AND owner=? AND role=? AND end_block IS NULL`,
      )
      .get(...key);
    const target = item.target === ZeroAddress ? null : item.target;
    // A chain observation supersedes a matching initial declaration.
    if (
      current &&
      current.target === target &&
      (current.evidence !== 'declared' || item.evidence === 'declared')
    )
      return;
    if (current) {
      this.#db
        .prepare(
          `
        UPDATE evm_dependency_edges SET end_block=?
        WHERE chain_id=? AND owner=? AND role=? AND end_block IS NULL`,
        )
        .run(item.number, ...key);
    }
    this.#db
      .prepare(
        `
      INSERT INTO evm_dependency_edges
        (chain_id, owner, role, target, evidence, start_block, block_hash, tx_hash, sequence)
      VALUES (?,?,?,?,?,?,?,?,?)`,
      )
      .run(...key, target, item.evidence, item.number, item.hash, item.tx_hash ?? null, item.sequence);
  }

  query(rawAddress, { direction = 'out', depth = 1, at_block = MAX_SAFE, history = false } = {}) {
    const root = address(rawAddress);
    check(direction === 'out' || direction === 'in', 'Direction must be in or out');
    check(position(at_block) && position(depth) && depth >= 1 && depth <= 8, 'Invalid block or depth');
    check(typeof history === 'boolean' && (!history || depth === 1), 'History requires depth 1');
    const reverse = direction === 'in';
    const statement = this.#db.prepare(`
        SELECT owner AS "from",target AS "to",role,start_block AS block_number,block_hash,
               evidence AS source,tx_hash
        FROM evm_dependency_edges
        WHERE chain_id=? AND ${reverse ? 'target' : 'owner'}=? AND start_block<=?
          AND (?=1 OR end_block IS NULL OR end_block>?)
        ORDER BY start_block, sequence, owner, role
        LIMIT ?`);
    const result = { chain_id: this.#chain, address: root, direction, edges: [], truncated: false };
    const seen = new Set([root]);
    const queue = [{ node: root, level: 1 }];
    for (const { node, level } of queue) {
      const rows = statement.all(
        this.#chain,
        node,
        at_block,
        Number(history),
        at_block,
        MAX_EDGES + 1 - result.edges.length,
      );
      for (const row of rows) {
        if (result.edges.length === MAX_EDGES) {
          result.truncated = true;
          return result;
        }
        result.edges.push({ ...row });
        const next = reverse ? row.from : row.to;
        if (next && level < depth && !seen.has(next)) {
          seen.add(next);
          queue.push({ node: next, level: level + 1 });
        }
      }
    }
    return result;
  }

  status(rawAddress) {
    if (rawAddress !== undefined) {
      const owner = address(rawAddress);
      const roles = this.#db
        .prepare(
          `
        SELECT role,start_block AS from_block,cursor AS indexed_through,failure
        FROM evm_dependency_watches WHERE chain_id=? AND owner=? ORDER BY role
      `,
        )
        .all(this.#chain, owner)
        .map(({ failure, ...r }) => ({ ...r, failed: Boolean(failure) }));
      return {
        chain_id: this.#chain,
        tip: this.#tip,
        address: owner,
        roles,
        tracked: roles.length,
        failed: roles.filter((r) => r.failed).length,
      };
    }
    const row = this.#db
      .prepare(
        `
      SELECT count(*) AS tracked, coalesce(sum(failure),0) AS failed
      FROM evm_dependency_watches WHERE chain_id=?`,
      )
      .get(this.#chain);
    return { chain_id: this.#chain, tip: this.#tip, tracked: row.tracked, failed: row.failed };
  }

  // A confirm and a periodic tick may overlap. Never allow a late RPC result
  // from one scan to overwrite a newer cursor from another scan.
  sync(tip) {
    check(position(tip), 'Invalid confirmed tip');
    const job = this.#tail.then(() => this.#scan(tip));
    this.#tail = job.catch(() => {});
    return job;
  }

  async #hash(number) {
    return (await header(this.#rpc, number)).hash;
  }

  async #scan(tip) {
    const blocks = new Map();
    const hashAt = (n) => {
      if (!blocks.has(n)) blocks.set(n, this.#hash(n));
      return blocks.get(n);
    };
    const rows = this.#db
      .prepare(
        `
      SELECT * FROM evm_dependency_watches
      WHERE chain_id=? ORDER BY owner, role`,
      )
      .all(this.#chain);
    const iterator = rows.values();
    const worker = async () => {
      for (const watch of iterator) {
        try {
          await this.#advance(watch, tip, hashAt);
        } catch {
          this.#db
            .prepare(
              `
            UPDATE evm_dependency_watches SET failure=1 WHERE chain_id=? AND owner=? AND role=? AND start_hash=?`,
            )
            .run(this.#chain, watch.owner, watch.role, watch.start_hash);
        }
      }
    };
    await Promise.all(Array.from({ length: Math.min(4, rows.length) }, worker));
    this.#tip = tip;
    return this.status();
  }

  async #getter(owner, selector, number, hash) {
    const tx = { to: owner, data: selector, gas: '0xf4240' };
    const value = await pinned(this.#rpc, 'eth_call', [tx], { number, hash });
    check(typeof value === 'string' && /^0x0{24}[a-f0-9]{40}$/i.test(value), 'Invalid getter result');
    return '0x' + value.slice(-40).toLowerCase();
  }

  async #logs(owner, spec, first, last, hashAt) {
    const iface = new Interface([spec.event]);
    const event = iface.fragments[0];
    const filter = {
      address: owner,
      topics: [event.topicHash],
      fromBlock: quantity(first),
      toBlock: quantity(last),
    };
    const logs = await this.#rpc('eth_getLogs', [filter]);
    check(Array.isArray(logs), 'Invalid logs');
    if (logs.length > MAX_LOGS)
      throw Object.assign(new Error('Excessive dependency logs'), { code: 'too_large' });
    const seen = new Map();
    for (const log of logs) {
      const number = parseNumber(log.blockNumber);
      const sequence = parseNumber(log.logIndex);
      check(
        number >= first &&
          number <= last &&
          !log.removed &&
          HASH.test(log.blockHash) &&
          HASH.test(log.transactionHash) &&
          address(log.address) === owner,
        'Unexpected dependency log',
      );
      const hash = await hashAt(number);
      check(log.blockHash.toLowerCase() === hash, 'Noncanonical dependency log');
      const args = iface.decodeEventLog(event, log.data, log.topics);
      const target = address(args[spec.fieldIndex]);
      const key = number + ':' + sequence;
      const item = { number, sequence, target, hash, evidence: 'event', tx_hash: log.transactionHash };
      const previous = seen.get(key);
      check(
        !previous || (previous.target === item.target && previous.tx_hash === item.tx_hash),
        'Conflicting duplicate dependency log',
      );
      seen.set(key, item);
    }
    return [...seen.values()].sort((a, b) => a.number - b.number || a.sequence - b.sequence);
  }

  #invalidate(watch) {
    const key = [this.#chain, watch.owner, watch.role];
    this.#db.exec('BEGIN IMMEDIATE');
    try {
      const { changes } = this.#db
        .prepare(
          `
        UPDATE evm_dependency_watches SET cursor=NULL,cursor_hash=NULL,failure=1
        WHERE chain_id=? AND owner=? AND role=? AND start_hash=? AND cursor IS ? AND cursor_hash IS ?
      `,
        )
        .run(...key, watch.start_hash, watch.cursor, watch.cursor_hash);
      if (changes)
        this.#db
          .prepare(
            `
        DELETE FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND role=?
      `,
          )
          .run(...key);
      this.#db.exec('COMMIT');
      watch.cursor = watch.cursor_hash = null;
      return changes;
    } catch (error) {
      this.#db.exec('ROLLBACK');
      throw error;
    }
  }

  async #advance(watch, tip, hashAt) {
    const { owner, role, start_block: start } = watch;
    const spec = JSON.parse(watch.spec);
    if (tip < start) {
      this.#invalidate(watch);
      return;
    }
    if (watch.cursor !== null && (tip < watch.cursor || (await hashAt(watch.cursor)) !== watch.cursor_hash)) {
      if (!this.#invalidate(watch)) return;
    }
    const { cursor } = watch;
    const initial = cursor === null;
    if (initial && (await hashAt(start)) !== watch.start_hash.toLowerCase()) {
      this.#invalidate(watch);
      return;
    }
    if (!initial && cursor === tip) {
      if (watch.failure)
        this.#db
          .prepare(
            `
        UPDATE evm_dependency_watches SET failure=0 WHERE chain_id=? AND owner=? AND role=?`,
          )
          .run(this.#chain, owner, role);
      return;
    }

    // Sample every confirmed block, including silent changes between events.
    const first = initial ? start : cursor + 1;
    let last = Math.min(tip, first + (spec.selector ? GETTER_SPAN : LOG_SPAN) - 1);
    let items = [];
    if (spec.event) {
      // A provider can limit both log count and the block range. Process
      // the smaller prefix now, leaving the rest for the next durable tick.
      for (;;) {
        try {
          // Pin the range before fetching logs, even if the result is empty.
          await hashAt(last);
          items = await this.#logs(owner, spec, first, last, hashAt);
          break;
        } catch (e) {
          const tooWide =
            e.code === 'too_large' ||
            e.rpcCode === -32005 ||
            /block range|too many (?:logs|results)|more than .*results/i.test(e.message);
          if (!tooWide || first === last) throw e;
          last = first + Math.floor((last - first) / 2);
        }
      }
    }
    const hash = await hashAt(last);
    if (spec.selector) {
      for (let number = first; number <= last; number++) {
        const blockHash = await hashAt(number);
        const target = await this.#getter(owner, spec.selector, number, blockHash);
        // Keep the event as evidence if it agrees with the end-of-block state.
        // Otherwise record the getter after every event at that height.
        items.push({ number, hash: blockHash, sequence: MAX_SAFE, target, evidence: 'getter' });
      }
      items.sort((a, b) => a.number - b.number || a.sequence - b.sequence);
    }
    check((await this.#hash(last)) === hash, 'Confirmed block changed during sync');

    // Publish the cursor and all affected edges together, without awaiting
    // provider calls while holding a SQLite write lock.
    const key = [this.#chain, owner, role];
    this.#db.exec('BEGIN IMMEDIATE');
    try {
      const updated = this.#db
        .prepare(
          `
        UPDATE evm_dependency_watches SET cursor=?,cursor_hash=?,failure=0
        WHERE chain_id=? AND owner=? AND role=? AND start_hash=? AND cursor IS ? AND cursor_hash IS ?`,
        )
        .run(last, hash, ...key, watch.start_hash, cursor, watch.cursor_hash);
      if (updated.changes) {
        if (initial && spec.initial)
          this.#record(owner, role, {
            target: spec.initial,
            evidence: 'declared',
            number: start,
            hash: watch.start_hash,
            tx_hash: watch.tx_hash,
            sequence: -1,
          });
        for (const item of items) this.#record(owner, role, item);
      }
      this.#db.exec('COMMIT');
    } catch (error) {
      this.#db.exec('ROLLBACK');
      throw error;
    }
  }
}
