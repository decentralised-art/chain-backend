"""One stable loopback listener per managed service, with a private runtime socket."""
import csv
import json
import os
from pathlib import Path
import shutil
import socket
import sqlite3
import subprocess
import sys
import time

import pack
from operations import Manager, private, require


def config_path(profile):
    return Path.home() / '.config/dcn' / ('gateway-' + profile + '.json')


def settings(profile):
    path = config_path(profile)
    require(path.is_file() and not path.is_symlink(), 'Missing gateway configuration')
    data = json.loads(path.read_text())
    require(set(data) == {'public', 'primary', 'reader'} and
            all(type(n) is int and 1024 <= n <= 65535 for n in data.values()) and
            len(set(data.values())) == 3, 'Expected three distinct unprivileged ports')
    return data


def runtime(profile):
    return private(Path(os.environ['XDG_RUNTIME_DIR']) / ('dcn-' + profile))


def configuration(profile, ports):
    streams = ''
    if profile == 'contracts':
        # Only durable demand results and their local graph have no RPC side effects.
        rules = """
    acl local_health path -m str /chain/contracts/health
    http-request set-var(txn.safe) int(1) if METH_GET local_health
    acl demand path -m str /chain/contracts/demand
    acl graph path_beg /chain/contracts/dependencies/ /chain/contracts/observations/
    acl local_scope url_param(scope) -m str demand
    acl height url_param(height) -m found
    acl height url_param(from_block) -m found
    acl job url_param(job_id) -m found
    http-request set-var(txn.safe) int(1) if METH_GET demand height !job
    http-request set-var(txn.safe) int(1) if METH_GET graph local_scope"""
    else:
        rules = """
    acl sse path -m str /chain/feed/stream /feed/stream
    http-request set-var(txn.destination) str(streams) if METH_GET sse
    acl registry_get path -m str /chain/version /chain/formats
    acl entry_get path_beg /chain/connector/ /chain/transformation/ /chain/format/
    http-request set-var(txn.safe) int(1) if METH_GET registry_get
    http-request set-var(txn.safe) int(1) if METH_GET entry_get"""
        streams = """
backend streams
    server relay unix@pt-stream.sock maxconn 128
"""
    return f"""global
    maxconn 1024
    nbthread 1
    stats socket unix@admin.sock level admin mode 600
    lua-load handoff.lua
    tune.lua.session-timeout 165s

defaults
    mode http
    option http-server-close
    http-reuse never
    retries 0
    timeout connect 3s
    timeout http-request 12s
    timeout client 180s
    timeout server 180s
    timeout http-keep-alive 5s
    timeout queue 10s

frontend incoming
    bind 127.0.0.1:{ports['public']}
{rules}
    http-request lua.dcn-route unless {{ var(txn.destination) -m found }}
    http-request deny deny_status 503 unless {{ var(txn.destination) -m found }}
    use_backend %[var(txn.destination)]

backend writer
    server primary 127.0.0.1:{ports['primary']}

backend reads
    server primary 127.0.0.1:{ports['primary']}

backend standby
    http-response set-header X-DCN-Reader 1
    server reader 127.0.0.1:{ports['reader']}
{streams}"""


def stream_parameters(head):
    """Only numeric PT feed cursors pass the relay. Do not copy any inbound headers upstream."""
    from urllib.parse import parse_qsl
    request, *headers = head.decode('latin-1').split('\r\n')
    method, target, version = request.split()
    path, _, query = target.partition('?')
    require(method == 'GET' and path in ('/feed/stream', '/chain/feed/stream')
            and version in ('HTTP/1.0', 'HTTP/1.1'), 'Expected PT feed')
    params = parse_qsl(query, strict_parsing=True, keep_blank_values=True, max_num_fields=2)
    require(len(params) == len(dict(params)) and all(key in ('since_seq', 'limit') for key, _ in params),
            'Invalid PT feed query')

    def number(value):
        require(0 < len(value) <= 19 and value.isascii() and value.isdecimal()
                and int(value) <= 2**63 - 1, 'Expected a nonnegative sequence')
        return int(value)

    args = dict(params)
    cursor = number(args.get('since_seq', '0'))
    limit = number(args.get('limit', '200'))
    require(1 <= limit <= 2048, 'Invalid PT stream limit')
    last = []
    for line in headers:
        key, _, value = line.partition(':')
        if key.lower() == 'last-event-id':
            last.append(number(value.strip()))
        require(key.lower() != 'transfer-encoding' and
                (key.lower() != 'content-length' or value.strip() == '0'), 'Unexpected stream payload')
    require(len(last) <= 1, 'Ambiguous event cursor')
    return max(cursor, *last) if last else cursor, limit


