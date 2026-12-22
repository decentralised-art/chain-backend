"""Exercise the local handoff on private files, with no system manager or sockets."""
import asyncio
import contextlib
import json
import os
from pathlib import Path
import sqlite3
import tempfile
import unittest
from unittest.mock import AsyncMock, Mock, call, patch

import gateway
from operations import Manager, local_pt_cache, publish
from rollout import Unit, cycle


A, B = '1' * 64, '2' * 64
PORTS = dict(public=18100, primary=18101, reader=18102)


class GatewayTest(unittest.TestCase):
    def setUp(self):
        stack = contextlib.ExitStack()
        self.addCleanup(stack.close)
        self.home = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        stack.enter_context(patch.dict(os.environ, HOME=str(self.home), XDG_RUNTIME_DIR=str(self.home / 'run'),
                                      DCN_PROBE_PORT=str(PORTS['primary']), DCN_EXPECT_CHAIN='1',
                                      DCN_PROBE_PROJECT='qa', DCN_PROBE_KEY='local-test-only',
                                      DCN_SERVER_ARGS=json.dumps(['--port', str(PORTS['primary'])]), clear=True))
        self.system = stack.enter_context(patch('gateway.subprocess.run', side_effect=AssertionError('systemctl')))
        self.http = stack.enter_context(patch('rollout.http.client.HTTPConnection'))
        self.execute = stack.enter_context(patch('gateway.os.execve'))
        stack.enter_context(patch('gateway.time.sleep'))
        self.path = gateway.config_path('contracts')
        self.path.parent.mkdir(parents=True, mode=0o700)
        self.path.write_text(json.dumps(PORTS))
        self.path.chmod(0o600)
        self.unit = Unit('contracts')
        self.proxy = gateway.Gateway(self.unit)

    def manager(self, profile='contracts'):
        root = self.home / '.local/share/dcn'
        manager = Manager(root / 'releases', root / profile, self.home / '.local/backups/dcn' / profile, profile)
        manager.verify = Mock(side_effect=lambda sha: manager.store / sha)
        manager.switch(A)
        return manager

    def test_require_distinct_unprivileged_integer_ports_and_regular_file(self):
        self.assertEqual(gateway.settings('contracts'), PORTS)
        for bad in (dict(PORTS, primary=PORTS['reader']), dict(PORTS, reader='1234'), dict(PORTS, extra=18104),
                    dict(PORTS, reader=True), dict(PORTS, public=1023), dict(PORTS, primary=65536), {}):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.path.write_text(json.dumps(bad))
                gateway.settings('contracts')
        self.path.unlink()
        alias = self.home / 'link-target'
        alias.write_text(json.dumps(PORTS))
        self.path.symlink_to(alias)
        with self.assertRaises(ValueError):
            gateway.settings('contracts')

    def test_probe_must_target_primary_not_public_or_reader(self):
        for key in ('public', 'reader'):
            self.unit.port = PORTS[key]
            with self.subTest(key=key), self.assertRaises(ValueError):
                gateway.Gateway(self.unit)

    def test_loopback_only_and_profile_specific_routes(self):
        for profile in ('contracts', 'pt'):
            cfg = gateway.configuration(profile, PORTS)
            self.assertIn('bind 127.0.0.1:18100', cfg)
            self.assertIn('retries 0', cfg)
            self.assertIn('127.0.0.1:18101', cfg)
            self.assertIn('127.0.0.1:18102', cfg)
            self.assertNotIn('0.0.0.0', cfg)
            self.assertIn('METH_GET', cfg)
            self.assertNotIn('METH_POST', cfg)
            self.assertNotIn('/chain/nonce', cfg)
            self.assertEqual('/chain/contracts/health' in cfg, profile == 'contracts')
            self.assertEqual('url_param(from_block)' in cfg, profile == 'contracts')
            self.assertEqual('/chain/contracts/demand' in cfg, profile == 'contracts')
            self.assertEqual('/chain/formats' in cfg, profile == 'pt')
            self.assertEqual('/chain/feed/stream' in cfg, profile == 'pt')
            self.assertEqual('unix@pt-stream.sock' in cfg, profile == 'pt')

    def test_gateway_restart_with_interrupted_maintenance_fails_closed(self):
        state = self.manager().state
        self.addCleanup(os.chdir, Path.cwd())
        with patch('gateway.shutil.which', return_value='/usr/sbin/haproxy'), patch('gateway.os.execv'):
            for route in ('open', 'closed'):
                if route == 'closed':
                    publish(state / 'maintenance.json', {'target': B})
                gateway.serve('contracts')
                self.assertEqual((self.proxy.socket.parent / 'route.map').read_text().split(), ['route', route])

    def test_require_positive_map_confirmation(self):
        self.proxy.command = Mock(side_effect=['', '0x1 route reader'])
        self.proxy.route('reader')
        self.assertEqual(self.proxy.command.call_args_list,
                         [call('set map route.map route reader'), call('show map route.map')])
        for responses in (['map missing'], ['', '0x1 route open'], ['', '']):
            with self.subTest(responses=responses), self.assertRaises(ValueError):
                self.proxy.command = Mock(side_effect=responses)
                self.proxy.route('reader')
        self.proxy.command = Mock()
        with self.assertRaises(ValueError):
            self.proxy.route('unknown')
        self.proxy.command.assert_not_called()

    def test_drain_waits_for_active_and_queued_requests_without_blocking_on_other_pool(self):
        stats = '# pxname,svname,qcur,scur\nreads,BACKEND,8,2\nwriter,primary,0,0\nwriter,BACKEND,'
        self.proxy.command = Mock(side_effect=[stats + counts for counts in ('0,2', '1,0', '0,0')])
        self.proxy.drain('writer')
        self.assertEqual(self.proxy.command.call_count, 3)
        for response in (stats + '0,1', '# pxname,svname,qcur,scur\nreads,BACKEND,0,0'):
            self.proxy.command = Mock(return_value=response)
            with self.assertRaises(ValueError):
                self.proxy.drain('writer', timeout=0)

    def test_prepare_contracts_reader_before_freezing_writes_and_drain_afterwards(self):
        log = Mock()
        self.proxy.route, self.proxy.drain, self.proxy.control = log.route, log.drain, log.control
        self.unit.wait_ready, self.unit.metrics = log.ready, log.metrics
        self.unit.metrics.side_effect = [{'queue': {'demand': {'outstanding': n}}} for n in (1, 0)]
        self.proxy.prepare()
        self.proxy.release()
        steps = [(name, args[0] if args else None) for name, args, _ in log.mock_calls]
        # A standby must answer its own health checks before it receives any traffic.
        for expected in [('ready', PORTS['primary']), ('control', 'restart'), ('ready', PORTS['reader']),
                         ('control', 'is-active'), ('route', 'freeze'), ('drain', 'writer'),
                         ('metrics', None), ('metrics', None), ('route', 'reader'), ('drain', 'reads'),
                         ('route', 'open'), ('drain', 'standby'),
                         ('control', 'stop')]:
            self.assertIn(expected, steps)
            steps = steps[steps.index(expected) + 1:]

    def test_pt_reader_takes_snapshot_only_after_drain(self):
        path = gateway.config_path('pt')
        path.write_text(json.dumps(PORTS))
        unit = Unit('pt')
        proxy = gateway.Gateway(unit)
        log = Mock()
        proxy.route, proxy.drain, proxy.control = log.route, log.drain, log.control
        unit.wait_ready = log.ready
        proxy.prepare()
        self.assertEqual(log.mock_calls, [
            call.ready(PORTS['primary']), call.route('freeze'), call.drain('writer'), call.control('restart'),
            call.ready(PORTS['reader'], timeout=12, standby=True), call.control('is-active'),
            call.route('reader'), call.drain('reads')])

    def test_replay_cache_requires_verified_manifest_and_private_key(self):
        package = self.home / 'build'
        package.mkdir()
        state = self.manager('pt').state

        def setup(binary=A, solc=A, lib=A):
            files = [dict(path=key, sha256=value) for key, value in [
                ('bin/dcn', binary), ('bin/solc-static-linux', solc), ('pt/contracts/T.sol', lib)]]
            manifest = package / 'manifest.json'
            manifest.write_bytes(gateway.pack.canonical(dict(files=files)))
            return local_pt_cache(state, package, gateway.pack.digest(manifest))

        cache = setup()
        key = Path(cache['DCN_PT_CACHE_DIR']) / 'key'
        first = key.read_bytes()
        self.assertEqual(len(first), 32)
        self.assertEqual(key.stat().st_mode & 0o777, 0o600)
        self.assertEqual(cache, setup(binary=B))
        self.assertNotEqual(cache, setup(solc=B))
        self.assertNotEqual(cache, setup(lib=B))
        self.assertEqual(key.read_bytes(), first)
        with self.assertRaises(ValueError):
            local_pt_cache(state, package, B)
        key.chmod(0o644)
        with self.assertRaises(ValueError):
            setup()
        target = self.home / 'target'
        key.rename(target)
        target.chmod(0o600)
        key.symlink_to(target)
        with self.assertRaises(ValueError):
            setup()

    def test_running_jobs_prevent_switch(self):
        self.unit.wait_ready = Mock()
        self.unit.metrics = Mock(return_value={'queue': {'demand': {'outstanding': 2}}})
        self.proxy.route, self.proxy.drain, self.proxy.control = Mock(), Mock(), Mock()
        with patch('gateway.time.monotonic', side_effect=[0, 1000]), self.assertRaises(ValueError):
            self.proxy.prepare()
        self.proxy.route.assert_called_once_with('freeze')
        self.proxy.control.assert_has_calls([call('restart'), call('is-active')])

    def test_health_requires_three_consecutive_matching_responses_and_cleans_up(self):
        conn = self.http.return_value
        response = conn.getresponse.return_value
        response.status = 200
        healthy = b'{"chain_id":1,"status":"ok"}'
        response.read.side_effect = [healthy, healthy, b'{"status":"ok","chain_id":2}', healthy,
                                     b'invalid json', healthy, OSError(), healthy, healthy, healthy]
        self.unit.wait_ready(PORTS['reader'], standby=True)
        self.assertEqual(conn.close.call_count, 10)
        self.http.assert_called_with('127.0.0.1', PORTS['reader'], timeout=3)
        conn.request.assert_called_with('GET', '/chain/contracts/health', headers=self.unit.headers)
        self.assertEqual(self.unit.headers['X-DCN-Project'], 'qa')
        self.assertEqual(self.unit.headers['X-DCN-Contracts-Key'], 'local-test-only')
        with self.assertRaises(RuntimeError):
            self.unit.wait_ready(PORTS['reader'], timeout=0)

    def test_pt_probe_and_contracts_metrics_are_separate(self):
        conn = self.http.return_value
        response = conn.getresponse.return_value
        response.status = 200
        response.read.return_value = b'{"version":"example"}'
        Unit('pt').wait_ready(PORTS['primary'])
        conn.request.assert_called_with('GET', '/chain/version', headers={})
        response.read.return_value = b'{"queue":{"demand":{"outstanding":0}}}'
        self.assertEqual(self.unit.metrics()['queue']['demand']['outstanding'], 0)
        response.status = 403
        with self.assertRaises(ValueError):
            self.unit.metrics()
        self.assertEqual(conn.close.call_count, 5)

    def test_contracts_standby_excludes_writer_secrets_and_uses_read_only_storage(self):
        manager = self.manager()
        os.environ.update(DCN_CONTRACTS_ON_DEMAND='1', DCN_CONTRACTS_RPC='unused-test-value',
                          DCN_PROJECTS=json.dumps({'projects': [
                              {'project': 'local', 'access': [{'secret': 'DCN_KEY_QA'}]},
                              {'project': 'another', 'access': [{'secret': 'DCN_KEY_OTHER'},
                                                                 {'secret': 'DCN_KEY_ABSENT'}]}]}),
                          DCN_RELAY='enabled', DCN_KEY_QA='test-key', DCN_KEY_OTHER='unrelated',
                          DCN_RPC_ACCOUNTS='private', DCN_DEMAND_HANDOFF='writer-only')
        with patch.object(gateway, 'Manager', return_value=manager):
            gateway.reader('contracts')
        _, args, env = self.execute.call_args.args
        self.assertEqual(args[args.index('--port') + 1], str(PORTS['primary']))
        self.assertEqual(env['DCN_READER_PORT'], str(PORTS['reader']))
        self.assertEqual(env['DCN_RECOVERY_READ_ONLY'], '1')
        self.assertEqual(env['DCN_RELAY'], 'off')
        self.assertEqual(env['DCN_KEY_QA'], 'test-key')
        self.assertNotEqual(env['DCN_CONTRACTS_RPC'], os.environ['DCN_CONTRACTS_RPC'])
        for name in ('DCN_KEY_OTHER', 'DCN_DEMAND_HANDOFF', 'DCN_RPC_ACCOUNTS'):
            self.assertNotIn(name, env)

    def test_reader_refuses_pending_recovery_mismatched_port_and_unpinned_mode(self):
        manager = self.manager()
        with patch.object(gateway, 'Manager', return_value=manager):
            with self.assertRaises(ValueError):
                gateway.reader('contracts')
            with patch.dict(os.environ, DCN_SERVER_ARGS='["--port","18100"]'), self.assertRaises(ValueError):
                gateway.reader('contracts')
            state = manager.active()
            for guard in ('pt_review', 'disaster_review'):
                publish(manager.control, {**state, guard: True})
                with self.assertRaisesRegex(ValueError, 'review'):
                    gateway.reader('contracts')
        self.execute.assert_not_called()

    def test_registry_copy_reads_committed_wal_and_does_not_mutate_source(self):
        source, copy = self.home / 'primary.sqlite', self.home / 'standby.sqlite'
        with contextlib.closing(sqlite3.connect(source)) as primary:
            primary.execute('PRAGMA journal_mode=WAL')
            primary.execute('CREATE TABLE data(id INTEGER PRIMARY KEY)')
            primary.execute('INSERT INTO data VALUES(1)')
            primary.commit()
            primary.execute('INSERT INTO data VALUES(2)')
            gateway.registry_copy(source, copy)
            with contextlib.closing(sqlite3.connect(copy)) as standby:
                self.assertEqual(standby.execute('SELECT * FROM data').fetchall(), [(1,)])
                standby.execute('DELETE FROM data')
                standby.commit()
            self.assertEqual(primary.execute('SELECT * FROM data').fetchall(), [(1,), (2,)])
        link = self.home / 'alias'
        link.symlink_to(source)
        with self.assertRaises(ValueError):
            gateway.registry_copy(link, copy)

    def test_prepare_failure_keeps_primary_running_and_reopens_gateway(self):
        manager = self.manager()
        self.unit.control = Mock()
        with patch('gateway.Gateway', return_value=self.proxy), patch.object(self.proxy, 'release') as release, \
                patch.object(self.proxy, 'prepare', side_effect=RuntimeError('standby refused')):
            with self.assertRaisesRegex(RuntimeError, 'standby refused'):
                cycle(manager, self.unit, 'upgrade', B)
            release.assert_called_once()
        self.unit.control.assert_not_called()
        self.assertEqual(manager.active()['current'], A)
        self.assertFalse((manager.state / 'maintenance.json').exists())

    def test_running_gateway_with_missing_config_cannot_fall_back_to_direct(self):
        self.path.unlink()
        manager = self.manager()
        with patch.object(Path, 'is_socket', return_value=True), self.assertRaises(ValueError):
            cycle(manager, self.unit, 'upgrade', B)
        self.system.assert_not_called()
        self.assertFalse((manager.state / 'maintenance.json').exists())

    def test_unloaded_unit_cannot_block_recovery_start(self):
        self.system.side_effect = None
        self.system.return_value.returncode = 1
        self.unit.control('reset-failed')
        self.system.assert_called_with(['systemctl', '--user', 'reset-failed', 'dcn@contracts.service'],
                                       check=False, timeout=150)
        self.unit.control('start')
        self.system.assert_called_with(['systemctl', '--user', 'start', 'dcn@contracts.service'],
                                       check=True, timeout=150)

    def test_failed_process_aborts_readiness_early(self):
        self.http.return_value.request.side_effect = OSError()
        self.unit.control = Mock(side_effect=RuntimeError('process exited'))
        with patch('rollout.time.monotonic', side_effect=[0, 0, 0, 2]), self.assertRaisesRegex(RuntimeError, 'exited'):
            self.unit.wait_ready(self.unit.port, starting=True)
        self.unit.control.assert_called_once_with('is-active')

    def test_bad_configuration_does_not_leave_maintenance_marker(self):
        manager = self.manager()
        self.path.write_text(json.dumps(dict(PORTS, public=PORTS['primary'])))
        with self.assertRaises(ValueError):
            cycle(manager, self.unit, 'upgrade', B)
        self.assertFalse((manager.state / 'maintenance.json').exists())
        self.system.assert_not_called()
        self.http.assert_not_called()

    def test_failed_map_recovery_keeps_marker_until_explicit_resume(self):
        manager = self.manager()
        marker = manager.state / 'maintenance.json'
        log = Mock()
        self.unit.stop, self.unit.start, self.unit.control = log.stop, log.start, log.control
        self.proxy.route, self.proxy.drain, self.proxy.control = log.route, log.drain, log.control
        with patch('gateway.Gateway', return_value=self.proxy), \
                patch.object(self.proxy, 'prepare', side_effect=ValueError('bad standby')):
            log.route.side_effect = OSError('socket down')
            with self.assertRaisesRegex(OSError, 'socket down'):
                cycle(manager, self.unit, 'upgrade', B)
            self.assertTrue(marker.exists())
            self.unit.stop.assert_not_called()
            log.reset_mock()
            log.route.side_effect = None
            cycle(manager, self.unit, 'resume')
            self.assertEqual(log.mock_calls, [call.route('closed'), call.drain('writer'), call.drain('reads'),
                                              call.drain('standby'), call.stop(), call.control('reset-failed'), call.start(), call.route('open'),
                                              call.drain('standby'), call.control('stop')])
        self.assertFalse(marker.exists())
        self.assertEqual(manager.active()['current'], A)

    def test_reader_cleanup_warning_preserves_successful_cutover(self):
        manager = self.manager()
        self.unit.start, self.unit.stop = Mock(), Mock()
        self.proxy.route = Mock()
        self.proxy.drain = Mock(side_effect=ValueError('busy reader'))
        self.proxy.control = Mock()
        with patch('gateway.Gateway', return_value=self.proxy), patch.object(self.proxy, 'prepare'), \
                patch('gateway.sys.stderr') as errors:
            result = cycle(manager, self.unit, 'upgrade', B)
        self.assertEqual(result['current'], B)
        self.proxy.route.assert_called_once_with('open')
        self.proxy.control.assert_not_called()
        self.assertTrue(errors.write.called)
        self.assertFalse((manager.state / 'maintenance.json').exists())

    def test_malformed_reader_arguments_fail_before_launch(self):
        manager = self.manager()
        os.environ['DCN_CONTRACTS_ON_DEMAND'] = '1'
        with patch.object(gateway, 'Manager', return_value=manager):
            for argv in (['--port'], ['--port', PORTS['primary']], ['--port', '18101', '--port', '18101'],
                         ['--port', '18101', '--registry-db', '/bad'], ['--port', '18101', '--events-chain-id']):
                with self.subTest(argv=argv), self.assertRaises(ValueError):
                    os.environ['DCN_SERVER_ARGS'] = json.dumps(argv)
                    gateway.reader('contracts')
        self.execute.assert_not_called()

    def test_fallback_is_healthy_before_returning_traffic(self):
        manager = self.manager()
        log = Mock()
        self.unit.stop = log.stop
        self.unit.control = log.control

        def start():
            active = manager.active()['current']
            log.start(active)
            if active == B:
                raise RuntimeError('failed candidate probe')

        self.unit.start = start
        with patch('gateway.Gateway', return_value=log):
            with self.assertRaisesRegex(RuntimeError, 'failed candidate probe'):
                cycle(manager, self.unit, 'upgrade', B)
        self.assertEqual(log.mock_calls, [call.prepare(), call.stop(), call.start(B), call.stop(),
                                          call.control('reset-failed'), call.start(A), call.release()])
        self.assertEqual(manager.active()['current'], A)
        self.assertFalse((manager.state / 'maintenance.json').exists())

    def test_no_gateway_keeps_the_direct_service_path(self):
        self.path.unlink()
        manager = self.manager()
        self.unit.start, self.unit.stop = Mock(), Mock()
        with patch('gateway.Gateway', side_effect=AssertionError('Unexpected gateway')):
            self.assertEqual(cycle(manager, self.unit, 'upgrade', B)['current'], B)
            self.assertEqual(cycle(manager, self.unit, 'rollback')['current'], A)
        self.assertEqual(self.unit.start.call_count, 2)
        self.assertEqual(self.unit.stop.call_count, 2)


