#!/usr/bin/env python3
"""Offline, per-service releases and cold snapshots. Only 'run' starts a backend."""
import argparse
import contextlib
from datetime import datetime, timezone
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import sqlite3
import stat
import sys
import tempfile
import uuid

import pack


def require(ok, message):
    if not ok:
        raise ValueError(message)


def identity(value):
    require(isinstance(value, str) and re.fullmatch('[a-f0-9]{64}', value), 'Expected a full SHA-256 digest')
    return value


def private(path):
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    s = path.lstat()
    require(stat.S_ISDIR(s.st_mode) and s.st_uid == os.geteuid() and not s.st_mode & 0o077,
            'Use a private directory owned by the service account')
    return path


def sync(path):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def sync_tree(root):
    for folder, _, names in os.walk(root, topdown=False):
        for name in names:
            sync(Path(folder) / name)
        sync(folder)


def publish(path, data):
    with tempfile.NamedTemporaryFile(dir=path.parent, mode='w', delete=False) as f:
        json.dump(data, f, sort_keys=True, separators=(',', ':'))
        f.flush()
        os.fsync(f.fileno())
    os.replace(f.name, path)
    sync(path.parent)


def checksum(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def local_pt_cache(state, package, sha):
    """Reuse only local deployments built against exactly these PT sources and compiler."""
    manifest = (package / 'manifest.json').read_bytes()
    require(hashlib.sha256(manifest).hexdigest() == sha, 'Unexpected PT manifest')
    inputs = sorted((item['path'], item['sha256']) for item in json.loads(manifest)['files']
                    if item['path'].startswith('pt/') or item['path'] == pack.compiler('linux-x86_64'))
    folder = private(state / 'compile-cache')
    key = folder / 'key'
    if not key.exists() and not key.is_symlink():
        with tempfile.NamedTemporaryFile(dir=folder, delete=False) as temp:
            temp.write(secrets.token_bytes(32))
            temp.flush()
            os.fsync(temp.fileno())
        os.replace(temp.name, key)
        sync(folder)
    info = key.lstat()
    require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and info.st_uid == os.geteuid()
            and info.st_size == 32 and info.st_mode & 0o777 == 0o600, 'Invalid PT cache key')
    return dict(DCN_PT_CACHE_DIR=str(folder), DCN_PT_INPUT_ID=hashlib.sha256(pack.canonical(inputs)).hexdigest())


def inventory(folder):
    require(folder.is_dir() and not folder.is_symlink(), 'Missing or unsafe state directory')
    files = {}
    for item in sorted(folder.rglob('*')):
        require(not item.is_symlink(), 'Links are not supported in durable state')
        if item.is_dir():
            continue
        require(item.is_file() and item.stat().st_nlink == 1, 'Expected a regular private state file')
        files[item.relative_to(folder).as_posix()] = checksum(item)
    return files


def database(path):
    if path.stat().st_size < 16:
        return False
    with path.open('rb') as f:
        return f.read(16) == b'SQLite format 3\x00'


@contextlib.contextmanager
def reader(path):
    require(path.is_file() and not path.is_symlink() and database(path), 'Missing or invalid SQLite file')
    wal = Path(str(path) + '-wal')
    rollback = Path(str(path) + '-journal')
    require(not rollback.exists() or rollback.stat().st_size == 0, 'Pending SQLite rollback requires recovery')
    # A quiescent WAL-mode file can have no sidecars after checkpoint. Some
    # read-only SQLite builds cannot create the transient shared memory file.
    mode = '?mode=ro' if wal.exists() and wal.stat().st_size else '?immutable=1'
    with contextlib.closing(sqlite3.connect(path.as_uri() + mode, uri=True, timeout=3)) as db:
        db.execute('PRAGMA trusted_schema=OFF')
        db.execute('PRAGMA query_only=ON')
        yield db


def check_db(path):
    with reader(path) as db:
        require(db.execute('PRAGMA integrity_check').fetchall() == [('ok',)], 'SQLite integrity check failed')
        require(not db.execute('PRAGMA foreign_key_check').fetchone(), 'SQLite foreign key check failed')