async def write_frame(client, frame):
    import asyncio
    try:
        client.write(frame)
        await asyncio.wait_for(client.drain(), 5)
    except (OSError, asyncio.TimeoutError):
        # A partial downstream write cannot safely be retried in this response.
        client.close()
        raise


async def relay_feed(reader, client, port, marker):
    """Keep the downstream HTTP response open across restarts of the PT service."""
    import asyncio
    try:
        try:
            head = await asyncio.wait_for(reader.readuntil(b'\r\n\r\n'), 8)
            cursor, limit = stream_parameters(head)
        except (ValueError, asyncio.LimitOverrunError):
            error = b'{"message":"Invalid PT stream request"}'
            await write_frame(client, b'HTTP/1.1 400 Bad Request\r\nAccess-Control-Allow-Origin: *\r\n'
                              b'Content-Type: application/json\r\nConnection: close\r\nContent-Length: '
                              + str(len(error)).encode() + b'\r\n\r\n' + error)
            return
        await write_frame(client, b'HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n'
                          b'Access-Control-Allow-Origin: *\r\nCache-Control: no-cache\r\n'
                          b'Connection: close\r\nX-Accel-Buffering: no\r\n\r\n')
        deadline = time.monotonic() + 180
        while not client.is_closing() and time.monotonic() < deadline:
            # The marker is held from before the traffic freeze until the new primary
            # or its fallback passes its probes. Never stream an unverified candidate.
            if not marker.exists():
                upstream = None
                try:
                    source, upstream = await asyncio.wait_for(
                        asyncio.open_connection('127.0.0.1', port, limit=1024 * 1024), 2)
                    upstream.write((f'GET /chain/feed/stream?since_seq={cursor}&limit={limit} HTTP/1.1\r\n'
                                    'Host: 127.0.0.1\r\nAccept: text/event-stream\r\n\r\n').encode())
                    response = await asyncio.wait_for(source.readuntil(b'\r\n\r\n'), 4)
                    if not (response.startswith(b'HTTP/1.1 200 ') and
                            b'\r\ncontent-type: text/event-stream' in response.lower()):
                        raise ConnectionError('PT stream unavailable')
                    while not marker.exists():
                        frame = await asyncio.wait_for(source.readuntil(b'\n\n'), 5)
                        if marker.exists():
                            break
                        # C++ emits exactly one id on each delta. A dropped partial
                        # frame is refetched, never forwarded to the browser.
                        if frame.startswith(b'id: '):
                            value = frame[4:frame.index(b'\n')]
                            require(value.isdigit() and len(value) <= 19, 'Invalid PT frame')
                            seq = int(value)
                            if seq <= cursor:
                                continue
                            await write_frame(client, frame)
                            cursor = seq
                        else:
                            require(frame.startswith((b':', b'event: stream_meta\n')), 'Invalid PT metadata')
                            await write_frame(client, frame)
                        deadline = time.monotonic() + 180
                except (OSError, asyncio.TimeoutError, asyncio.IncompleteReadError):
                    if client.is_closing():
                        return
                finally:
                    if upstream is not None:
                        upstream.close()
            await write_frame(client, b': dcn-resuming\n\n')
            await asyncio.sleep(.5)
    except (OSError, asyncio.TimeoutError, asyncio.IncompleteReadError, asyncio.LimitOverrunError, ValueError):
        return
    finally:
        client.close()


async def serve_pt(exe, port, marker):
    # The HTTP listener and the private SSE relay have one systemd lifetime.
    import asyncio
    import signal
    path = Path('pt-stream.sock')
    if path.is_socket():
        path.unlink()

    async def connected(reader, writer):
        await relay_feed(reader, writer, port, marker)

    server = await asyncio.start_unix_server(connected, path=str(path), limit=32768)
    async with server:
        proxy = await asyncio.create_subprocess_exec(exe, '-db', '-f', 'gateway.cfg')
        loop = asyncio.get_running_loop()
        loop.add_signal_handler(signal.SIGTERM, lambda: proxy.terminate() if proxy.returncode is None else None)
        try:
            code = await proxy.wait()
            if code:
                raise SystemExit(1)
        finally:
            loop.remove_signal_handler(signal.SIGTERM)
            if proxy.returncode is None:
                proxy.terminate()
                await proxy.wait()


