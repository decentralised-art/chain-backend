#!/usr/bin/env python3
"""Drain, snapshot, switch and probe one locally managed systemd unit."""
import argparse
import contextlib
import fcntl
import http.client
import json
import os
from pathlib import Path
import subprocess
import sys
import time

from operations import Manager, publish, require, sync


class Unit:
    def __init__(self, profile):
        self.profile = profile
        self.unit = 'dcn@' + profile + '.service'
        self.port = int(os.environ['DCN_PROBE_PORT'])
        require(1024 <= self.port <= 65535, 'Invalid service port')
        self.headers = {}
        if profile == 'contracts':
            self.chain = int(os.environ['DCN_EXPECT_CHAIN'])
            self.headers = {'X-DCN-Project': os.environ['DCN_PROBE_PROJECT'],
                            'X-DCN-Contracts-Key': os.environ['DCN_PROBE_KEY']}

    def control(self, action):
        # After stop, systemd may have collected the inactive unit. In that case
        # reset-failed returns nonzero and the start counter is already gone.
        # Always attempt the verified fallback. Its start and probes remain mandatory.
        subprocess.run(['systemctl', '--user', action, self.unit], check=action != 'reset-failed', timeout=150)

    def start(self):
        self.control('start')
        self.wait_ready(self.port, starting=True)
        self.control('is-active')

    def metrics(self):
        conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=3)
        try:
            conn.request('GET', '/chain/contracts/metrics', headers=self.headers)
            response = conn.getresponse()
            require(response.status == 200, 'Cannot check demand queue')
            return json.loads(response.read(2*1024*1024))
        finally:
            conn.close()

    def wait_ready(self, port, timeout=120, standby=False, starting=False):
        deadline = time.monotonic() + timeout
        successes = 0
        check_at = time.monotonic() + 1
        while time.monotonic() < deadline:
            conn = http.client.HTTPConnection('127.0.0.1', port, timeout=3)
            try:
                pt = self.profile == 'pt'
                path = '/chain/version' if pt else '/chain/contracts/health'
                conn.request('GET', path, headers=self.headers)
                response = conn.getresponse()
                obj = json.loads(response.read(65536))
                ok = response.status == 200 and isinstance(obj, dict) and (
                    bool(obj.get('version')) if pt else obj.get('status') == 'ok' and obj.get('chain_id') == self.chain)
                successes = successes + 1 if ok else 0
                if successes >= 3:
                    return
            except (OSError, ValueError, http.client.HTTPException):
                successes = 0
            finally:
                conn.close()
            # Type=exec completed. An inactive process or a restart loop must not
            # consume the entire startup window and the unit's systemd start budget.
            if starting and time.monotonic() >= check_at:
                self.control('is-active')
                check_at = time.monotonic() + 1
            time.sleep(.12 if standby else .25)
        raise RuntimeError('Service did not pass the local startup probes')

    def stop(self):
        self.control('stop')


@contextlib.contextmanager
def maintenance(manager):
    fd = os.open(manager.state / 'maintenance.lock', os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield
    finally:
        os.close(fd)


def restore_pointer(manager, record):
    prior = record['prior']
    current = manager.active()
    require(prior['profile'] == manager.profile and current['generation'] == prior['generation']
            and current['store'] == prior['store'] and current['vault'] == prior['vault'],
            'Deployment changed during maintenance')
    manager.verify(prior['current'])
    if current != prior:
        require(current['current'] == record['target'] and current['previous'] == prior['current']
                and record.get('schema') == manager.schema(current),
                'Unexpected release or incompatible schema. Reconcile before rollback')
        publish(manager.control, prior)
    return prior


def cycle(manager, unit, action, sha=None):
    """Use only the original runtime pointer on failure. Never rewind business data."""
    marker = manager.state / 'maintenance.json'
    with maintenance(manager):
        before = manager.active()
        if action == 'resume':
            record = json.loads(marker.read_text())
            require(record['profile'] == manager.profile and before['generation'] == record['generation'],
                    'Unexpected generation. Review interrupted recovery manually')
            target = record['prior']['current']
        else:
            require(not marker.exists(), 'Interrupted action. Review the marker and use resume')
            target = {'backup': before['current'], 'rollback': before['previous'], 'upgrade': sha}[action]
        manager.verify(target)
        gateway = None
        if isinstance(unit, Unit):
            config = Path.home() / '.config/dcn' / ('gateway-' + manager.profile + '.json')
            sock = Path(os.environ.get('XDG_RUNTIME_DIR', '/run/user/' + str(os.getuid()))) / (
                'dcn-' + manager.profile) / 'admin.sock'
            if config.exists() or config.is_symlink() or sock.is_socket():
                from gateway import Gateway
                gateway = Gateway(unit)
        if action != 'resume':
            manager.verify(before['current'])
            record = dict(prior=before, profile=manager.profile, generation=before['generation'], target=target)
            publish(marker, record)
        if gateway and action == 'resume':
            gateway.resume()
        elif gateway:
            try:
                gateway.prepare()
            except BaseException:
                # The primary has never been stopped. Return traffic before aborting.
                gateway.release()
                marker.unlink()
                sync(manager.state)
                raise
        unit.stop()
        try:
            with manager.lock():
                require(manager.active() == before, 'Service changed while stopping')
                if action == 'backup':
                    result = {'snapshot': manager.backup()}
                elif action == 'resume':
                    result = restore_pointer(manager, record)
                else:
                    record['schema'] = manager.schema(before)
                    publish(marker, record)
                    result = manager.switch(target)
            if action == 'resume' and isinstance(unit, Unit):
                unit.control('reset-failed')
            unit.start()
        except BaseException:
            unit.stop()
            if action != 'resume':
                with manager.lock():
                    restore_pointer(manager, record)
                if isinstance(unit, Unit):
                    unit.control('reset-failed')
                unit.start()
                if gateway:
                    gateway.release()
                marker.unlink()
                sync(manager.state)
            raise
        if gateway:
            gateway.release()
        marker.unlink()
        sync(manager.state)
        return result


def cli():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('profile', choices=('pt', 'contracts'))
    parser.add_argument('action', choices=('backup', 'upgrade', 'rollback', 'resume'))
    parser.add_argument('sha256', nargs='?')
    args = parser.parse_args()
    require(bool(args.sha256) == (args.action == 'upgrade'), 'Specify a digest only for upgrade')
    root = Path.home() / '.local/share/dcn'
    manager = Manager(root / 'releases', root / args.profile,
                      Path.home() / '.local/backups/dcn' / args.profile, args.profile)
    print(json.dumps(cycle(manager, Unit(args.profile), args.action, args.sha256)))


if __name__ == '__main__':
    try:
        cli()
    except (ValueError, KeyError, OSError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit('Maintenance failed: ' + str(error))