def clone(source, target):
    """The service lock excludes writers. Fold committed WAL pages into each snapshot."""
    private(target)
    files = inventory(source)
    # SQLite writer leases and per-installation RPC hold identities are local
    # to this writer. Copies must acquire new leases and cannot reclaim its holds.
    files = [name for name in files if not re.search(r'\.writer\.sqlite(?:-journal|-wal|-shm)?$', name)]
    databases = {name for name in files if database(source / name)}
    for name in files:
        src, dst = source / name, target / name
        if any(name.endswith(s) and name[:-len(s)] in databases for s in ('-wal', '-shm', '-journal')):
            continue
        require(not name.endswith(('-wal', '-shm', '-journal')), 'Orphaned database sidecar: ' + name)
        dst.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        if name in databases:
            with reader(src) as db, contextlib.closing(sqlite3.connect(dst)) as copy:
                db.backup(copy)
                copy.execute('PRAGMA journal_mode=DELETE')
            check_db(dst)
        else:
            require(not (name.endswith(('.db', '.sqlite', '.pin'))),
                    'Invalid database header')
            shutil.copyfile(src, dst)
        dst.chmod(0o600)
    # Some PT runtime directories are meaningful even before the first publication.
    for folder in source.rglob('*'):
        if folder.is_dir():
            (target / folder.relative_to(source)).mkdir(mode=0o700, parents=True, exist_ok=True)


def attestation(folder):
    ledger, guard = folder / 'accounting/rpc-accounts.sqlite', folder / 'guard/accounting.pin'
    if not ledger.exists() and not guard.exists():
        require(not any((folder/'accounting'/mark).exists() for mark in ('initialized', 'established')),
                'Lost RPC ledger and guard')
        return None
    with reader(ledger) as budget, reader(guard) as pin:
        a = budget.execute('SELECT instance,sequence FROM rpc_policy WHERE id=1').fetchone()
        b = pin.execute('SELECT instance,sequence FROM rpc_guard WHERE id=1').fetchone()
        require(a and a == b, 'RPC counter and independent guard disagree')
        return a


def lineage(primary, journal):
    result = {}
    for path in primary.rglob('contracts.sqlite'):
        with reader(path) as db:
            project, chain = db.execute('SELECT project,chain FROM evm_project WHERE id=1').fetchone()
            require(re.fullmatch(r'[A-Za-z0-9_-]{1,48}', project) and type(chain) is int, 'Invalid project')
            row = db.execute('SELECT uuid,seq FROM evm_lineage').fetchone()
            require(row, 'Missing primary lineage')
        mirror = journal / ('.dcn-%s-%d.sqlite' % (project, chain))
        with reader(mirror) as db:
            safe = db.execute('SELECT uuid,seq FROM safe_state WHERE project=? AND chain=?', (project, chain)).fetchone()
            require(safe and safe[0] == row[0] and safe[1] >= row[1], 'Stale or unrelated independent journal')
            app = db.execute('PRAGMA application_id').fetchone()[0]
            require(app in (0, 1145261642), 'Unrecognized recovery journal')
        jobs = Path(str(mirror) + '.jobs.sqlite')
        if app or jobs.exists():
            with reader(jobs) as db:
                require(db.execute('PRAGMA application_id').fetchone() == (1145261642,) and
                        db.execute('PRAGMA user_version').fetchone() == (1,) and
                        db.execute('SELECT project,chain,lineage FROM binding').fetchall() == [(project,chain,row[0])],
                        'Missing or unrelated job ledger')
                require(not db.execute('PRAGMA foreign_key_check').fetchone(), 'Invalid demand receipt')
        result[path.relative_to(primary).as_posix()] = list(safe)
    return result


