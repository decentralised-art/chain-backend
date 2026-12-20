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
  const reserved = new Set((inventory.pt_senders ?? []).map(address));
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
    port: entry.port,
    credentials: entry.access.map(({ secret, scopes }) => ({ key: env[secret], scopes })),
    allowedSenders: entry.senders,
  };
}
