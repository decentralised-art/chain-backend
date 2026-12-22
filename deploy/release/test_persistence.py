"""Exercise the unpacked release on loopback with two offline RPC fixtures."""
from contextlib import ExitStack, contextmanager
import http.client
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import sqlite3
from contextlib import closing
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

from operations import Manager, attestation, checksum
import pack
from rollout import Unit, cycle

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'deploy/free_rpc'))
import dcn_mainnet as d
import dcn_limits
from test_stability import Fixture, KEYS, query

HEIGHT = 26679958


@unittest.skipUnless(os.environ.get("DCN_RELEASE_ROOT"), "Run with a verified release")
class RestoreProcess(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        stack.enter_context(patch.object(http.client, 'HTTPSConnection', side_effect=AssertionError('No network')))
        self.home = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        source = Path(os.environ["DCN_RELEASE_ROOT"]).resolve(strict=True)
        self.m = Manager(self.home / 'releases', self.home / 'contracts', self.home / 'vault', 'contracts')
        self.original = self.m.install(source, checksum(source / 'manifest.json'))
        self.m.switch(self.original)
        other = self.home / 'candidate'
        shutil.copytree(source, other)
        stamp = other / 'bin/build_timestamp'
        stamp.write_bytes(stamp.read_bytes() + b'\n')
        doc = json.loads((other / 'manifest.json').read_text())
        record = next(f for f in doc['files'] if f['path'] == 'bin/build_timestamp')
        record.update(sha256=checksum(stamp), size=stamp.stat().st_size)
        (other / 'manifest.json').write_bytes(pack.canonical(doc))
        self.updated = self.m.install(other, checksum(other / 'manifest.json'))
        self.assertNotEqual(self.updated, self.original)
        with socket.socket() as test:
            test.bind(('127.0.0.1', 0))
            self.port = test.getsockname()[1]
        self.fixture = Fixture()
        self.fixture.probe = True
        urls = [stack.enter_context(d.bridge(k, KEYS[k], self.fixture)) for k in ('VALIDATION_CLOUD', 'CHAINNODES')]
        self.secret = secrets.token_urlsafe(34)
        self.env = d.config(self.home, self.home, self.port, self.secret, *urls)
        self.env.update(DCN_RPC_ACCOUNTS=json.dumps(dcn_limits.ledger(self.m.state / 'accounting')),
                        DCN_RPC_BUDGET=json.dumps(d.BUDGET),
                        DCN_SERVER_ARGS=json.dumps(['--port', str(self.port), '--events-chain-id', '1']))
        self.get = lambda route, body=None: d.rpc_api(self.port, self.secret, route, body)
        self.cached = 'demand?chain_id=1&height=26679958&method=trace_filter&direction=in&address=0x' + 'b'*40

    @contextmanager
    def run_server(self, **options):
        manager = self.m
        command = [sys.executable, '-B', str(ROOT/'deploy/release/operations.py'),
                   '--root', str(manager.store), '--state', str(manager.state),
                   '--vault', str(manager.vault), '--profile', manager.profile, 'run']
        with (self.home/'server.log').open('w') as log:
            proc = subprocess.Popen(command, env={**self.env, **options}, cwd=self.home, stdin=subprocess.DEVNULL,
                                    stdout=log, stderr=subprocess.STDOUT)
            try:
                for _ in range(240):
                    if proc.poll() is not None:
                        self.fail((self.home/'server.log').read_text()[-950:].replace(self.secret, '<local>'))
                    try:
                        if self.get('health')['chain_id'] == 1:
                            break
                    except (ConnectionError, socket.timeout, http.client.HTTPException):
                        pass
                    time.sleep(.05)
                else:
                    self.fail('Contracts service timed out')
                with self.assertRaises(BlockingIOError), manager.lock():
                    self.fail('Writer lock was not held')
                yield proc
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(12)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
            self.m.verify(manager.active()['current'])

    def row(self, table, sql):
        path = self.m.primary(self.m.active()) / d.PROJECT / table
        with closing(sqlite3.connect(path.as_uri() + '?immutable=1', uri=True)) as db, db:
            return db.execute(sql).fetchone()

    def test_supervised_upgrade_backup_and_rollback_on_real_http(self):
        # Replace just systemctl, retaining real process locks, 3 HTTP probes,
        # version selection, disk state and independent counters.
        with patch.dict(os.environ, DCN_PROBE_PORT=str(self.port), DCN_PROBE_KEY=self.secret,
                        DCN_PROBE_PROJECT=d.PROJECT, DCN_EXPECT_CHAIN="1"):
            unit = Unit("contracts")
        with ExitStack() as running:
            def control(action):
                if action == "start":
                    running.enter_context(self.run_server())
                elif action == "stop":
                    running.close()
                else:
                    self.assertEqual(action, "is-active")
                    self.assertEqual(self.get('health')['chain_id'], 1)
            unit.control = control
            unit.start()
            evidence = self.get('demand', query(HEIGHT))['items'][0]['evidence_id']
            observed = attestation(self.m.state)
            for op, key in [('upgrade', self.updated), ('backup', None), ('rollback', self.original),
                            ('upgrade', self.updated)]:
                result = cycle(self.m, unit, op, key if op == 'upgrade' else None)
                if key:
                    self.assertEqual(result['current'], key)
                else:
                    self.assertTrue(self.m.snapshot(result['snapshot']).exists())
                self.assertEqual(self.get(self.cached)['items'][0]['evidence_id'], evidence)
                current = attestation(self.m.state)
                self.assertEqual(current[0], observed[0])
                self.assertGreaterEqual(current[1], observed[1])
                observed = current

    def test_rollout_restart_restore_and_review(self):
        with self.run_server():
            expected = self.get('demand', query(HEIGHT))['items'][0]['evidence_id']
        initial = self.m.switch(self.updated)['backup']
        with self.run_server() as p:
            self.assertEqual(self.get(self.cached)['items'][0]['evidence_id'], expected)
            repeat = dict(query(HEIGHT), refresh=True, idempotency_key="after-snapshot")
            durable = self.get('demand', repeat)
            submitted = self.get('jobs?limit=1')['items'][0]['request_id']
            p.kill()
            p.wait()
        live = attestation(self.m.state)
        self.assertGreater(live[1], attestation(self.m.snapshot(initial))[1])
        self.assertEqual(self.m.switch()['current'], self.original)
        with self.run_server():
            self.assertEqual(self.get(self.cached)['items'][0]['evidence_id'], expected)
        budget = 'select sum(cu) from rpc_usage'
        charged = self.row('rpc-budget.sqlite', budget)
        self.m.restore(initial)
        self.assertEqual(self.row('rpc-budget.sqlite', budget), charged)
        self.assertEqual(attestation(self.m.state), live)
        before = len(self.fixture.methods)
        with self.run_server():
            self.assertEqual(self.get(self.cached)['items'][0]['evidence_id'], expected)
            # The primary snapshot predates this submission. Restoring it cannot
            # roll back accepted keys, last results, or provider accounting.
            self.assertEqual(self.get('demand', repeat), durable)
            self.assertEqual(self.get('jobs?request_id='+submitted)['state'], 'succeeded')
        state = 'select uuid,hold,seq from evm_lineage'
        token, hold, seq = self.row('contracts.sqlite', state)
        self.assertTrue(hold)
        ack = dict(uuid=token, hold=hold, chain_id=1, project=d.PROJECT, pt_reconciled=True,
                   mcp_reconciled=True, nonces={})
        with self.run_server(DCN_RESTORE_ACK=json.dumps(ack), DCN_RELAY='off'):
            self.assertEqual(self.get(self.cached)['items'][0]['evidence_id'], expected)
        self.assertEqual(self.row('contracts.sqlite', state), (token, None, seq+1))
        self.assertEqual(len(self.fixture.methods), before)
        self.assertEqual(attestation(self.m.state), live)
        self.m.verify(self.updated)
        self.m.verify(self.original)
        self.assertEqual(self.m.active()['restored_from'], initial)

    def test_loss_of_host_quarantines_snapshot_until_external_review(self):
        with self.run_server():
            expected = self.get('demand', query(HEIGHT))['items'][0]['evidence_id']
        original = self.m
        key = original.backup()
        before = len(self.fixture.methods)
        fresh = Manager(original.store, self.home/'replacement', original.vault, 'contracts')
        active = fresh.bootstrap(self.original, snapshot=key)
        self.assertEqual(active['disaster_review'], key)
        with self.assertRaises(ValueError):
            fresh.run(0, [])
        with self.assertRaises(ValueError):
            fresh.reconcile(key, {})
        floors = {'VC': {'day_cu': 10000, 'month_cu': 20000}, 'CN': {'day_cu': 1000, 'month_cu': 2000}}
        fresh.reconcile(key, floors)
        self.m = fresh
        self.env['DCN_RPC_ACCOUNTS'] = json.dumps(dcn_limits.ledger(fresh.state / 'accounting'))
        with self.run_server():
            self.assertEqual(self.get(self.cached)['items'][0]['evidence_id'], expected)
        self.assertTrue(self.row('contracts.sqlite', 'select hold from evm_lineage')[0])
        self.assertEqual(len(self.fixture.methods), before)
        from operations import reader
        with reader(fresh.state/'accounting/rpc-accounts.sqlite') as db:
            charges = dict(db.execute('select provider,sum(cu) from rpc_account_usage group by provider'))
            self.assertGreaterEqual(charges['VC'], 20000)
            self.assertGreaterEqual(charges['CN'], 2000)
        self.assertEqual(original.snapshot(key).name, 'payload')

    def test_missing_journal_mismatched_port_and_rewound_guard_stop_restore(self):
        with self.run_server():
            self.get('demand', query(HEIGHT))
        key = self.m.backup()
        before = self.m.active()
        assignment = self.m.primary(before)/'.dcn-wallets-1.json'
        data = assignment.read_bytes()
        assignment.write_text('{}')
        with self.assertRaises(ValueError):
            self.m.restore(key)
        assignment.write_bytes(data)
        journal = self.m.state/'journal/.dcn-local-free-1.sqlite'
        ledger = Path(str(journal)+'.jobs.sqlite')
        ledger.rename(ledger.with_suffix('.held'))
        for operation in (self.m.backup, lambda: self.m.restore(key)):
            with self.assertRaises(ValueError):
                operation()
        ledger.with_suffix('.held').rename(ledger)
        with closing(sqlite3.connect(ledger)) as db, db:
            db.execute("UPDATE binding SET chain=2")
        with self.assertRaisesRegex(ValueError, 'unrelated job ledger'):
            self.m.restore(key)
        with closing(sqlite3.connect(ledger)) as db, db:
            db.execute("UPDATE binding SET chain=1")
        journal.rename(journal.with_suffix('.retained'))
        with self.assertRaises(ValueError):
            self.m.restore(key)
        journal.with_suffix('.retained').rename(journal)
        with closing(sqlite3.connect(self.m.state/'guard/accounting.pin')) as db, db:
            db.execute("UPDATE rpc_guard SET sequence=0")
        with self.assertRaises(ValueError):
            self.m.restore(key)
        self.assertEqual(self.m.active(), before)

    def test_migrate_separate_free_rpc_launcher_after_shutdown_only(self):
        # Exercise the free_rpc launcher's nested journal and established marker.
        home = self.home/'launcher'
        home.mkdir(mode=0o700)
        state, ledger = home/'state', home/'accounting'
        src = state/'db'
        new = Manager(self.m.store, self.home/'new', self.home/'new-vault', 'contracts')
        assets = dict(source=src, journal=src/d.PROJECT/'journal', accounting=ledger, guard=home/'guard')
        with d.server(state, KEYS, self.port, transport=self.fixture, accounting=ledger,
                      aggregate=d.BUDGET) as client:
            expected = client('demand', query(HEIGHT))['items'][0]['evidence_id']
            with self.assertRaisesRegex(sqlite3.OperationalError, 'locked'):
                new.bootstrap(self.updated, **assets)
        with self.assertRaisesRegex(ValueError, 'independent RPC account'):
            new.bootstrap(self.updated, source=src, journal=assets['journal'])
        proof = checksum(src/d.PROJECT/'contracts.sqlite')
        first = new.bootstrap(self.updated, **assets)
        self.assertEqual(proof, checksum(src/d.PROJECT/'contracts.sqlite'))
        self.assertFalse((new.primary(first)/d.PROJECT/'journal').exists())
        self.assertEqual(attestation(new.state), attestation(home))
        new.reconcile(first['disaster_review'], {p:dict(day_cu=50, month_cu=60) for p in ('CN', 'VC')})
        self.m = new
        self.env['DCN_RPC_ACCOUNTS'] = json.dumps(dcn_limits.ledger(new.state/'accounting'))
        with self.run_server():
            self.assertEqual(self.get(self.cached)['items'][0]['evidence_id'], expected)

    def test_migrate_cold_tree_and_reject_duplicate_import(self):
        with self.run_server():
            self.get('demand', query(HEIGHT))
        base = self.m
        new = Manager(base.store, self.home/'migrated', self.home/'new-vault', 'contracts')
        prior = base.primary(base.active())
        assets = dict(source=prior, journal=base.state/'journal',
                      accounting=base.state/'accounting', guard=base.state/'guard')
        first = new.bootstrap(self.updated, **assets)
        with self.assertRaises(ValueError):
            new.bootstrap(self.updated, **assets)
        new.reconcile(first['disaster_review'], {p:dict(day_cu=50, month_cu=60) for p in ('CN', 'VC')})
        self.assertTrue((prior/'local-free/contracts.sqlite').exists())
        self.m = new
        self.env['DCN_RPC_ACCOUNTS'] = json.dumps(dcn_limits.ledger(new.state/'accounting'))
        with self.run_server():
            self.assertEqual(len(self.get(self.cached)['items']), 1)

    def test_standalone_pt_uses_snapshot_and_no_contracts_runtime(self):
        self.m = Manager(self.m.store, self.home/'pt', self.home/'vault-pt', 'pt')
        self.m.switch(self.original)
        self.env['DCN_CONTRACTS_RPC'] = 'invalid'
        self.env['DCN_RPC_ACCOUNTS'] = 'invalid'
        self.env.pop('DCN_PROJECTS', None)
        self.env['DCN_SERVER_ARGS'] = json.dumps(['--port', str(self.port), '--events-chain-id', '31337'])
        def pt_version(*_):
            conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=8)
            try:
                conn.request('GET','/chain/version')
                res = conn.getresponse()
                self.assertEqual(res.status, 200)
                self.assertTrue(json.loads(res.read())['version'])
                return {'chain_id':1}
            finally:
                conn.close()
        self.get = pt_version
        with self.run_server():
            pt_version()
        self.assertFalse(any(self.m.state.rglob('contracts.sqlite')))
        self.assertTrue((self.m.primary(self.m.active())/'registry.sqlite').exists())
        key = self.m.switch(self.updated)['backup']
        with self.run_server():
            pt_version()
        self.m.restore(key)
        self.m.approve_pt(key)
        with self.run_server():
            pt_version()
        self.assertEqual(self.fixture.methods, [])
