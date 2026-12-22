// The only Node listener in this test is Hardhat's ephemeral JSON-RPC endpoint.
import assert from 'node:assert/strict';
import { nodeHTTP, chainId } from '../test/node.mjs';

const node = await nodeHTTP();
try {
  assert.equal(chainId, 31337);
  assert.match(node.url, /^http:\/\/127\.0\.0\.1:[0-9]+$/);
  assert.equal(await node.rpc('eth_chainId'), '0x7a69');
  assert.match(await node.rpc('web3_clientVersion'), /hardhat/i);
  process.stdout.write(node.url + '\n');
  await new Promise((resolve) => {
    process.stdin.resume();
    process.stdin.once('end', resolve);
    process.once('SIGTERM', resolve);
    process.once('SIGINT', resolve);
  });
} finally {
  await node.close();
}
