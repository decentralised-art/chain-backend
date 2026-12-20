import { DatabaseSync } from 'node:sqlite';
import { existsSync, chmodSync, linkSync, mkdtempSync, rmSync, statSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

// A separate SQLite handle provides an OS-backed lifetime lock. It does not
// block readers or writers of the primary WAL and is released on process exit.
export function acquireWriter(path) {
  if (path === ':memory:') return () => {};
  const lease = new DatabaseSync(path + '.writer.sqlite');
  try {
    lease.exec('PRAGMA busy_timeout=0; BEGIN EXCLUSIVE');
  } catch {
    lease.close();
    throw Error('Writer already active or the storage lease is unavailable');
  }
  return () => lease.close();
}

function check(db) {
  if (
    db.prepare('PRAGMA integrity_check').get().integrity_check !== 'ok' ||
    db.prepare('PRAGMA foreign_key_check').get()
  )
    throw Error('Database integrity check failed');
  const tables = new Set(
    db
      .prepare("SELECT name FROM sqlite_master WHERE type='table'")
      .all()
      .map((row) => row.name)
  );
  if (!['evm_intents', 'evm_contracts', 'evm_dependency_watches'].every((n) => tables.has(n)))
    throw Error('Not a DCN contracts database');
  return {
    intents: db.prepare('SELECT count(*) AS n FROM evm_intents').get().n,
    deployments: db.prepare('SELECT count(*) AS n FROM evm_contracts').get().n,
  };
}

export function snapshot(source, output, { restore = false } = {}) {
  if (
    !statSync(source).isFile() ||
    existsSync(output) ||
    existsSync(output + '-wal') ||
    existsSync(output + '-shm')
  )
    throw Error('Choose an existing source and a fresh destination');
  const temp = mkdtempSync(join(dirname(output), '.snapshot-'));
  const dest = join(temp, 'copy.sqlite');
  try {
    const db = new DatabaseSync(source, { readOnly: true });
    try {
      check(db);
      db.prepare('VACUUM INTO ?').run(dest);
    } finally {
      db.close();
    }
    chmodSync(dest, 0o600);
    const copy = new DatabaseSync(dest, { readOnly: !restore });
    let counts;
    try {
      counts = check(copy);
      if (restore) {
        // The marker is part of the copy before it is linked under its final
        // name. A crash cannot publish an unmarked restored database.
        copy.exec(`PRAGMA journal_mode=DELETE;
          CREATE TABLE IF NOT EXISTS evm_restore (id INTEGER PRIMARY KEY CHECK(id=1));
          INSERT OR REPLACE INTO evm_restore VALUES(1)`);
      }
    } finally {
      copy.close();
    }
    linkSync(dest, output);
    return counts;
  } finally {
    rmSync(temp, { recursive: true, force: true });
  }
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  process.umask(0o077);
  const [action, src, dst] = process.argv.slice(2);
  if (!['backup', 'restore'].includes(action) || !src || !dst)
    throw Error('Use backup|restore SOURCE NEW_DESTINATION');
  console.log(JSON.stringify(snapshot(resolve(src), resolve(dst), { restore: action === 'restore' })));
}