class Manager:
    def __init__(self, root, state, vault, profile):
        require(profile in ('pt', 'contracts'), 'Choose a single service')
        self.profile = profile
        paths = [Path(p).expanduser().absolute() for p in (root, state, vault)]
        require(all(p.resolve() == p and p != Path('/') for p in paths), 'Use canonical absolute directories')
        require(len(set(paths)) == 3 and not any(a in b.parents for a in paths for b in paths),
                'Release store, state and backups must be separate')
        self.store, self.state, self.vault = paths
        private(self.state)
        self.control = self.state / 'active.json'
        self.generations = private(self.state / 'generations')

    @contextlib.contextmanager
    def lock(self):
        fd = os.open(self.state / 'service.lock', os.O_CREAT | os.O_NOFOLLOW | os.O_RDWR, 0o600)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            yield fd
        finally:
            os.close(fd)

    def verify(self, sha):
        directory = self.store / identity(sha)
        require(directory.resolve() == directory, 'Invalid package path')
        pack.verify(directory, sha)
        return directory

    def install(self, source, sha):
        """Install into a new directory. No running service or state is changed."""
        identity(sha)
        require(not source.is_symlink(), 'Expected a real release directory')
        pack.verify(source, sha)
        private(self.store)
        dest = self.store / sha
        if not dest.exists():
            with tempfile.TemporaryDirectory(dir=self.store) as tmp:
                stage = Path(tmp) / 'release'
                shutil.copytree(source, stage, symlinks=True)
                pack.verify(stage, sha)
                sync_tree(stage)
                os.rename(stage, dest)
                sync(self.store)
        self.verify(sha)
        return sha

    def active(self):
        require(self.control.is_file() and not self.control.is_symlink(), 'No active deployment')
        a = json.loads(self.control.read_text())
        require(a['profile'] == self.profile and a['store'] == str(self.store)
                and a['vault'] == str(self.vault), 'Deployment identity mismatch')
        identity(a['current'])
        return a

    def generation(self, a):
        require(re.fullmatch('[a-f0-9]{32}', a['generation']), 'Invalid generation')
        path = self.generations / a['generation']
        require(path.is_dir() and not path.is_symlink(), 'Missing state generation')
        return path

    def primary(self, a):
        path = self.generation(a) / ('storage' if self.profile == 'pt' else 'data')
        require(path.is_dir() and not path.is_symlink(), 'Missing service data')
        return path

    def schema(self, a):
        # Before moving a pointer backwards, compare schema and user versions.
        # Data changes alone must not roll back. New incompatible DDL needs review.
        result = {}
        for folder in ([self.primary(a), self.state / 'journal'] if self.profile == 'contracts'
                       else [self.primary(a)]):
            for file in sorted(folder.rglob('*')):
                if not file.name.endswith(('.db', '.sqlite')) or file.name.endswith('.writer.sqlite'):
                    continue
                with reader(file) as db:
                    info = [db.execute("PRAGMA user_version").fetchone()[0],
                            db.execute("SELECT type,name,sql FROM sqlite_master WHERE sql IS NOT NULL "
                                       "ORDER BY type,name").fetchall()]
                result[folder.name + '/' + file.relative_to(folder).as_posix()] = info
        return hashlib.sha256(json.dumps(result, sort_keys=True).encode()).hexdigest()

    def switch(self, sha=None):
        if not self.control.exists():
            self.verify(sha)
            require(not any(self.generations.iterdir()) and
                    not any((self.state / x).exists() for x in ('journal', 'accounting', 'guard', 'bootstrap.json')),
                    'Existing state requires recovery')
            generation = uuid.uuid4().hex
            path = private(self.generations / generation)
            private(path / ('storage' if self.profile == 'pt' else 'data'))
            if self.profile == 'contracts':
                for name in ('journal', 'accounting', 'guard'):
                    private(self.state / name)
            sync_tree(path)
            sync(self.generations)
            a = dict(profile=self.profile, store=str(self.store), vault=str(self.vault),
                     current=sha, previous=None, generation=generation, backup=None)
        else:
            a = self.active()
            target = sha or a['previous']
            self.verify(target)
            if a['current'] == target:
                return a
            schema = self.schema(a)
            if target == a['previous'] and a.get('rollback_schema'):
                require(a['rollback_schema'] == schema, 'Incompatible schema. Reconcile before rollback')
            backup = self.backup()
            a.update(current=target, previous=a['current'], backup=backup, rollback_schema=schema)
        publish(self.control, a)
        return a

    def bootstrap(self, sha, source=None, snapshot=None, journal=None, accounting=None, guard=None):
        """Cold migration or disaster drill. Stage into an empty service root, never overwrite a survivor."""
        self.verify(sha)
        require(not self.control.exists() and not any(self.generations.iterdir())
                and not any((self.state / x).exists() for x in ('journal', 'accounting', 'guard')),
                'Recovery needs an empty service state')
        require(bool(source) != bool(snapshot), 'Choose one recovery source')
        require(bool(accounting) == bool(guard), 'Accounting and guard must come from the same recovery point')
        if snapshot:
            payload = self.snapshot(snapshot)
            source = payload / 'primary'
            if self.profile == 'contracts':
                journal = journal or payload / 'journal'
                accounting = accounting or payload / 'accounting'
                guard = guard or payload / 'guard'
        else:
            require(self.profile == 'pt' or journal, 'A stopped Contracts service needs its independent journal')
            if self.profile == 'contracts' and (source.parent/'accounted').exists():
                require(accounting and guard, 'The launcher used an independent RPC account and guard')
        for path in (source, journal, accounting, guard):
            if path:
                require(path.is_dir() and path.resolve() == path and not path.is_symlink(),
                        'Use a canonical cold directory')
                require(all(path != directory and directory not in path.parents and path not in directory.parents
                            for directory in (self.state, self.store)), 'Source overlaps installation')
        uid = uuid.uuid4().hex
        require(not (self.state/'bootstrap.json').exists(), 'Use finish-import to resume the verified import')
        if not snapshot:
            for folder in (source, journal):
                if not folder:
                    continue
                for lease in folder.rglob('*.writer.sqlite'):
                    require(not lease.is_symlink(), 'Unsafe source lease')
                    with contextlib.closing(sqlite3.connect(lease.as_uri()+'?mode=ro', uri=True, timeout=0)) as db:
                        db.execute('SELECT count(*) FROM sqlite_schema').fetchone()
        observed = {path: inventory(path) for path in (source, journal, accounting, guard) if path}
        with tempfile.TemporaryDirectory(dir=self.state) as tmp:
            stage = Path(tmp)
            home = private(stage / uid)
            dst = home / ('storage' if self.profile == 'pt' else 'data')
            clone(source, dst)
            require(inventory(dst), 'Empty recovery point')
            if self.profile == 'contracts':
                # A legacy data tree can hold its own journal. Keep the separately
                # captured copy only. Never copy a mirror back over an active one.
                if source in journal.parents:
                    require(journal.name == 'journal', 'Specify a journal directory outside the data root')
                    shutil.rmtree(dst / journal.relative_to(source))
                for provider, name in [(journal, 'journal'), (accounting, 'accounting'), (guard, 'guard')]:
                    if provider:
                        clone(provider, stage / name)
                    else:
                        private(stage / name)
                live = attestation(stage)
                if not snapshot and (source.parent/'accounted').exists():
                    require(live, 'The launcher needs its original RPC accounting')
                known = lineage(dst, stage / 'journal')
                require(known, 'No recoverable Contracts database')
                if snapshot:
                    old = attestation(payload)
                    require(not old or live and live[0] == old[0] and live[1] >= old[1],
                            'Accounting predates the backup')
                    saved = lineage(source, payload / 'journal')
                    require(all(known[p][0] == row[0] and known[p][1] >= row[1] for p, row in saved.items()),
                            'The replacement journal predates the snapshot')
                if live:
                    publish(stage / 'accounting/initialized', {'initialized': True})
                for db in dst.rglob('contracts.sqlite'):
                    with contextlib.closing(sqlite3.connect(db)) as conn:
                        conn.execute('INSERT OR IGNORE INTO evm_restore(id) VALUES(1)')
                        conn.commit()
                    check_db(db)
            for path, hashes in observed.items():
                current = inventory(path)
                def stable(values):
                    return {name: h for name, h in values.items() if not name.endswith('-shm')}
                require(stable(hashes) == stable(current), 'Source changed during capture')
            sync_tree(stage)
            components = {uid: inventory(home)}
            if self.profile == 'contracts':
                components.update({name: inventory(stage / name) for name in ('journal', 'accounting', 'guard')})
            incoming = self.state / ('import-' + uid)
            private(incoming)
            for name in components:
                os.rename(stage / name, incoming / name)
            sync(incoming)
        stamp = snapshot or hashlib.sha256(json.dumps([self.profile, components], sort_keys=True).encode()).hexdigest()
        result = dict(profile=self.profile, store=str(self.store), vault=str(self.vault), current=sha,
                      previous=None, generation=uid, backup=snapshot)
        if self.profile == 'pt':
            result['pt_review'] = stamp
        else:
            result['disaster_review'] = stamp
        publish(self.state / 'bootstrap.json', dict(active=result, hashes=components))
        return self.finish_import()

    def finish_import(self):
        marker = self.state / 'bootstrap.json'
        record = json.loads(marker.read_text())
        result, hashes = record['active'], record['hashes']
        uid = result['generation']
        require(result['profile'] == self.profile and result['store'] == str(self.store)
                and result['vault'] == str(self.vault) and re.fullmatch('[a-f0-9]{32}', uid),
                'Unexpected import identity')
        self.verify(result['current'])
        names = {uid} | ({'journal','accounting','guard'} if self.profile == 'contracts' else set())
        require(set(hashes) == names, 'Unexpected import layout')
        incoming = self.state / ('import-' + uid)
        require(not incoming.is_symlink(), 'Invalid import path')
        for name in sorted(names):
            src = incoming / name
            dst = (self.generations if name == uid else self.state) / name
            require(src.exists() != dst.exists(), 'Ambiguous import component')
            require(inventory(src if src.exists() else dst) == hashes[name], 'Import interrupted or corrupted')
            if src.exists():
                os.rename(src, dst)
                sync(dst.parent)
                sync(incoming)
        if self.control.exists():
            require(self.active() == result, 'Deployment changed during import')
        else:
            publish(self.control, result)
        marker.unlink()
        sync(self.state)
        return result

    def reconcile(self, key, floors):
        """Record operator reconciliation. Starting the relay is always a separate decision."""
        a = self.active()
        require(self.profile == 'contracts' and a.get('disaster_review') == identity(key),
                'Unexpected review identifier')
        require(isinstance(floors, dict), 'Expected per-provider usage')
        if attestation(self.state):
            with reader(self.state / 'accounting/rpc-accounts.sqlite') as db:
                policy = json.loads(db.execute('SELECT policy FROM rpc_policy WHERE id=1').fetchone()[0])
            require(set(floors) == set(policy), 'Every RPC provider needs verified usage floors')
            for usage in floors.values():
                require(isinstance(usage, dict) and set(usage) == {'day_cu', 'month_cu'}
                        and all(type(n) is int and n >= 0 for n in usage.values())
                        and usage['day_cu'] <= usage['month_cu'], 'Invalid usage floors')
        else:
            require(not floors and not (self.state/'accounting/initialized').exists(), 'Lost RPC ledger')
        a['reconciled_floors'] = floors
        a['reconciled_on'] = datetime.now(timezone.utc).date().isoformat()
        del a['disaster_review']
        publish(self.control, a)
        return a

    def backup(self):
        a = self.active()
        private(self.vault)
        with tempfile.TemporaryDirectory(dir=self.vault) as tmp:
            stage = Path(tmp) / 'snapshot'
            private(stage)
            payload = private(stage / 'payload')
            clone(self.primary(a), payload / 'primary')
            if self.profile == 'contracts':
                for name in ('journal', 'accounting', 'guard'):
                    clone(self.state / name, payload / name)
                lineage(payload / 'primary', payload / 'journal')
                attestation(payload)
            meta = dict(schema=1, profile=self.profile, release=a['current'],
                        generation=a['generation'], files=inventory(payload))
            publish(stage / 'snapshot.json', meta)
            key = checksum(stage / 'snapshot.json')
            dest = self.vault / key
            if not dest.exists():
                sync_tree(stage)
                os.rename(stage, dest)
                sync(self.vault)
            self.snapshot(key)
            return key

    def snapshot(self, key):
        folder = self.vault / identity(key)
        manifest, payload = folder / 'snapshot.json', folder / 'payload'
        require(folder.resolve() == folder and not manifest.is_symlink() and payload.is_dir()
                and not payload.is_symlink() and checksum(manifest) == key, 'Snapshot digest mismatch')
        meta = json.loads(manifest.read_text())
        require(meta['schema'] == 1 and meta['profile'] == self.profile
                and inventory(payload) == meta['files'], 'Snapshot integrity or service mismatch')
        require((payload / 'primary').is_dir(), 'Missing primary snapshot')
        return payload

    def restore(self, key):
        a = self.active()
        payload = self.snapshot(key)
        src = payload / 'primary'
        current = self.primary(a)
        if self.profile == 'contracts':
            prior = attestation(payload)
            live = attestation(self.state)
            require(not prior or (live and live[0] == prior[0] and live[1] >= prior[1]),
                    'Retain the latest RPC accounting and guard')
            saved = lineage(src, payload / 'journal')
            latest = lineage(src, self.state / 'journal')
            require(saved and all(latest[p][0] == info[0] and latest[p][1] >= info[1]
                                  for p, info in saved.items()), 'Missing or stale transaction journal')
            observed = lineage(current, self.state / 'journal')
            require(not observed or set(saved) == set(observed), 'Cannot drop a project during restore')
            for name in set(p.name for p in src.glob('.dcn-wallets-*')) | set(p.name for p in current.glob('.dcn-wallets-*')):
                if (current / name).exists():
                    require(checksum(current / name) == checksum(src / name), 'Project assignment differs')
        # A previous generation is retained even when the original database is unreadable.
        uid = uuid.uuid4().hex
        home = private(self.generations / uid)
        dst = home / current.name
        clone(src, dst)
        if self.profile == 'contracts':
            # A project budget is monotonic across full and partial restores.
            for old in set(current.rglob('rpc-budget.sqlite')) | {
                    current / p.relative_to(src) for p in src.rglob('rpc-budget.sqlite')}:
                require(old.is_file(), 'Current project budget is required')
                candidate = dst / old.relative_to(current)
                require(candidate.parent.is_dir(), 'Missing project for live quota')
                with reader(old) as db, contextlib.closing(sqlite3.connect(candidate)) as copy:
                    db.backup(copy)
                candidate.chmod(0o600)
                check_db(candidate)
            for path in dst.rglob('contracts.sqlite'):
                with contextlib.closing(sqlite3.connect(path)) as db:
                    db.execute('INSERT OR IGNORE INTO evm_restore(id) VALUES(1)')
                    db.commit()
                check_db(path)
        else:
            # PT must reconcile the retained chain state before accepting writes.
            a['pt_review'] = key
        sync_tree(home)
        sync(self.generations)
        a.update(generation=uid, restored_from=key, retained_generation=a['generation'])
        publish(self.control, a)
        return a

    def approve_pt(self, key):
        a = self.active()
        require(self.profile == 'pt' and a.get('pt_review') == identity(key),
                'Review the restored PT snapshot first')
        del a['pt_review']
        publish(self.control, a)
        return a

    def run(self, fd, args):
        require(not (self.state / 'bootstrap.json').exists(), 'Finish interrupted import first')
        if (self.state / 'maintenance.json').exists():
            # Only a live rollout may start the candidate or its fallback. A crash
            # leaves the marker behind but releases the advisory lock.
            lock = os.open(self.state / 'maintenance.lock', os.O_RDONLY | os.O_NOFOLLOW)
            try:
                try:
                    fcntl.flock(lock, fcntl.LOCK_SH | fcntl.LOCK_NB)
                except BlockingIOError:
                    pass
                else:
                    raise ValueError('Interrupted maintenance. Run resume before starting')
            finally:
                os.close(lock)
        a = self.active()
        require(not a.get('disaster_review'), 'Confirm the latest journal, wallet history and quotas first')
        require(not a.get('pt_review'), 'Restored PT awaiting chain and nonce reconciliation')
        package = self.verify(a['current'])
        working = self.generation(a)
        primary = self.primary(a)
        require(isinstance(args, list) and all(isinstance(s, str) for s in args),
                'DCN_SERVER_ARGS must be a JSON array of strings')
        env = dict(os.environ, DCN_SERVICE_MODE=self.profile)
        env.pop('DCN_READER_PORT', None)
        env.pop('DCN_PT_STANDBY', None)
        env.pop('DCN_DEMAND_HANDOFF', None)
        if self.profile == 'contracts' and env.get('DCN_CONTRACTS_ON_DEMAND') == '1':
            env['DCN_DEMAND_HANDOFF'] = str(working / 'demand-handoff.json')
        env.pop('DCN_PT_BOOTSTRAP_SHA256', None)
        env.pop('DCN_PT_CACHE_DIR', None)
        env.pop('DCN_PT_INPUT_ID', None)
        if self.profile == 'pt':
            env.pop('DCN_TEAM_DB', None)
            digest = pack.pt_bootstrap_digest(package, a['current'])
            if digest:
                env['DCN_PT_BOOTSTRAP_SHA256'] = digest
                try:
                    env.update(local_pt_cache(self.state, package, a['current']))
                except (ValueError, OSError):
                    print('Local PT cache unavailable. Recompiling from source.', file=sys.stderr)
        if self.profile == 'contracts':
            env.setdefault('DCN_RELAY', 'off')
            env.update(DCN_CONTRACTS_DIR=str(primary), DCN_JOURNAL_DIR=str(self.state / 'journal'))
            if 'DCN_RPC_ACCOUNTS' in env:
                config = json.loads(env['DCN_RPC_ACCOUNTS'])
                ledger = self.state / 'accounting/rpc-accounts.sqlite'
                guard = self.state / 'guard/accounting.pin'
                require(Path(config.get('path', str(ledger))) == ledger and
                        Path(config.get('guard_path', str(guard))) == guard,
                        'Account files must be in the managed accounting and guard directories')
                config.update(path=str(ledger), guard_path=str(guard))
                # Initialize only an explicitly new installation, never a recovered account.
                marker = self.state / 'accounting/initialized'
                if marker.exists():
                    require(attestation(self.state), 'Lost accounting files')
                    config['initialize'] = False
                elif config.get('initialize'):
                    publish(marker, {'initialized': True})
                else:
                    require(attestation(self.state), 'Initialize new RPC accounts explicitly')
                    publish(marker, {'initialized': True})
                day = datetime.now(timezone.utc).date().isoformat()
                observed = a.get('reconciled_on', '')
                if observed[:7] == day[:7]:
                    for name, usage in a.get('reconciled_floors', {}).items():
                        current = config.setdefault('floors', {}).setdefault(name, {})
                        for k in ('day_cu', 'month_cu'):
                            if k == 'month_cu' or observed == day:
                                current[k] = max(current.get(k, 0), usage[k])
                env['DCN_RPC_ACCOUNTS'] = json.dumps(config)
            elif (self.state / 'accounting/initialized').exists():
                raise ValueError('Missing account policy')
        os.chdir(working)
        # Keep the lease through exec, including service-manager restarts.
        os.set_inheritable(fd, True)
        binary = str(package / 'bin/DecentralisedArtServer')
        os.execve(binary, [binary, *args], env)


