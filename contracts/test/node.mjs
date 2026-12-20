import http from 'node:http';
import { createRequire } from 'node:module';
import { boundedBody } from '../src/rpc.mjs';
const { createHardhatNetworkProvider } = createRequire(import.meta.url)(
  'hardhat/internal/hardhat-network/provider/provider.js'
);

export const chainId = 31337;
export async function nodeFixture(id = chainId, initialDate) {
  const provider = await createHardhatNetworkProvider(
    {
      initialDate,
      chainId: id,
      networkId: id,
      hardfork: 'cancun',
      blockGasLimit: 30000000,
      minGasPrice: 0n,
      throwOnTransactionFailures: true,
      throwOnCallFailures: true,
      automine: true,
      intervalMining: 0,
      mempoolOrder: 'priority',
      chains: new Map(),
      genesisAccounts: [],
      allowUnlimitedContractSize: false,
    },
    { enabled: false }
  );
  return (method, params = []) => provider.request({ method, params });
}

export async function nodeHTTP(port = 0) {
  const rpc = await nodeFixture();
  const server = http.createServer(async (req, res) => {
    const reply = { jsonrpc: '2.0', id: null };
    try {
      if (req.method !== 'POST' || req.headers['content-type'] !== 'application/json')
        throw Error('Bad request');
      const body = JSON.parse(await boundedBody(req, 4 * 1024 * 1024, 413));
      reply.id = body.id;
      reply.result = await rpc(body.method, body.params);
    } catch (e) {
      reply.error = { code: e.code ?? -32603, message: e.message?.slice(0, 512) };
    }
    res.writeHead(200, { 'content-type': 'application/json' });
    res.end(JSON.stringify(reply));
  });
  await new Promise((ok, fail) => server.once('error', fail).listen(port, '127.0.0.1', ok));
  return {
    server,
    rpc,
    url: 'http://127.0.0.1:' + server.address().port,
    close: () => new Promise((ok) => server.close(ok)),
  };
}
