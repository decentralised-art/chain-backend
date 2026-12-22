import { header, number } from './rpc.mjs';
import { problem } from './input.mjs';

// Compare an independently configured reader at the exact confirmed height.
// This is an agreement check, not an automatic provider switch or a quorum.
export async function checkReference(rpc, reference, chainId, genesisHash, tip) {
  try {
    const [chain, genesis, primary, control, primaryHeight, controlHeight] = await Promise.all([
      reference('eth_chainId', []),
      header(reference, 0),
      header(rpc, tip),
      header(reference, tip),
      rpc('eth_blockNumber', []),
      reference('eth_blockNumber', []),
    ]);
    if (
      number(primaryHeight) === number(controlHeight) &&
      number(primaryHeight) >= tip &&
      number(chain) === chainId &&
      genesis.hash === genesisHash &&
      control.hash === primary.hash
    )
      return;
  } catch {
    throw problem(503, 'reference_unavailable', 'Control node cannot verify the confirmed tip');
  }
  throw problem(503, 'provider_disagreement', 'Nodes disagree about the confirmed chain');
}
