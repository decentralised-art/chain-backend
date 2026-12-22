import { test } from 'node:test';
import { strict as assert } from 'node:assert';
import { spawnSync } from 'node:child_process';
import { DatabaseSync } from 'node:sqlite';
import { join } from 'node:path';
import { tmpdir } from 'node:os';
import { mkdtempSync, rmSync, statSync } from 'node:fs';
import { acquireWriter, snapshot } from '../src/storage.mjs';
import { Contracts } from '../src/contracts.mjs';

test('interruption and SQLite page limit preserve committed intentions and release writer lease', (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'dcn-storage-'));
  t.after(() => rmSync(dir, { recursive: true, force: true }));
  const file = join(dir, 'primary.sqlite');
  const svc = new Contracts({ dbPath: file, chainId: 31337 });
  svc.db.exec(`INSERT INTO evm_intents VALUES('committed',31337,0,'{}',NULL)`);
  svc.close();
  const died = spawnSync(
    process.execPath,
    [
      '--input-type=module',
      '-e',
      `
   import {DatabaseSync} from 'node:sqlite';
   import {acquireWriter} from '${new URL('../src/storage.mjs', import.meta.url).href}';
   const release=acquireWriter(process.argv[1]);
   const db=new DatabaseSync(process.argv[1]);
   db.exec("BEGIN IMMEDIATE; DELETE FROM evm_intents");
   process.exit(71);
 `,
      file,
    ],
    { env: {}, timeout: 5000 }
  );
  assert.equal(died.status, 71, died.stderr.toString());
  const close = acquireWriter(file);
  const db = new DatabaseSync(file);
  try {
    const cap = db.prepare('PRAGMA page_count').get().page_count;
    db.exec('PRAGMA max_page_count=' + cap);
    assert.throws(
      () =>
        db.exec(`BEGIN IMMEDIATE;
      DELETE FROM evm_intents;
      INSERT INTO evm_intents VALUES('too_large',31337,0,json_object('data',hex(zeroblob(2097152))),NULL);
      COMMIT;`),
      (e) => e.errcode === 13
    );
    assert.equal(db.prepare('SELECT id FROM evm_intents').get().id, 'committed');
    const dest = join(dir, 'backup.sqlite');
    assert.equal(snapshot(file, dest).intents, 1);
    assert.equal(statSync(dest).mode & 0o777, 0o600);
  } finally {
    db.close();
    close();
  }
});
