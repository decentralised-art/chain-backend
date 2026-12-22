"""Exercise the actual Geth --dev live tracer over private Unix IPC only.

The local test fixture is disposable, peerless and has no external RPC.
Run python3 test_dev.py dev1 [--binary /absolute/path/to/geth-dcn].
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parent
CHAIN = 1337


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


class Client:
    def __init__(self, process, path):
        self.process, self.path, self.seq = process, path, 0

    def rpc(self, method, *params):
        self.seq += 1
        body = dict(jsonrpc='2.0', id=self.seq, method=method, params=params)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as conn:
            conn.settimeout(8)
            conn.connect(str(self.path))
            conn.sendall(json.dumps(body).encode() + b'\n')
            with conn.makefile('rb') as stream:
                msg = json.loads(stream.readline(2 << 20))
        require(msg.get('id') == self.seq, 'IPC response ID mismatch')
        if 'error' in msg:
            if method == 'eth_getTransactionReceipt' and msg['error'].get('message') == 'transaction indexing is in progress':
                return None
            raise RuntimeError(f"{method}: {msg['error'].get('message', 'RPC error')}")
        return msg['result']

    def wait(self, name, func):
        start = time.monotonic()
        while time.monotonic() - start < 35:
            require(self.process.poll() is None, 'Geth ended before ' + name)
            try:
                value = func()
                if value:
                    return value
            except (FileNotFoundError, ConnectionRefusedError):
                pass
            time.sleep(.08)
        raise TimeoutError(name)


def frames(node, depth=0, reverted=False):
    """Project the separate Geth callTracer output to the DCN wire schema."""
    failed = bool(node.get('error'))
    op = node['type']
    data = node.get('input', '0x')
    selector = data[:10] if len(data) >= 10 and op in ('CALL','STATICCALL','DELEGATECALL','CALLCODE') else None
    yield {'depth': depth, 'op': op, 'from': node['from'].lower(), 'to': node['to'].lower(),
           'selector': selector, 'success': not failed, 'reverted': failed or reverted}
    for child in node.get('calls', []):
        yield from frames(child, depth + 1, failed or reverted)


def exercise(client, spool):
    rpc = client.rpc
    chain = int(client.wait('private IPC', lambda: rpc('eth_chainId')), 16)
    require(chain == CHAIN and rpc('net_peerCount') == '0x0' and rpc('eth_blockNumber') == '0x0',
            'expected a fresh isolated devchain')
    accounts = rpc('eth_accounts')
    require(len(accounts) == 1, 'expected only a local development fixture account')
    report = dict(chain_id=chain, peers=0, transport='private Unix IPC',
                  version=rpc('web3_clientVersion'), source='geth_live', checks=[])

    def send(label, data, to=None, accepted=True):
        tx = {'from': accounts[0], 'gas': hex(500000), 'value': '0x0', 'data': '0x' + data}
        if to is not None:
            tx['to'] = to
        txid = rpc('eth_sendTransaction', tx)
        receipt = client.wait('devchain receipt', lambda: rpc('eth_getTransactionReceipt', txid))
        bh = receipt['blockHash']
        require(receipt['transactionHash'] == txid and (int(receipt['status'],16) == int(accepted)),
                'unexpected receipt')
        header = rpc('eth_getBlockByHash', bh, False)
        data = client.wait('DCN spool', lambda: (spool / (bh + '.json')).read_bytes())
        out = json.loads(data)
        height = int(receipt['blockNumber'],16)
        require(header['transactions'] == [txid] and out['version'] == 1 and out['source'] == 'geth_live'
                and out['chain_id'] == CHAIN and out['height'] == height and out['hash'] == bh
                and out['parent'] == header['parentHash'], 'live envelope differs from dev block')
        tree = rpc('debug_traceTransaction', txid, {'tracer':'callTracer'})
        expected = list(frames(tree))
        actual = out['transactions']
        gas = int(receipt['gasUsed'],16)
        require(len(actual)==1 and actual[0]['tx_hash']==txid and actual[0]['tx_index']==0
                and actual[0]['gas_used']==gas==int(tree['gasUsed'],16)
                and actual[0]['success']==accepted, 'live transaction differs from dev receipt or callTracer')
        require(actual[0]['calls']==expected, 'live call tree differs from callTracer for '+label)
        report['checks'].append(dict(label=label, height=height, hash=bh, tx_hash=txid,
                                    gas_used=gas, success=accepted, frames=len(expected),
                                    receipt_equal=True, call_tracer_equal=True,
                                    spool_sha256=hashlib.sha256(data).hexdigest()))
        return receipt.get('contractAddress'), expected

    def deploy(label, runtime):
        # Copy runtime code from this local fixture's init code.
        n = len(bytes.fromhex(runtime))
        init = f'60{n:02x}600c60003960{n:02x}6000f3' + runtime
        addr, calls = send(label, init)
        require(calls[0]['op']=='CREATE' and rpc('eth_getCode',addr,'latest')=='0x'+runtime,
                'fixture contract did not deploy')
        return addr

    def invoke(addr, static=False):
        # Call a local fixture with empty calldata, and consume the status.
        return '6000'*(4 if static else 5)+'73'+addr[2:]+'5a'+('fa' if static else 'f1')+'50'

    leaf = deploy('deploy_leaf', '00')
    middle = deploy('deploy_middle', invoke(leaf,static=True)+'60006000fd')
    root = deploy('deploy_root', invoke(middle)+invoke(leaf,static=True)+'00')
    _, caught = send('caught_revert', 'abcdef0112', root)
    _, failed = send('reverted_root', 'aa', middle, accepted=False)
    require([c['depth'] for c in caught] == [0,1,2,1]
            and [c['success'] for c in caught] == [True,False,True,True]
            and [c['reverted'] for c in caught] == [False,True,True,False]
            and caught[0]['selector']=='0xabcdef01', 'bad ancestor propagation or sibling')
    require([c['depth'] for c in failed] == [0,1] and failed[0]['selector'] is None
            and all(c['reverted'] for c in failed), 'bad root revert')
    require(rpc('net_peerCount')=='0x0','unexpected peers')
    report['frames'] = sum(x['frames'] for x in report['checks'])
    report['blocks'] = len(report['checks'])
    report['ancestor_revert_checked'] = True
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run')
    parser.add_argument('--binary',type=Path,default=ROOT/'geth-dcn')
    args=parser.parse_args()
    require(re.fullmatch(r'[A-Za-z0-9_-]+',args.run), 'give a fresh run directory name')
    binary=args.binary.resolve(strict=True)
    require(binary.is_file() and os.access(binary,os.X_OK),'missing geth-dcn')
    out=Path.cwd()/args.run
    os.umask(0o077)
    out.mkdir(mode=0o700,exist_ok=False)
    spool=out/'spool'
    spool.mkdir(mode=0o700)
    def stop(signum,frame):
        raise KeyboardInterrupt('shutdown requested')
    signal.signal(signal.SIGTERM,stop)
    with tempfile.TemporaryDirectory(prefix='private-',dir=out) as home:
        ipc=Path(home)/'g.ipc'
        require(len(os.fsencode(ipc))<103,'choose a shorter path for Unix IPC')
        cmd=[str(binary),'--dev','--maxpeers','0','--nodiscover','--nat','none','--port','0',
             '--authrpc.addr','127.0.0.1','--authrpc.port','0','--ipcpath',str(ipc),
             '--datadir',str(Path(home)/'data'),'--cache','128','--verbosity','1',
             '--vmtrace','dcn','--vmtrace.jsonconfig',json.dumps({'chain_id':CHAIN,'dir':str(spool)})]
        env={'HOME':home,'TMPDIR':home,'PATH':'/usr/bin:/bin'}
        with tempfile.TemporaryFile(dir=home) as log:
            proc=subprocess.Popen(cmd,cwd=home,env=env,stdin=subprocess.DEVNULL,stdout=log,stderr=log)
            try:
                report=exercise(Client(proc,ipc),spool)
            except Exception:
                log.seek(0)
                for line in log.read().decode(errors='replace').splitlines():
                    if 'DCN trace not published' in line or line.startswith('Fatal:'):
                        print(re.sub(r'(?:0x)?[0-9a-fA-F]{40,}', '[hex]', line)[:240])
                raise
            finally:
                signal.signal(signal.SIGTERM,signal.SIG_IGN)
                if proc.poll() is None:
                    proc.send_signal(signal.SIGINT)
                    try:
                        proc.wait(25)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                report_exit=proc.returncode
    require(report_exit==0,'unclean geth shutdown')
    report['exit_code']=report_exit
    report['exe_sha256']=hashlib.sha256(binary.read_bytes()).hexdigest()
    report['private_datadir_removed']=not Path(home).exists()
    (out/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    print('Geth --dev',report['version'],report['blocks'],'blocks,',report['frames'],
          'frames match callTracer. Geth exited',report_exit)


if __name__=='__main__':
    main()
