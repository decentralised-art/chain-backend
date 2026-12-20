import { randomUUID } from 'node:crypto';
import { existsSync, mkdirSync, chmodSync, lstatSync, mkdtempSync, copyFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { DatabaseSync } from 'node:sqlite';
import { dirname, join } from 'node:path';
import { acquireWriter } from './storage.mjs';
import { header, number } from './rpc.mjs';
import { address } from './input.mjs';

// Even a read-only SQLite connection may create shared-memory files next
// to a WAL database. Copy a stationary primary and its WAL before opening it.
function stamp(path) {
  const stat = lstatSync(path, { bigint: true, throwIfNoEntry: false });
  if (!stat) return null;
  if (!stat.isFile() || stat.uid !== BigInt(process.getuid()) || stat.nlink !== 1n || stat.mode & 0o022n)
    throw Error('Unsafe recovery source');
  return [stat.dev, stat.ino, stat.size, stat.ctimeNs, stat.mtimeNs].join('.');
}

export function recoverySnapshot({ dbPath, project, chainId, genesisHash, relay }) {
  if (relay !== false || !genesisHash || !dbPath || dbPath === ':memory:' || !stamp(dbPath))
    throw Error('Read-only recovery requires a local primary, pinned genesis and disabled relay');
  const root = mkdtempSync(join(tmpdir(), 'dcn-readonly-'));
  const release = () => rmSync(root, { recursive: true, force: true });
  const copy = join(root, 'diagnostic.sqlite');
  try {
    const source = stamp(dbPath),
      wal = stamp(dbPath + '-wal');
    if (existsSync(dbPath + '-journal')) throw Error('Recovery requires a quiescent database');
    copyFileSync(dbPath, copy);
    if (wal) copyFileSync(dbPath + '-wal', copy + '-wal');
    if (source !== stamp(dbPath) || wal !== stamp(dbPath + '-wal') || existsSync(dbPath + '-journal'))
      throw Error('Database changed during recovery snapshot');
    const db = new DatabaseSync(copy, { readOnly: true });
    try {
      db.exec('PRAGMA trusted_schema=OFF');
      const owners = db.prepare('SELECT id,project,chain FROM evm_project LIMIT 2').all();
      const chains = db.prepare('SELECT chain_id,genesis FROM evm_history_config LIMIT 2').all();
      if (
        owners.length !== 1 ||
        owners[0].id !== 1 ||
        owners[0].project !== project ||
        owners[0].chain !== chainId ||
        chains.length !== 1 ||
        chains[0].chain_id !== chainId ||
        chains[0].genesis !== genesisHash
      )
        throw Error('Recovery project or chain mismatch');
      if (
        db.prepare('PRAGMA integrity_check').get().integrity_check !== 'ok' ||
        db.prepare('PRAGMA foreign_key_check').get()
      )
        throw Error('Invalid recovery snapshot');
    } finally {
      db.close();
    }
    return { dbPath: copy, release };
  } catch (error) {
    release();
    throw error;
  }
}

// Keep a second copy of irreversible decisions and their projections. Index
// blocks and observations are reconstructible; never replicate signatures.
const tables = [
  'intents',
  'compilations',
  'request_keys',
  'attempts',
  'replacements',
  'outcomes',
  'anchors',
  'recovery',
  'provenance',
  'orphaned_deployments',
  'contracts',
  'dependency_watches',
  'disabled_roles',
  'dependency_edges',
  'role_periods',
  'archived_edges',
  'rule_audit',
  'graph_tip',
  'graph_prefix',
  'anchor_revision',
].map((name) => 'evm_' + name);
function mirror(db, name, fresh) {
  const columns = db.prepare('PRAGMA main.table_info(' + name + ')').all();
  if (!columns.length || columns.some((c) => !/^\w+$/.test(c.name)))
    throw Error('Unsupported recovery schema');
  const keys = columns.filter((c) => c.pk).map((c) => c.name);
  const fields = columns.map((c) => c.name);
  if (!keys.length) {
    fields.unshift('rowid');
    keys.push('rowid');
  }
  const cols = fields.join(',');
  const dest = 'safe_' + name;
  if (fresh)
    db.exec(
      'CREATE TABLE guard.' +
        dest +
        '(' +
        cols +
        ', PRIMARY KEY(' +
        keys +
        ')); INSERT INTO guard.' +
        dest +
        ' SELECT ' +
        cols +
        ' FROM main.' +
        name
    );
  // TEMP triggers alone can target an attached database. Fail closed if
  // a table would shadow the destination or column layouts have changed.
  if (
    db.prepare('SELECT name FROM main.sqlite_master WHERE name IN (?,?)').get(dest, 'safe_state') ||
    db
      .prepare('PRAGMA guard.table_info(' + dest + ')')
      .all()
      .map((c) => c.name)
      .join(',') !== cols
  )
    throw Error('Invalid recovery layout');
  return {
    name,
    copy: 'INSERT INTO main.' + name + '(' + cols + ') SELECT ' + cols + ' FROM guard.' + dest,
    install() {
      for (const op of ['INSERT', 'UPDATE', 'DELETE']) {
        const remove =
          op === 'INSERT'
            ? ''
            : 'DELETE FROM ' + dest + ' WHERE ' + keys.map((k) => k + '=OLD.' + k).join(' AND ') + ';';
        const insert =
          op === 'DELETE'
            ? ''
            : 'INSERT INTO ' +
              dest +
              ' VALUES(' +
              fields.map((c) => 'NEW.' + c) +
              ') ON CONFLICT DO UPDATE SET ' +
              fields.map((c) => c + '=excluded.' + c) +
              ';';
        db.exec(
          'CREATE TEMP TRIGGER mirror_' +
            name +
            '_' +
            op +
            ' AFTER ' +
            op +
            ' ON main.' +
            name +
            ' BEGIN ' +
            remove +
            insert +
            ' UPDATE safe_state SET seq=seq+1; UPDATE evm_lineage SET seq=seq+1; END'
        );
      }
    },
  };
}

export function attachRecovery(svc, dbPath, project, dir) {
  if (dbPath === ':memory:') return () => {};
  const { db, chainId, genesisHash } = svc;
  // REPLACE may delete a different primary key on a secondary UNIQUE
  // conflict, notably when rotating recovery jobs. Mirror that DELETE too.
  db.exec(`PRAGMA main.synchronous=FULL; PRAGMA recursive_triggers=ON;
    CREATE TABLE IF NOT EXISTS evm_lineage (uuid TEXT PRIMARY KEY,seq INTEGER,hold TEXT);
    CREATE TABLE IF NOT EXISTS evm_restore (id INTEGER PRIMARY KEY CHECK(id=1));`);
  if (!/^[A-Za-z0-9_-]{1,48}$/.test(project)) throw Error('Invalid recovery project');
  const restore = !!db.prepare('SELECT 1 FROM evm_restore').get();
  const prior = db.prepare('SELECT * FROM evm_lineage').get();
  if (restore && !prior && chainId !== 31337)
    throw Error('Cannot reconcile a restore without a journal identifier');
  if (
    prior &&
    (!Number.isSafeInteger(prior.seq) ||
      prior.seq < 0 ||
      db.prepare('SELECT count(*) n FROM evm_lineage').get().n !== 1)
  )
    throw Error('Invalid recovery lineage');
  const uuid = prior?.uuid ?? randomUUID();
  if (!/^[a-f0-9-]{36}$/.test(uuid)) throw Error('Invalid journal identifier');
  mkdirSync(dir ?? dirname(dbPath), { recursive: true, mode: 0o700 });
  const journal = join(dir ?? dirname(dbPath), '.dcn-' + (dir ? project + '-' + chainId : uuid) + '.sqlite');
  const release = acquireWriter(journal);
  let transaction = false;
  try {
    if (Boolean(prior) !== existsSync(journal))
      throw Error('Missing or conflicting independent recovery journal');
    if (prior) {
      const file = lstatSync(journal);
      if (!file.isFile() || file.nlink !== 1 || file.uid !== process.getuid() || file.mode & 0o077)
        throw Error('Unsafe recovery journal');
    }
    db.prepare('ATTACH DATABASE ? AS guard').run(journal);
    chmodSync(journal, 0o600);
    db.exec(
      'PRAGMA guard.synchronous=FULL; PRAGMA guard.journal_mode=DELETE; BEGIN IMMEDIATE; PRAGMA defer_foreign_keys=ON'
    );
    transaction = true;
    if (!prior) {
      db.exec(
        'CREATE TABLE guard.safe_state(uuid TEXT PRIMARY KEY,seq INTEGER,project TEXT,chain INTEGER,genesis TEXT)'
      );
      db.prepare('INSERT INTO guard.safe_state VALUES(?,0,?,?,?)').run(
        uuid,
        project,
        chainId,
        genesisHash ?? ''
      );
      db.prepare('INSERT INTO evm_lineage VALUES(?,0,NULL)').run(uuid);
    }
    const guard = db.prepare('SELECT * FROM guard.safe_state').get();
    if (
      !Number.isSafeInteger(guard?.seq) ||
      db.prepare('SELECT count(*) n FROM guard.safe_state').get().n !== 1 ||
      guard.uuid !== uuid ||
      guard.project !== project ||
      guard.chain !== chainId ||
      guard.genesis !== (genesisHash ?? '') ||
      guard.seq < (prior?.seq ?? 0)
    )
      throw Error('Recovery journal is stale or belongs to another deployment');
    const replicas = tables.map((t) => mirror(db, t, !prior));
    if (prior && (guard.seq > prior.seq || restore)) {
      if (db.prepare('PRAGMA guard.integrity_check').get().integrity_check !== 'ok')
        throw Error('Invalid recovery journal');
      for (const r of replicas.slice().reverse()) db.exec('DELETE FROM main.' + r.name);
      for (const r of replicas) {
        // Drop derivative counters that persistent triggers regenerated.
        if (['evm_anchor_revision', 'evm_graph_version', 'evm_graph_prefix'].includes(r.name))
          db.exec('DELETE FROM main.' + r.name);
        db.exec(r.copy);
      }
      db.prepare('UPDATE evm_lineage SET seq=?,hold=?').run(guard.seq, randomUUID());
      if (db.prepare('PRAGMA main.foreign_key_check').get()) throw Error('Inconsistent restored state');
    }
    if (restore) db.exec('DELETE FROM evm_restore');
    for (const r of replicas) r.install();
    db.exec('COMMIT');
    transaction = false;
    svc.recoveryBlocked = !!db.prepare('SELECT hold FROM evm_lineage').get().hold;
    return release;
  } catch (e) {
    try {
      if (transaction) db.exec('ROLLBACK');
    } finally {
      release();
    }
    throw e;
  }
}

// The operator must independently reconcile PT, the MCP approval store and
// the wallet on portable deployments. A one-use challenge binds that receipt
// to this restore, including the latest independently retained sequence.
export async function reconcileRestore(svc, history, project, senders, ptSenders, ack) {
  if (!svc.recoveryBlocked) return;
  const { db, chainId } = svc;
  const { hold, uuid, seq } = db.prepare('SELECT * FROM evm_lineage').get();
  const evm = new Set(senders.map(address));
  const pt = ptSenders.map(address);
  if (pt.some((w) => evm.has(w))) return;
  const records = db
    .prepare(
      `SELECT json_extract(i.payload,'$.transaction.from') sender,
    json_extract(i.payload,'$.transaction.nonce') nonce, i.tx_hash, o.state FROM evm_intents i
    LEFT JOIN evm_outcomes o USING(id) WHERE i.chain_id=?`
    )
    .all(chainId);
  if (records.some((r) => r.tx_hash && !['mined', 'reverted', 'replaced', 'prepared'].includes(r.state)))
    return;
  let indexed;
  if (chainId !== 31337) {
    if (
      !ack ||
      ack.hold !== hold ||
      ack.uuid !== uuid ||
      ack.project !== project ||
      ack.chain_id !== chainId ||
      ack.pt_reconciled !== true ||
      ack.mcp_reconciled !== true ||
      !evm.size ||
      records.some((r) => !evm.has(r.sender))
    )
      return;
    indexed = await history.status();
    const graph = svc.graph.status();
    if (
      !indexed.complete ||
      graph.failed ||
      !graph.anchor ||
      indexed.tip !== graph.anchor.number ||
      indexed.block_hash !== graph.anchor.hash
    )
      return;
    const mismatch = db
      .prepare(
        `SELECT 1 FROM evm_anchors a
      JOIN evm_intents i USING(id) JOIN evm_outcomes o USING(id)
      LEFT JOIN evm_executions t ON t.chain_id=a.chain_id AND t.height=a.block_number AND t.tx_hash=i.tx_hash
      LEFT JOIN evm_history_blocks b ON b.chain_id=a.chain_id AND b.height=a.block_number
      WHERE a.chain_id=? AND o.state IN ('mined','reverted')
        AND (t.tx_hash IS NULL OR t.success<>(o.state='mined') OR b.hash IS NOT a.block_hash)
      LIMIT 1`
      )
      .get(chainId);
    if (mismatch) return;
  }
  const tip = await svc.tip();
  const start = await header(svc.rpc, tip);
  if (indexed && (indexed.tip !== tip || indexed.block_hash !== start.hash)) return;
  await svc.assertCatalogue(tip);
  const wallets = [...new Set([...evm, ...pt, ...records.map((r) => r.sender)])].sort();
  for (const wallet of wallets) {
    const latest = number(await svc.rpc('eth_getTransactionCount', [wallet, 'latest']));
    const pending = number(await svc.rpc('eth_getTransactionCount', [wallet, 'pending']));
    if (pending !== latest || (chainId !== 31337 && ack.nonces?.[wallet] !== latest)) return;
    if (
      svc.reference &&
      number(await svc.reference('eth_getTransactionCount', [wallet, 'latest'])) !== latest
    )
      return;
    if (
      records.some(
        (r) => r.sender === wallet && ['mined', 'reverted', 'replaced'].includes(r.state) && r.nonce >= latest
      )
    )
      return;
  }
  if ((await svc.tip()) !== tip || (await header(svc.rpc, tip)).hash !== start.hash) return;
  const result = db.prepare('UPDATE evm_lineage SET hold=NULL WHERE hold=? AND seq=?').run(hold, seq);
  if (result.changes === 1) svc.recoveryBlocked = false;
}
