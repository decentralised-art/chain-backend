// Ephemeral, private chain and API for the MCP integration harness.
import { nodeHTTP, chainId } from './node.mjs';
import { serverFor } from '../src/server.mjs';
import { rpcFor } from '../src/rpc.mjs';
const key = process.env.DCN_CONTRACTS_API_KEY;
if (!key) throw Error('Set a one-use DCN_CONTRACTS_API_KEY');
const node = await nodeHTTP(18545);
try {
  const app = await serverFor({ rpc: rpcFor(node.url), chainId, key, interval: 1000 });
  await new Promise((ok, fail) => app.server.once('error', fail).listen(18787, '127.0.0.1', ok));
  console.log('Temporary Hardhat chain 31337 on 18545 and /chain/contracts on 18787, localhost only');
  async function close() {
    await app.close();
    await node.close();
  }
  process.once('SIGINT', close);
  process.once('SIGTERM', close);
} catch (err) {
  await node.close();
  throw err;
}
