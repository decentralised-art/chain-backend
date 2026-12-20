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
      'Invalid dependency fields'
    );
    check(
      typeof rule.role === 'string' && ROLE.test(rule.role) && !roles.has(rule.role),
      'Use unique roles of 1–64 ASCII letters, digits, dot, underscore or hyphen'
    );
    roles.add(rule.role);
    check(
      rule.address !== undefined || rule.getter !== undefined || rule.event !== undefined,
      'Dependency requires address, getter or event'
    );
    check(
      (rule.event === undefined) === (rule.field === undefined),
      'Event and field must be provided together'
    );
    const spec = { role: rule.role, initial: rule.address === undefined ? null : address(rule.address) };
    for (const key of ['getter', 'event', 'field']) {
      if (rule[key] !== undefined) {
        check(
          typeof rule[key] === 'string' && rule[key].trim() && rule[key].length <= 512,
          'Invalid dependency ' + key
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
        'Dependency getter must have zero arguments and a single address result'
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
CREATE TABLE IF NOT EXISTS evm_graph_tip(chain_id INTEGER PRIMARY KEY,height INTEGER NOT NULL,hash TEXT);
CREATE TABLE IF NOT EXISTS evm_graph_version (
    chain_id INTEGER PRIMARY KEY, rev INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_rule_audit (
    chain_id INTEGER NOT NULL, owner TEXT NOT NULL, role TEXT NOT NULL, action TEXT NOT NULL,
    old_hash TEXT NOT NULL, new_hash TEXT, changed_at INTEGER NOT NULL, previous TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_disabled_roles (
    chain_id INTEGER NOT NULL, owner TEXT NOT NULL, role TEXT NOT NULL,
    PRIMARY KEY (chain_id,owner,role),
    FOREIGN KEY(chain_id,owner,role) REFERENCES evm_dependency_watches(chain_id,owner,role) ON DELETE CASCADE
);
${['evm_dependency_edges', 'evm_dependency_watches', 'evm_disabled_roles']
  .flatMap((table) =>
    ['INSERT', 'UPDATE', 'DELETE'].map(
      (op) => `CREATE TRIGGER IF NOT EXISTS ${table}_rev_${op} AFTER ${op} ON ${table}
 BEGIN INSERT INTO evm_graph_version VALUES(${op === 'DELETE' ? 'OLD' : 'NEW'}.chain_id,1)
 ON CONFLICT(chain_id) DO UPDATE SET rev=rev+1; END;`
    )
  )
  .join('\n')}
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
  get #tip() {
    return (
      this.#db.prepare('SELECT height FROM evm_graph_tip WHERE chain_id=?').get(this.#chain)?.height ?? null
    );
  }
  get #anchor() {
    return this.#db
      .prepare('SELECT height AS number,hash FROM evm_graph_tip WHERE chain_id=? AND hash IS NOT NULL')
      .get(this.#chain);
  }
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
      WHERE chain_id=? AND owner=?`
      )
      .run(this.#chain, owner);
  }

  // The caller commits all registrations for an address in one transaction.
  register(rawAddress, abi, rules, { number, hash, tx_hash = null }) {
    const owner = address(rawAddress);
    check(
      position(number) && HASH.test(hash) && (tx_hash === null || HASH.test(tx_hash)),
      'Invalid block evidence'
    );
    const specs = decodeRules(abi, rules);
    if (!specs.length) return;
    const existing = new Map(
      this.#db
        .prepare(
          `
      SELECT role,spec,start_block,start_hash,tx_hash FROM evm_dependency_watches WHERE chain_id=? AND owner=?
    `
        )
        .all(this.#chain, owner)
        .map((row) => [row.role, row])
    );
    const declared = new Set(
      this.#db
        .prepare(
          `
      SELECT DISTINCT role FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND evidence='declared'
    `
        )
        .all(this.#chain, owner)
        .map((row) => row.role)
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
            `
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
      WHERE chain_id=? AND owner=? AND role=? AND end_block IS NULL`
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
        WHERE chain_id=? AND owner=? AND role=? AND end_block IS NULL`
        )
        .run(item.number, ...key);
    }
    this.#db
      .prepare(
        `
      INSERT INTO evm_dependency_edges
        (chain_id, owner, role, target, evidence, start_block, block_hash, tx_hash, sequence)
      VALUES (?,?,?,?,?,?,?,?,?)`
      )
      .run(...key, target, item.evidence, item.number, item.hash, item.tx_hash ?? null, item.sequence);
  }

  // Coverage is over configured roles only. Reverse and multi-hop traversals
  // conservatively include even roles which have not emitted their first edge.
  query(
    rawAddress,
    {
      direction = 'out',
      depth = 1,
      at_block,
      history = false,
      strict = false,
      limit = MAX_EDGES,
      cursor,
      observedTip = this.#tip,
      canonical = true,
    } = {}
  ) {
    const root = address(rawAddress);
    check(direction === 'out' || direction === 'in', 'Direction must be in or out');
    check(
      position(depth) && depth >= 1 && depth <= 8 && position(limit) && limit >= 1 && limit <= MAX_EDGES,
      'Invalid depth or page size'
    );
    check(
      typeof strict === 'boolean' && typeof history === 'boolean' && (!history || depth === 1),
      'History requires depth 1'
    );
    const reverse = direction === 'in';
    const revision =
      this.#db.prepare('SELECT rev FROM evm_graph_version WHERE chain_id=?').get(this.#chain)?.rev ?? 0;
    const binding = [this.#chain, root, direction, depth, history];
    let last = [-1, -1, '', ''],
      skip = 0;
    if (cursor !== undefined) {
      let token;
      try {
        if (typeof cursor === 'string' && cursor.length <= 1024)
          token = JSON.parse(Buffer.from(cursor, 'base64url'));
      } catch {
        /* malformed token */
      }
      check(
        token &&
          JSON.stringify(token.binding) === JSON.stringify(binding) &&
          Array.isArray(token.last) &&
          token.last.length === 4 &&
          position(token.last[0]) &&
          Number.isSafeInteger(token.last[1]) &&
          typeof token.last[2] === 'string' &&
          typeof token.last[3] === 'string' &&
          position(token.skip) &&
          position(token.at) &&
          (at_block === undefined || token.at === at_block),
        'Invalid graph cursor'
      );
      if (token.revision !== revision)
        throw problem(409, 'stale_cursor', 'Graph changed. Start a fresh traversal');
      at_block = token.at;
      if (depth === 1) last = token.last;
      else skip = token.skip;
    }
    const at = at_block ?? observedTip ?? MAX_SAFE;
    check(position(at), 'Invalid block');
    if (observedTip !== null && at > observedTip)
      throw problem(409, 'future_block', 'Requested height exceeds the confirmed tip');
    const watched = this.#db
      .prepare(
        `SELECT count(*) AS roles, min(coalesce(cursor,-1)) AS through,
        coalesce(sum(failure),0) AS failed FROM evm_dependency_watches w
        WHERE chain_id=? AND start_block<=? AND (? OR owner=?) AND NOT EXISTS
        (SELECT 1 FROM evm_disabled_roles d WHERE d.chain_id=w.chain_id AND d.owner=w.owner AND d.role=w.role)`
      )
      .get(this.#chain, at, Number(reverse || depth > 1), root);
    const bound =
      observedTip === null ? -1 : Math.min(observedTip, this.#tip ?? -1, watched.through ?? observedTip);
    const complete = canonical && bound >= at && !watched.failed;
    if (strict && !complete)
      throw problem(409, 'incomplete_range', 'Graph does not cover the requested snapshot');
    const statement = this.#db.prepare(`
      SELECT owner AS "from",target AS "to",role,start_block AS block_number,block_hash,
             evidence AS source,tx_hash,end_block,sequence FROM evm_dependency_edges
      WHERE chain_id=? AND ${reverse ? 'target' : 'owner'}=? AND start_block<=?
        AND (?=1 OR end_block IS NULL OR end_block>?)
        AND (start_block,sequence,owner,role) > (?,?,?,?)
      ORDER BY start_block,sequence,owner,role LIMIT ?`);
    const result = {
      chain_id: this.#chain,
      address: root,
      direction,
      edges: [],
      truncated: false,
      scope: 'registered_roles',
      tip: observedTip,
      at_block: at === MAX_SAFE ? null : at,
      revision,
      complete,
      indexed_through: bound < 0 ? null : bound,
      tracked: watched.roles,
      failed: watched.failed,
      next_cursor: null,
    };
    const seen = new Set([root]),
      queue = [{ node: root, level: 1 }];
    let visited = 0;
    for (const { node, level } of queue) {
      const rows = statement.all(
        this.#chain,
        node,
        at,
        Number(history),
        at,
        ...last,
        Math.min(MAX_SAFE, skip + limit + 1 - visited)
      );
      for (const row of rows) {
        if (result.edges.length === limit) {
          result.truncated = true;
          const tail = result.edges.at(-1);
          result.next_cursor = Buffer.from(
            JSON.stringify({
              binding,
              revision,
              at,
              skip: visited,
              last: [tail.block_number, tail.sequence, tail.from, tail.role],
            })
          ).toString('base64url');
          return result;
        }
        if (visited++ >= skip) result.edges.push({ ...row });
        const next = reverse ? row.from : row.to;
        if (next && level < depth && !seen.has(next)) {
          seen.add(next);
          queue.push({ node: next, level: level + 1 });
        }
      }
    }
    return result;
  }

  async snapshot(owner, options, tip) {
    // At most one extra header lookup, irrespective of how many roles exist.
    const anchor = this.#anchor;
    const canonical = anchor
      ? anchor.number <= tip &&
        (await this.#hash(anchor.number)) === anchor.hash &&
        this.#anchor?.hash === anchor.hash
      : !this.status().tracked;
    return this.query(owner, { ...options, observedTip: tip, canonical });
  }

  change(body, tip) {
    const job = this.#tail.then(async () => {
      const owner = address(body.address);
      const { role, action, expected_hash, from_block } = body;
      check(
        typeof role === 'string' && ROLE.test(role) && HASH.test(expected_hash),
        'Invalid role or prior block hash'
      );
      check(
        action === 'disable'
          ? from_block === undefined
          : action === 'reanchor' && position(from_block) && from_block <= tip,
        'Invalid change'
      );
      const key = [this.#chain, owner, role];
      const prior = this.#db
        .prepare('SELECT * FROM evm_dependency_watches WHERE chain_id=? AND owner=? AND role=?')
        .get(...key);
      if (!prior) throw problem(404, 'unknown_role', 'Unknown role');
      if (prior.start_hash !== expected_hash.toLowerCase())
        throw problem(409, 'stale_anchor', 'The role has a different start hash');
      let anchor;
      if (action === 'reanchor') {
        anchor = await header(this.#rpc, from_block);
        if ((await pinned(this.#rpc, 'eth_getCode', [owner], anchor)) === '0x')
          throw problem(404, 'no_code', 'No code at new anchor');
        if ((await this.#hash(from_block)) !== anchor.hash) throw problem(409, 'reorg', 'New anchor changed');
      }
      this.#db.exec('BEGIN IMMEDIATE');
      try {
        const saved = this.#db
          .prepare('SELECT * FROM evm_dependency_watches WHERE chain_id=? AND owner=? AND role=?')
          .get(...key);
        if (!saved || JSON.stringify(saved) !== JSON.stringify(prior))
          throw problem(409, 'stale_anchor', 'Role changed');
        this.#db
          .prepare('INSERT INTO evm_rule_audit VALUES (?,?,?,?,?,?,unixepoch(),?)')
          .run(...key, action, prior.start_hash, anchor?.hash ?? null, JSON.stringify(prior));
        this.#db
          .prepare('DELETE FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND role=?')
          .run(...key);
        if (action === 'disable') {
          this.#db.prepare('INSERT OR IGNORE INTO evm_disabled_roles VALUES (?,?,?)').run(...key);
          this.#db
            .prepare(
              'UPDATE evm_dependency_watches SET cursor=NULL,cursor_hash=NULL,failure=0 WHERE chain_id=? AND owner=? AND role=?'
            )
            .run(...key);
        } else {
          this.#db
            .prepare('DELETE FROM evm_disabled_roles WHERE chain_id=? AND owner=? AND role=?')
            .run(...key);
          const spec = JSON.parse(prior.spec);
          spec.initial = null;
          this.#db
            .prepare(
              'UPDATE evm_dependency_watches SET start_block=?,start_hash=?,tx_hash=NULL,spec=?,cursor=NULL,cursor_hash=NULL,failure=0 WHERE chain_id=? AND owner=? AND role=?'
            )
            .run(from_block, anchor.hash, JSON.stringify(spec), ...key);
        }
        this.#db.exec('COMMIT');
      } catch (e) {
        this.#db.exec('ROLLBACK');
        throw e;
      }
      return this.#scan(tip, owner);
    });
    this.#tail = job.catch(() => {});
    return job.then(() => this.status(body.address));
  }

  status(rawAddress) {
    if (rawAddress !== undefined) {
      const owner = address(rawAddress);
      const roles = this.#db
        .prepare(
          `
        SELECT w.role,w.start_hash,w.start_block AS from_block,w.cursor AS indexed_through,w.failure,d.role IS NOT NULL AS disabled
        FROM evm_dependency_watches w LEFT JOIN evm_disabled_roles d USING(chain_id,owner,role) WHERE w.chain_id=? AND w.owner=? ORDER BY w.role
      `
        )
        .all(this.#chain, owner)
        .map(({ failure, disabled, ...r }) => ({
          ...r,
          disabled: Boolean(disabled),
          failed: Boolean(failure),
        }));
      return {
        chain_id: this.#chain,
        tip: this.#tip,
        address: owner,
        roles,
        tracked: roles.filter((r) => !r.disabled).length,
        failed: roles.filter((r) => r.failed).length,
      };
    }
    const row = this.#db
      .prepare(
        `
      SELECT count(*) AS tracked, coalesce(sum(failure),0) AS failed
      FROM evm_dependency_watches w WHERE chain_id=? AND NOT EXISTS (SELECT 1 FROM evm_disabled_roles d WHERE d.chain_id=w.chain_id AND d.owner=w.owner AND d.role=w.role)`
      )
      .get(this.#chain);
    return { chain_id: this.#chain, tip: this.#tip, tracked: row.tracked, failed: row.failed };
  }

  // A confirm and a periodic tick may overlap. Never allow a late RPC result
  // from one scan to overwrite a newer cursor from another scan.
  sync(tip, onlyOwner) {
    check(position(tip), 'Invalid confirmed tip');
    const job = this.#tail.then(() => this.#scan(tip, onlyOwner));
    this.#tail = job.catch(() => {});
    return job;
  }

  async #hash(number) {
    return (await header(this.#rpc, number)).hash;
  }

  async #scan(tip, onlyOwner) {
    // A lagging provider is not evidence that an entire suffix was orphaned.
    // snapshot() independently refuses to attest a tip the node cannot verify.
    const previous = this.#anchor;
    if (previous && previous.number > tip) {
      // An explicit rewind of the disposable Hardhat chain is authoritative
      // only if the latest header independently agrees with that height.
      if (this.#chain !== 31337 || (await header(this.#rpc, 'latest')).number !== tip) return this.status();
    }
    // A targeted scan cannot vouch for other owners on a new branch.
    if (
      onlyOwner &&
      previous &&
      (previous.number > tip || (await this.#hash(previous.number)) !== previous.hash)
    )
      onlyOwner = undefined;
    const blocks = new Map();
    const hashAt = (n) => {
      if (!blocks.has(n)) blocks.set(n, this.#hash(n));
      return blocks.get(n);
    };
    const rows = this.#db
      .prepare(
        `
      SELECT * FROM evm_dependency_watches w
      WHERE chain_id=? AND (? IS NULL OR owner=?) AND NOT EXISTS (SELECT 1 FROM evm_disabled_roles d WHERE d.chain_id=w.chain_id AND d.owner=w.owner AND d.role=w.role) ORDER BY owner, role`
      )
      .all(this.#chain, onlyOwner ?? null, onlyOwner ?? null);
    const anchor = rows.length ? { number: tip, hash: await hashAt(tip) } : null;
    const iterator = rows.values();
    const worker = async () => {
      for (const watch of iterator) {
        try {
          await this.#advance(watch, tip, hashAt);
        } catch {
          this.#db
            .prepare(
              `
            UPDATE evm_dependency_watches SET failure=1 WHERE chain_id=? AND owner=? AND role=? AND start_hash=?`
            )
            .run(this.#chain, watch.owner, watch.role, watch.start_hash);
        }
      }
    };
    await Promise.all(Array.from({ length: Math.min(4, rows.length) }, worker));
    this.#db
      .prepare('INSERT OR REPLACE INTO evm_graph_tip VALUES (?,?,?)')
      .run(this.#chain, tip, anchor?.hash ?? null);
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
        'Unexpected dependency log'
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
        'Conflicting duplicate dependency log'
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
      `
        )
        .run(...key, watch.start_hash, watch.cursor, watch.cursor_hash);
      if (changes)
        this.#db
          .prepare(
            `
        DELETE FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND role=?
      `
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
        UPDATE evm_dependency_watches SET failure=0 WHERE chain_id=? AND owner=? AND role=?`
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
        WHERE chain_id=? AND owner=? AND role=? AND start_hash=? AND cursor IS ? AND cursor_hash IS ?`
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