class StreamTest(unittest.IsolatedAsyncioTestCase):
    def test_public_cursor_and_request_limits(self):
        parse = gateway.stream_parameters
        self.assertEqual(parse(b'GET /feed/stream HTTP/1.1\r\n\r\n'), (0, 200))
        request = b'GET /chain/feed/stream?since_seq=5&limit=2 HTTP/1.1\r\n'
        self.assertEqual(parse(request + b'Last-Event-ID: 8\r\n\r\n'), (8, 2))
        self.assertEqual(parse(request + b'last-event-id: 4\r\n\r\n'), (5, 2))
        for bad in (b'?limit=0', b'?limit=2049', b'?since_seq=1&since_seq=2', b'?since_seq=',
                    b'?since_seq=9223372036854775808', b'?limit=-1', b'?other=1'):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                parse(b'GET /chain/feed/stream' + bad + b' HTTP/1.1\r\n\r\n')
        for bad in (b'Last-Event-ID: 1\r\nLast-Event-ID: 2', b'Last-Event-ID: invalid',
                    b'Content-Length: 1', b'Transfer-Encoding: chunked'):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                parse(request + bad + b'\r\n\r\n')

    @staticmethod
    def source(data):
        reader = asyncio.StreamReader()
        reader.feed_data(data)
        reader.feed_eof()
        return reader

    async def test_unfinished_frame_refetched_once_after_pause(self):
        request = self.source(b'GET /chain/feed/stream?limit=2 HTTP/1.1\r\nAuthorization: secret\r\n\r\n')
        head = b'HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n'
        first = b'id: 7\nevent: update\ndata: {}\n\n'
        last = b'id: 8\nevent: update\ndata: {}\n\n'
        meta = b'event: stream_meta\ndata: {"stale_since_seq":true}\n\n'
        sources = [self.source(head + first + b'id: 8\nevent: unfinished'), self.source(head + first + meta + last)]
        upstream = [Mock(), Mock()]
        marker = Mock()
        marker.exists.side_effect = [True] + [False] * 30
        client = Mock(drain=AsyncMock())
        frames = []
        client.is_closing.side_effect = lambda: last in frames
        client.write.side_effect = frames.append
        with patch('asyncio.open_connection', side_effect=list(zip(sources, upstream))) as connect, \
                patch('asyncio.sleep', new_callable=AsyncMock):
            await gateway.relay_feed(request, client, PORTS['primary'], marker)
        self.assertEqual(connect.await_count, 2)
        for writer, cursor in zip(upstream, (0, 7)):
            outgoing = writer.write.call_args.args[0]
            self.assertIn(f'since_seq={cursor}&limit=2'.encode(), outgoing)
            self.assertNotIn(b'secret', outgoing)
            writer.close.assert_called_once()
        self.assertTrue(frames[0].startswith(b'HTTP/1.1 200 '))
        self.assertIn(b': dcn-resuming\n\n', frames)
        self.assertEqual([frame for frame in frames[1:] if not frame.startswith(b':')], [first, meta, last])
        client.close.assert_called_once()

    async def test_slow_consumer_is_closed_without_retry(self):
        client = Mock(drain=AsyncMock(side_effect=asyncio.TimeoutError()))
        with self.assertRaises(asyncio.TimeoutError):
            await gateway.write_frame(client, b'id: 1\n\n')
        client.close.assert_called_once()
        client.write.assert_called_once()


if __name__ == '__main__':
    unittest.main()
