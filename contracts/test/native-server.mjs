import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { createServer } from 'node:net';
import { join, resolve, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { copyFileSync, existsSync, mkdirSync, realpathSync, symlinkSync } from 'node:fs';
import { setTimeout as sleep } from 'node:timers/promises';

export async function nativeServer(directory, rpc, key, cfg = {}) {
  if (!/^http:\/\/127\.0\.0\.1:\d+$/.test(rpc)) throw Error('Expected a local test fixture');
  const driver = resolve(process.env.DCN_NATIVE_TEST_BINARY);
  const build = dirname(driver);
  const home = realpathSync(directory);
  const bin = join(home, 'bin');
  mkdirSync(bin, { recursive: true });
  for (const name of ['resources', 'pt']) {
    if (!existsSync(join(home, name))) symlinkSync(realpathSync(join(build, name)), join(home, name), 'dir');
  }
  for (const name of [
    'solc-macos',
    'solc-linux',
    'solc-static-linux',
    'build_timestamp',
    'libevmone.0.15.dylib',
    'libevmone.so.0.15',
  ]) {
    if (existsSync(join(build, name)) && !existsSync(join(bin, name)))
      copyFileSync(join(build, name), join(bin, name));
  }
  const exe = join(bin, 'DecentralisedArtServer');
  if (!existsSync(exe)) copyFileSync(driver, exe);
  const listener = createServer().listen(0, '127.0.0.1');
  await once(listener, 'listening');
  const port = cfg.port ?? listener.address().port;
  await new Promise((ok) => listener.close(ok));
  const root = 'http://127.0.0.1:' + port;
  const proc = spawn(exe, ['--port', String(port), '--events-chain-id', String(cfg.chainId ?? 31337)], {
    cwd: home,
    stdio: ['ignore', 'pipe', 'pipe'],
    env: {
      HOME: home,
      TMPDIR: home,
      PATH: '/usr/bin:/bin',
      DCN_CONTRACTS_API_KEY: key,
      DCN_CONTRACTS_CHAIN_ID: '31337',
      DCN_CONTRACTS_RPC: rpc,
      DCN_CONTRACTS_DIR: join(home, 'db'),
      DCN_COMPILER: 'local',
      DCN_NODE: process.execPath,
      DCN_COMPILER_ROOT: fileURLToPath(new URL('../', import.meta.url)),
      DCN_CONTRACTS_POLL_MS: String(cfg.interval ?? 0),
      DCN_RPM: String(cfg.rpm ?? 300),
      DCN_CONTRACTS_CONFIRMATIONS: String(cfg.confirmations ?? 0),
      DCN_RELAY: 'enabled',
      ...cfg.env,
      ...(cfg.credentials ? { DCN_ACCESS_JSON: JSON.stringify(cfg.credentials) } : {}),
    },
  });
  let log = '';
  for (const s of [proc.stdout, proc.stderr])
    s.on('data', (d) => {
      log = (log + d).slice(-1800);
    });
  const done = once(proc, 'exit');
  async function close() {
    if (proc.exitCode !== null || proc.signalCode) return;
    proc.kill('SIGTERM');
    const timer = setTimeout(() => proc.kill('SIGKILL'), 3000);
    try {
      await done;
    } finally {
      clearTimeout(timer);
    }
  }
  const deadline = Date.now() + 65000;
  while (Date.now() < deadline && proc.exitCode === null && !proc.signalCode) {
    try {
      const res = await fetch(root + '/version', { signal: AbortSignal.timeout(1500), redirect: 'error' });
      if (res.ok && (await res.json()).version) return { root, close, proc };
    } catch {}
    await sleep(100);
  }
  await close();
  throw Error('Native server failed to start. ' + log.replaceAll(key, '[redacted]'));
}