def cli():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('root', 'state', 'vault'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--profile', required=True, choices=('pt', 'contracts'))
    actions = parser.add_subparsers(dest='command', required=True)
    stage = actions.add_parser('install')
    stage.add_argument('source', type=Path)
    stage.add_argument('sha256')
    for name in ('activate', 'restore', 'verify-snapshot', 'approve-pt', 'verify'):
        actions.add_parser(name).add_argument('sha256')
    for name in ('backup', 'rollback', 'status', 'run', 'finish-import'):
        actions.add_parser(name)
    for action in ('migrate', 'recover'):
        new = actions.add_parser(action)
        new.add_argument('sha256')
        if action == 'recover':
            new.add_argument('snapshot')
        else:
            new.add_argument('source', type=Path)
        for directory in ('journal', 'accounting', 'guard'):
            new.add_argument('--' + directory, type=Path)
        new.add_argument('--offline', action='store_true', required=True)
    reconcile = actions.add_parser('reconcile')
    reconcile.add_argument('sha256')
    reconcile.add_argument('--usage', type=Path, required=True)
    reconcile.add_argument('--reviewed-journal-and-wallets', action='store_true', required=True)
    args = parser.parse_args()
    manager = Manager(args.root, args.state, args.vault, args.profile)
    cmd = args.command
    if cmd == 'install':
        return manager.install(args.source, args.sha256)
    if cmd == 'verify':
        return str(manager.verify(args.sha256))
    if cmd == 'verify-snapshot':
        return str(manager.snapshot(args.sha256))
    if cmd == 'status':
        return manager.active()
    with manager.lock() as fd:
        if cmd in ('migrate', 'recover'):
            return manager.bootstrap(args.sha256, getattr(args, 'source', None), getattr(args, 'snapshot', None),
                                     args.journal, args.accounting, args.guard)
        if cmd == 'reconcile':
            return manager.reconcile(args.sha256, json.loads(args.usage.read_text()))
        if cmd == 'finish-import':
            return manager.finish_import()
        require(not (manager.state / 'bootstrap.json').exists(), 'Finish interrupted import first')
        if cmd == 'run':
            manager.run(fd, json.loads(os.environ['DCN_SERVER_ARGS']))
        if cmd == 'activate':
            return manager.switch(args.sha256)
        if cmd == 'rollback':
            return manager.switch()
        if cmd == 'restore':
            return manager.restore(args.sha256)
        if cmd == 'approve-pt':
            return manager.approve_pt(args.sha256)
        if cmd == 'backup':
            return manager.backup()


if __name__ == '__main__':
    try:
        print(json.dumps(cli(), sort_keys=True))
    except (ValueError, KeyError, TypeError, OSError, sqlite3.Error) as e:
        sys.exit('Release operation stopped: ' + str(e))