def serve(profile):
    ports = settings(profile)
    folder = runtime(profile)
    os.chdir(folder)
    shutil.copyfile(Path(__file__).with_name('handoff.lua'), 'handoff.lua')
    Path('gateway.cfg').write_text(configuration(profile, ports))
    # Restarting HAProxy while a switch is incomplete must not expose a candidate.
    marker = Path.home() / '.local/share/dcn' / profile / 'maintenance.json'
    Path('route.map').write_text('route ' + ('closed' if marker.exists() else 'open') + '\n')
    exe = shutil.which('haproxy')
    require(exe and os.path.isabs(exe), 'HAProxy with Lua is required')
    if profile == 'pt':
        import asyncio
        return asyncio.run(serve_pt(exe, ports['primary'], marker))
    os.execv(exe, [exe, '-db', '-f', 'gateway.cfg'])


def registry_copy(source, destination):
    require(source.is_file() and not source.is_symlink(), 'Unavailable PT registry')
    import contextlib
    # SQLite's online backup includes committed WAL pages while the writer is running.
    deadline = time.monotonic() + 10

    def progress(*_):
        require(time.monotonic() < deadline, 'Online copy took too long')

    with contextlib.closing(sqlite3.connect(source.as_uri() + '?mode=ro', uri=True, timeout=1)) as db, \
            contextlib.closing(sqlite3.connect(destination)) as dst:
        db.execute('PRAGMA trusted_schema=OFF')
        db.backup(dst, pages=512, progress=progress)
        require(dst.execute('PRAGMA quick_check').fetchall() == [('ok',)], 'Bad registry snapshot')


def reader(profile):
    ports = settings(profile)
    root = Path.home() / '.local/share/dcn'
    manager = Manager(root / 'releases', root / profile, Path.home() / '.local/backups/dcn' / profile, profile)
    current = manager.active()
    require(not current.get('pt_review') and not current.get('disaster_review'), 'Recovery review required')
    package = manager.verify(current['current'])
    args = json.loads(os.environ['DCN_SERVER_ARGS'])
    require(isinstance(args, list) and all(type(arg) is str for arg in args) and
            args.count('--port') == 1 and args.index('--port')+1 < len(args) and
            int(args[args.index('--port')+1]) == ports['primary'], 'Primary port mismatch')
    require('--registry-db' not in args and args.count('--events-chain-id') <= 1 and
            ('--events-chain-id' not in args or args.index('--events-chain-id')+1 < len(args)), 'Invalid reader arguments')
    chain = args[args.index('--events-chain-id')+1] if '--events-chain-id' in args else '1'
    # systemd creates a fresh private working directory for this disposable reader.
    env = dict(PATH='/usr/bin:/bin', LANG='C.UTF-8', HOME=os.getcwd(), DCN_SERVICE_MODE=profile)
    if profile == 'contracts':
        require(os.environ.get('DCN_CONTRACTS_ON_DEMAND') == '1', 'A pinned demand profile is required')
        for key in ('DCN_PROJECT', 'DCN_PROJECTS', 'DCN_TRACE_PROFILE', 'DCN_CONTRACTS_CHAIN_ID',
                    'DCN_CONTRACTS_CONFIRMATIONS', 'DCN_CONTRACTS_INDEX_FROM', 'DCN_RPM', 'DCN_UNITS',
                    'DCN_TEAM_DB', 'DCN_CACHE_READ_LIMIT', 'DCN_CACHE_QUEUE_MS', 'DCN_CONTRACTS_TRACE_ADDRESSES'):
            if key in os.environ:
                env[key] = os.environ[key]
        for project in json.loads(env['DCN_PROJECTS'])['projects']:
            if project['project'] != env.get('DCN_PROJECT', 'local'):
                continue
            for grant in project['access']:
                name = grant['secret']
                require(name.startswith('DCN_KEY_'), 'Invalid access reference')
                env[name] = os.environ[name]
        env.update(DCN_RECOVERY_READ_ONLY='1', DCN_RELAY='off', DCN_CONTRACTS_ON_DEMAND='1',
                   DCN_CONTRACTS_RPC='http://127.0.0.1:1', DCN_REFERENCE_RPC='http://127.0.0.1:2',
                   DCN_CONTRACTS_DIR=str(manager.primary(current)), DCN_JOURNAL_DIR=str(manager.state / 'journal'),
                   DCN_READER_PORT=str(ports['reader']))
        port = ports['primary']
    else:
        stamp = pack.pt_bootstrap_digest(package, current['current'])
        require(stamp, 'PT continuity requires a verified bootstrap package')
        env['DCN_PT_BOOTSTRAP_SHA256'] = stamp
        env['DCN_PT_STANDBY'] = '1'
        dest = private(Path.cwd() / 'storage')
        registry_copy(manager.primary(current) / 'registry.sqlite', dest / 'registry.sqlite')
        port = ports['reader']
    exe = str(package / pack.SERVER)
    os.execve(exe, [exe, '--port', str(port), '--events-chain-id', str(chain)], env)


