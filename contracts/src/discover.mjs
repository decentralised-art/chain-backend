import { id, isHexString, keccak256, toBeHex, ZeroAddress } from 'ethers';
import { abiOf, address, fields, integer, problem } from './input.mjs';
import { header, pinned, quantity } from './rpc.mjs';

const slot = (name) => toBeHex(BigInt(id('eip1967.proxy.' + name)) - 1n, 32);
const IMPLEMENTATION = slot('implementation');
const BEACON = slot('beacon');
const CLONE = /^0x363d3d373d3d3d363d73([0-9a-f]{40})5af43d82803e903d91602b57fd5bf3$/;
const SITES = new Map([
  [0xf0, 'CREATE'],
  [0xf1, 'CALL'],
  [0xf2, 'CALLCODE'],
  [0xf4, 'DELEGATECALL'],
  [0xf5, 'CREATE2'],
  [0xfa, 'STATICCALL'],
  [0xff, 'SELFDESTRUCT'],
]);
const MAX_GETTERS = 16;
const MAX_LITERALS = 128;
const MAX_SITES = 256;

// Restrict stripping to the standard Solidity IPFS or compiler-only trailer
// immediately following INVALID. Other embedded data can resemble instructions.
const SOLC_TRAILER =
  /fe(?:a2646970667358221220[0-9a-f]{64}64736f6c6343[0-9a-f]{6}0033|a164736f6c6343[0-9a-f]{6}000a)$/;

function inspectCode(code, out) {
  const clone = CLONE.exec(code);
  if (clone) out.findings.push({ source: 'clone', address: '0x' + clone[1], evidence: 'ERC-1167 runtime' });

  const bytes = Buffer.from(code.slice(2).replace(SOLC_TRAILER, 'fe'), 'hex');
  const literals = new Set();
  for (let pc = 0; pc < bytes.length; pc++) {
    const opcode = bytes[pc];
    if (opcode >= 0x60 && opcode <= 0x7f) {
      const size = opcode - 0x5f;
      if (pc + size >= bytes.length) {
        out.unresolved.push('Incomplete PUSH operand at byte ' + pc);
        break;
      }
      if (!clone && size === 20) {
        const value = '0x' + bytes.toString('hex', pc + 1, pc + 21);
        if (value !== ZeroAddress && value !== '0x' + 'ff'.repeat(20) && !literals.has(value)) {
          if (literals.size < MAX_LITERALS) {
            literals.add(value);
            out.findings.push({
              source: 'literal',
              address: value,
              evidence: 'PUSH20 candidate at byte ' + pc,
            });
          } else out.truncated = true;
        }
      }
      pc += size;
    } else if (SITES.has(opcode)) {
      if (out.dynamic_sites.length < MAX_SITES) out.dynamic_sites.push({ pc, op: SITES.get(opcode) });
      else out.truncated = true;
    }
  }
  if (out.dynamic_sites.length)
    out.unresolved.push('Opcode sites do not establish reachability or executed targets');
}

// Bind the operator-declared ABI to observed code, including standard proxy
// forwarding. Unknown delegate patterns cannot safely select a catalogue ABI.
export async function versionAt(rpc, target, code, block) {
  function delegates(runtime) {
    const inspection = { findings: [], dynamic_sites: [], unresolved: [], truncated: false };
    inspectCode(runtime.toLowerCase(), inspection);
    return (
      inspection.truncated ||
      inspection.dynamic_sites.some((s) => ['DELEGATECALL', 'CALLCODE'].includes(s.op))
    );
  }
  if (!delegates(code)) return {};
  const unknown = () =>
    problem(409, 'abi_version_unknown', 'Supply an explicit ABI for this implementation or use raw data');
  const parse = (word) => {
    if (typeof word !== 'string' || !/^0x0{24}[0-9a-f]{40}$/i.test(word)) throw unknown();
    const addr = '0x' + word.slice(-40).toLowerCase();
    return addr === ZeroAddress ? null : addr;
  };
  const clone = CLONE.exec(code.toLowerCase());
  let implementation, beacon;
  if (clone) implementation = '0x' + clone[1];
  else {
    implementation = parse(await pinned(rpc, 'eth_getStorageAt', [target, IMPLEMENTATION], block));
    beacon = parse(await pinned(rpc, 'eth_getStorageAt', [target, BEACON], block));
    if (implementation && beacon) throw unknown();
    if (beacon)
      implementation = parse(
        await pinned(
          rpc,
          'eth_call',
          [{ from: target, to: beacon, data: id('implementation()').slice(0, 10), gas: quantity(100000) }],
          block,
        ),
      );
  }
  if (!implementation) throw unknown();
  const implCode = await pinned(rpc, 'eth_getCode', [implementation], block);
  if (!isHexString(implCode, true) || implCode === '0x' || delegates(implCode)) throw unknown();
  return { implementation, implementation_code_hash: keccak256(implCode), ...(beacon && { beacon }) };
}

