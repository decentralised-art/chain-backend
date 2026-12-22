import { acquireWriter } from './storage.mjs';
import { lstatSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { address, check, integer } from './input.mjs';

// Each process serves one project, with its own root and port. The same
// nonsecret inventory is validated on every start, including other wallets.
export function projectOptions(env, chainId) {
  const name = env.DCN_PROJECT ?? 'local';
  if (!env.DCN_PROJECTS) {
    return {
      project: name,
      credentials: env.DCN_ACCESS_JSON ? JSON.parse(env.DCN_ACCESS_JSON) : undefined,
      allowedSenders: env.DCN_EVM_SENDERS?.split(','),
    };
  }
  const inventory = JSON.parse(env.DCN_PROJECTS);
  check(inventory.chain_id === chainId && Array.isArray(inventory.projects), 'Invalid project inventory');
  if (env.DCN_PT_LOCAL_URL) check(inventory.pt_senders?.length, 'Inventory PT publisher accounts first');
  const reserved = new Set((inventory.pt_senders ?? []).map(address));
  check(reserved.size === (inventory.pt_senders ?? []).length, 'Duplicate PT sender');
  const names = new Set(),
    ports = new Set(),
    secrets = new Set();
  for (const entry of inventory.projects) {
    check(
      typeof entry.project === 'string' &&
        /^[a-zA-Z0-9_-]{1,48}$/.test(entry.project) &&
        !names.has(entry.project.toLowerCase()),
      'Project names must be distinct'
    );
    names.add(entry.project.toLowerCase());
    const port = integer(entry.port, 'port', 1, 65535);
    check(!ports.has(port), 'Projects require separate ports');
    ports.add(port);
    for (const wallet of entry.senders) {
      const sender = address(wallet);
      check(!reserved.has(sender), 'Dedicated sender required for each project and PT');
      reserved.add(sender);
    }
    for (const { secret } of entry.access) {
      check(
        /^DCN_KEY_[A-Z0-9_]+$/.test(secret) && !secrets.has(secret),
        'Use different secret references for each grant'
      );
      secrets.add(secret);
    }
  }
  const entry = inventory.projects.find((p) => p.project === name);
  check(entry, 'Select an inventoried project');
  return {
    project: name,
    ptSenders: inventory.pt_senders ?? [],
    assignment: JSON.stringify({
      chain_id: chainId,
      pt_senders: (inventory.pt_senders ?? []).map(address).sort(),
      projects: inventory.projects
        .map((p) => ({ project: p.project, port: p.port, senders: p.senders.map(address).sort() }))
        .sort((a, b) => (a.project < b.project ? -1 : 1)),
    }),
    port: entry.port,
    credentials: entry.access.map(({ secret, scopes }) => ({ key: env[secret], scopes })),
    allowedSenders: entry.senders,
  };
}

// One pinned nonsecret account assignment shared across all project roots.
// Secrets and scopes may rotate without changing wallet allocation.
export function pinInventory(root, chain, assignment) {
  const filename = join(root, '.dcn-wallets-' + chain + '.json');
  try {
    writeFileSync(filename, assignment + '\n', { mode: 0o600, flag: 'wx', flush: true });
  } catch (e) {
    if (e.code !== 'EEXIST') throw e;
  }
  check(
    lstatSync(filename).isFile() && readFileSync(filename, 'utf8').trim() === assignment,
    'Account inventory differs from the shared deployment. Reconcile all projects before changing senders.'
  );
}

// Single-host deployment. One OS-backed lock per chain + address, independent
// of project, API credentials, snapshot path or inventory file.
export function reserveWallets(chain, senders) {
  if (!senders.length) return () => {};
  const root = join('/tmp', 'dcn-evm-accounts-' + process.getuid());
  mkdirSync(root, { mode: 0o700, recursive: true });
  const st = lstatSync(root);
  if (!st.isDirectory() || st.uid !== process.getuid() || st.mode & 0o077)
    throw Error('Unsafe wallet lock root');
  const releases = [];
  const release = () => {
    while (releases.length) releases.pop()();
  };
  try {
    for (const sender of senders.map(address).sort())
      releases.push(acquireWriter(join(root, chain + '-' + sender)));
    return release;
  } catch {
    release();
    throw Error('Dedicated sender already reserved by another writer');
  }
}