class Gateway:
    def __init__(self, unit):
        self.unit = unit
        self.ports = settings(unit.profile)
        require(self.ports['primary'] == unit.port, 'Probe must point to the private primary')
        self.reader = 'dcn-reader@' + unit.profile + '.service'
        self.socket = runtime(unit.profile) / 'admin.sock'

    def command(self, cmd):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(4)
            s.connect(str(self.socket))
            s.sendall((cmd + '\n').encode())
            s.shutdown(socket.SHUT_WR)
            result = s.makefile('r').read(131072)
        return result.strip()

    def route(self, state):
        require(state in ('open', 'freeze', 'reader', 'closed'), 'Invalid traffic state')
        reply = self.command('set map route.map route ' + state)
        require(not reply, 'Gateway map update failed: ' + reply[:200])
        require(any(row.split()[1:] == ['route', state] for row in
                    self.command('show map route.map').splitlines()), 'Gateway did not confirm traffic state')

    def drain(self, backend, timeout=8):
        deadline = time.monotonic() + timeout
        while True:
            rows = csv.DictReader(self.command('show stat').lstrip('# ').splitlines())
            active = next((r for r in rows if r['pxname'] == backend and r['svname'] == 'BACKEND'), None)
            require(active, 'Missing backend statistics')
            if not (int(active['scur']) or int(active['qcur'] or 0)):
                return
            require(time.monotonic() < deadline, 'Active streams or requests prevent safe handoff')
            time.sleep(.08)

    def control(self, action):
        subprocess.run(['systemctl', '--user', action, self.reader], check=True, timeout=90)

    def warm_reader(self):
        self.control('restart')
        self.unit.wait_ready(self.ports['reader'], timeout=12, standby=True)
        self.control('is-active')

    def prepare(self):
        self.unit.wait_ready(self.ports['primary'])
        # Contracts readers track the same WAL. Warm them without delaying writes.
        if self.unit.profile == 'contracts':
            self.warm_reader()
        self.route('freeze')
        self.drain('writer')
        if self.unit.profile == 'contracts':
            deadline = time.monotonic() + 8
            while self.unit.metrics()['queue']['demand']['outstanding']:
                require(time.monotonic() < deadline, 'Outstanding index jobs prevent handoff')
                time.sleep(.35)
        else:
            # PT takes a copy. Wait for writes to finish before fixing its snapshot.
            self.warm_reader()
        self.route('reader')
        self.drain('reads')

    def resume(self):
        # A recovered process cannot assume the proxy still has its previous map.
        self.route('closed')
        for backend in ('writer', 'reads', 'standby'):
            self.drain(backend)

    def release(self):
        self.route('open')
        try:
            self.drain('standby')
            self.control('stop')
        except (OSError, ValueError, subprocess.SubprocessError) as exc:
            print('Primary is serving. Inspect temporary reader:', exc, file=sys.stderr)


if __name__ == '__main__':
    os.umask(0o077)
    action, profile = sys.argv[1:]
    require(profile in ('pt', 'contracts') and action in ('serve', 'reader'), 'Bad gateway arguments')
    (serve if action == 'serve' else reader)(profile)