async function getters(svc, iface, out, code, block) {
  if (!iface) {
    try {
      const deployment = svc.deployment(out.address);
      if (deployment.code_hash !== out.code_hash) {
        out.unresolved.push('Catalogue ABI skipped because runtime code differs at this block');
        return [];
      }
      await svc.assertCatalogueABI(deployment, block, code);
      iface = abiOf(deployment.abi);
    } catch (error) {
      if (error.code === 'abi_version_unknown') {
        out.unresolved.push('Catalogue ABI skipped because historical version cannot be established');
        return [];
      }
      if (error.code !== 'unknown_contract') throw error;
      out.unresolved.push('No ABI in catalogue for getter discovery');
      return [];
    }
  }
  const methods = new Map();
  for (const f of iface.fragments) {
    if (
      f.type !== 'function' ||
      !['view', 'pure'].includes(f.stateMutability) ||
      f.inputs.length ||
      f.outputs.length !== 1 ||
      f.outputs[0].type !== 'address'
    )
      continue;
    if (methods.has(f.selector)) continue;
    if (methods.size >= MAX_GETTERS) {
      out.truncated = true;
      out.unresolved.push('At most 16 address getters are inspected');
      break;
    }
    methods.set(f.selector, f.format('sighash').slice(0, 256));
  }
  return methods;
}

export async function discover(svc, body) {
  fields(body, ['chain_id', 'address', 'block', 'abi']);
  svc.assertChain(body.chain_id);
  const target = address(body.address);
  const tag = body.block === undefined ? 'latest' : body.block;
  if (!['latest', 'safe', 'finalized'].includes(tag)) integer(tag, 'block');
  const iface = body.abi === undefined ? undefined : abiOf(body.abi);
  await svc.verifyChain();
  const block = await header(svc.rpc, tag);
  const code = await pinned(svc.rpc, 'eth_getCode', [target], block);
  if (code === '0x') throw problem(404, 'no_code', 'Address has no contract code at this block');
  if (typeof code !== 'string' || !isHexString(code, true) || code.length > 2 + 2 * 131072)
    throw problem(502, 'bad_rpc_data', 'Invalid or excessive contract code');
  const out = {
    chain_id: svc.chainId,
    address: target,
    block_number: block.number,
    block_hash: block.hash,
    code_hash: keccak256(code),
    findings: [],
    dynamic_sites: [],
    unresolved: [],
    truncated: false,
  };
  const methods = await getters(svc, iface, out, code, block);

  // Every read uses the same canonical snapshot. Never mix a new head into
  // a partially successful result, or expose untrusted RPC diagnostics.
  async function inspectAddress(source, evidence, method, params) {
    let value;
    try {
      value = await pinned(svc.rpc, method, params, block);
    } catch (error) {
      if (error.code === 'reorg') throw error;
      out.unresolved.push(source + ' ' + evidence + ' read failed');
      return;
    }
    if (typeof value !== 'string' || !/^0x0{24}[0-9a-f]{40}$/i.test(value)) {
      out.unresolved.push(source + ' ' + evidence + ' returned no canonical address word');
      return;
    }
    const candidate = '0x' + value.slice(-40).toLowerCase();
    if (candidate === ZeroAddress) return;
    out.findings.push({ source, address: candidate, evidence });
    return candidate;
  }

  inspectCode(code.toLowerCase(), out);
  const implementation = await inspectAddress('implementation', IMPLEMENTATION, 'eth_getStorageAt', [
    target,
    IMPLEMENTATION,
  ]);
  const beacon = await inspectAddress('beacon', BEACON, 'eth_getStorageAt', [target, BEACON]);
  if (beacon && !implementation) {
    await inspectAddress('beacon_implementation', beacon + '.implementation()', 'eth_call', [
      { from: target, to: beacon, data: id('implementation()').slice(0, 10), gas: quantity(100000) },
    ]);
  } else if (beacon)
    out.unresolved.push('Both ERC-1967 slots are nonzero. Beacon implementation not queried');
  for (const [data, signature] of methods) {
    await inspectAddress('getter', signature, 'eth_call', [
      { from: ZeroAddress, to: target, data, gas: quantity(100000) },
    ]);
  }
  if ((await header(svc.rpc, block.number)).hash !== block.hash)
    throw problem(409, 'reorg', 'Block changed during discovery');
  return out;
}
