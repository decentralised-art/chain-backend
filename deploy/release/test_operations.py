"""Private, disconnected deployment and recovery acceptance tests."""
import json
from pathlib import Path
import sqlite3
from contextlib import closing
import tempfile
import unittest
from unittest.mock import patch

from operations import Manager, publish, attestation
from rollout import cycle, expand_quality

A, B = '1' * 64, '2' * 64


class Process:
    def __init__(self, m):
        self.m = m
        self.actions = []
        self.failure = None

    def stop(self):
        self.actions.append('stop')

    def start(self):
        current = self.m.active()['current']
        self.actions.append(current)
        if current == self.failure:
            raise RuntimeError('failed smoke check')


class LocalOperator(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        home = self.home = Path(temp.name).resolve()
        m = self.m = Manager(home/'packages', home/'state', home/'vault', 'pt')
        # Rollout state transitions use stand-in digests. test_persistence uses packaged binaries.
        m.verify = lambda key: self.assertIn(key, (A, B))
        self.primary = m.primary(m.switch(A))
        self.example = self.primary / 'deployment.json'
        self.example.write_bytes(b'{}')
        self.unit = Process(m)

    def test_two_updates_and_rollback_preserve_data_and_release_history(self):
        m, unit = self.m, self.unit
        initial = cycle(m, unit, 'upgrade', B)
        self.example.write_text('{"block": 15}')
        self.assertEqual(cycle(m, unit, 'rollback')['current'], A)
        self.assertEqual(cycle(m, unit, 'upgrade', B)['current'], B)
        self.assertEqual(json.loads(self.example.read_bytes())['block'], 15)
        self.assertEqual((m.snapshot(initial['backup'])/'primary/deployment.json').read_bytes(), b'{}')
        self.assertEqual(unit.actions, ['stop', B, 'stop', A, 'stop', B])
        self.assertEqual(cycle(m, unit, 'backup')['snapshot'], m.backup())

    def test_failed_probe_goes_back_to_previous_release_without_rewinding_storage(self):
        self.unit.failure = B
        with self.assertRaises(RuntimeError):
            cycle(self.m, self.unit, 'upgrade', B)
        self.assertEqual(self.m.active()['current'], A)
        self.assertEqual(self.unit.actions, ['stop', B, 'stop', A])
        self.assertTrue(self.example.exists())
        self.assertFalse((self.m.state/'maintenance.json').exists())

    def test_resume_after_interruption(self):
        m = self.m
        publish(m.state/'maintenance.json', dict(prior=m.active(), target=B, profile='pt',
                schema=m.schema(m.active()), generation=m.active()['generation']))
        m.switch(B)
        with self.assertRaises(ValueError):
            cycle(m, self.unit, 'backup')
        self.assertEqual(cycle(m, self.unit, 'resume')['current'], A)
        self.assertEqual(self.unit.actions, ['stop', A])

        self.assertIsNone(m.active()['previous'])

    def test_ddl_change_prevents_automatic_and_manual_downgrade(self):
        m, unit = self.m, self.unit

        def failed_migration():
            with closing(sqlite3.connect(self.primary/'registry.sqlite')) as db, db:
                db.execute("create table incompatible(id)")
            raise RuntimeError('failed smoke after DDL')

        unit.start = failed_migration
        with self.assertRaisesRegex(ValueError, 'incompatible schema'):
            cycle(m, unit, 'upgrade', B)
        self.assertEqual(m.active()['current'], B)
        self.assertTrue((m.state/'maintenance.json').exists())
        with self.assertRaisesRegex(ValueError, 'Interrupted maintenance'):
            m.run(0, [])
        with self.assertRaisesRegex(ValueError, 'incompatible schema'):
            cycle(m, unit, 'resume')
        with self.assertRaisesRegex(ValueError, 'Incompatible schema'):
            m.switch()
        self.assertEqual(m.active()['current'], B)

    def test_quality_expansion_preserves_parent_data_and_rejects_name_collisions(self):
        with closing(sqlite3.connect(':memory:')) as db:
            db.execute('PRAGMA foreign_keys=ON')
            db.execute('CREATE TABLE evm_demand_scopes(id INTEGER PRIMARY KEY)')
            db.execute('CREATE TABLE evm_compilations(artifact_hash TEXT PRIMARY KEY)')
            db.execute('INSERT INTO evm_demand_scopes VALUES(4)')
            expand_quality(db)
            db.execute('INSERT INTO evm_demand_dual VALUES(4)')
            expand_quality(db)
            self.assertEqual(db.execute('SELECT * FROM evm_demand_dual').fetchall(), [(4,)])
            db.execute('DELETE FROM evm_demand_scopes')
            self.assertEqual(db.execute('SELECT * FROM evm_demand_dual').fetchall(), [])
        with closing(sqlite3.connect(':memory:')) as db:
            db.execute('CREATE TABLE evm_source_units(wrong TEXT)')
            with self.assertRaisesRegex(ValueError, 'Unexpected quality database layout'):
                expand_quality(db)
            self.assertEqual(db.execute("SELECT count(*) FROM sqlite_master").fetchone()[0], 1)

    def test_interrupted_migration_can_resume(self):
        import os
        original = os.rename

        def interrupt(src, dst):
            if 'import-' in str(src) and 'generations' in str(dst):
                raise OSError('simulated restart')
            return original(src, dst)

        m = Manager(self.m.store, self.home/'new', self.m.vault, 'pt')
        m.verify = self.m.verify
        with patch('operations.os.rename', side_effect=interrupt), self.assertRaises(OSError):
            m.bootstrap(B, source=self.primary)
        with self.assertRaises(ValueError):
            m.switch(B)
        new = m.finish_import()
        self.assertEqual((m.primary(new)/self.example.name).read_bytes(), self.example.read_bytes())
        other = Manager(self.m.store, self.home/'other', self.m.vault, 'pt')
        other.verify = self.m.verify
        self.assertNotEqual(new['pt_review'], other.bootstrap(B, source=self.primary)['pt_review'])

    def test_missing_ledger_and_guard_never_get_a_fresh_quota(self):
        (self.home/'accounting').mkdir()
        publish(self.home/'accounting/initialized', {'initialized': True})
        with self.assertRaises(ValueError):
            attestation(self.home)

    def test_full_disk_prevents_switch_and_keeps_old_process_startable(self):
        with patch('operations.clone', side_effect=OSError(28, 'no space')):
            with self.assertRaises(OSError):
                cycle(self.m, self.unit, 'upgrade', B)
        self.assertEqual(self.m.active()['current'], A)
        self.assertEqual(self.unit.actions, ['stop', 'stop', A])

    def test_lock_and_profile_exclusion(self):
        m = self.m
        with m.lock(), self.assertRaises(BlockingIOError), m.lock():
            self.fail('simultaneous writer')
        other = Manager(m.store, m.state, m.vault, 'contracts')
        with self.assertRaises(ValueError):
            other.active()
        with self.assertRaises(ValueError):
            Manager(m.store, m.store/'persistent', m.vault, 'pt')

    def test_backup_captures_wal_and_pt_requires_review(self):
        m = self.m
        db = sqlite3.connect(self.primary/'registry.sqlite')
        try:
            self.assertEqual(db.execute('pragma journal_mode=wal').fetchone()[0], 'wal')
            db.executescript('create table evidence(id text); insert into evidence values("old")')
            key = m.backup()
            db.executescript('insert into evidence values("new")')
        finally:
            db.close()
        restored = m.restore(key)
        new = m.primary(restored)
        self.assertEqual(restored['pt_review'], key)
        with self.assertRaises(ValueError):
            m.run(0, [])
        with self.assertRaises(ValueError):
            m.approve_pt(A)
        for folder, count in [(new, 1), (self.primary, 2)]:
            with closing(sqlite3.connect(folder/'registry.sqlite')) as db, db:
                self.assertEqual(db.execute('select count(*) from evidence').fetchone()[0], count)
        self.assertNotIn('pt_review', m.approve_pt(key))

    def test_reject_damaged_or_wrong_service_snapshot(self):
        m = self.m
        original = m.active()
        key = m.backup()
        e = Manager(m.store, self.home/'evm', m.vault, 'contracts')
        with self.assertRaises(ValueError):
            e.snapshot(key)
        (m.snapshot(key)/'primary/deployment.json').write_bytes(b'changed')
        with self.assertRaises(ValueError):
            m.restore(key)
        self.assertEqual(original, m.active())
        self.assertEqual(self.example.read_bytes(), b'{}')

    def test_symlink_corrupt_database_or_missing_identity_stops_update(self):
        link = self.primary/'alias'
        link.symlink_to(self.example)
        with self.assertRaises(ValueError):
            self.m.backup()
        link.unlink()
        (self.primary/'events.sqlite').write_bytes(b'invalid')
        with self.assertRaises(ValueError):
            self.m.switch(B)
        self.assertEqual(self.m.active()['current'], A)
        self.m.control.unlink()
        with self.assertRaises(ValueError):
            self.m.switch(B)

    def test_ledger_guard_must_match(self):
        for name, table in [('guard/accounting.pin', 'rpc_guard'), ('accounting/rpc-accounts.sqlite', 'rpc_policy')]:
            path = self.home/name
            path.parent.mkdir()
            with closing(sqlite3.connect(path)) as db, db:
                db.executescript('CREATE TABLE '+table+'(id,instance,sequence); INSERT INTO '+table+' VALUES (1, "id",1)')
        self.assertEqual(attestation(self.home), ('id', 1))
        with closing(sqlite3.connect(self.home/'guard/accounting.pin')) as db, db:
            db.execute('UPDATE rpc_guard SET sequence=2')
        with self.assertRaises(ValueError):
            attestation(self.home)


if __name__ == '__main__':
    unittest.main()
