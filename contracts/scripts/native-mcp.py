#!/usr/bin/env python3
"""Exercise the native PT and EVM APIs together over a single MCP stdio connection.

Run with the MCP interpreter and installed Hardhat dependencies:
    python3 -B contracts/scripts/native-mcp.py --mcp ../mcp

The test starts a new loopback Hardhat chain and one DecentralisedArtServer
or two isolated instances of the same binary with --split.
All accounts, approvals, databases, logs and deployment records are disposable.
"""
import argparse
import contextlib
import importlib.util
import json
import os
from pathlib import Path
import re
import secrets
import selectors
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import types

import anyio
from eth_account import Account
from eth_account.messages import encode_defunct
from mcp import ClientSession, types as proto
from mcp.client.stdio import stdio_client, StdioServerParameters
import requests

ROOT = Path(__file__).resolve().parents[2]


def request_rpc(url, name, args):
    assert re.fullmatch(r"http://127\.0\.0\.1:\d+", url)
    with requests.Session() as session:
        session.trust_env = False
        reply = session.post(url, json={"jsonrpc": "2.0", "id": 1, "method": name, "params": args},
                             timeout=10, allow_redirects=False)
        assert reply.status_code == 200 and "result" in reply.json(), name
        return reply.json()["result"]


@contextlib.contextmanager
def child(argv, **kwargs):
    process = subprocess.Popen(argv, text=True, **kwargs)
    try:
        yield process
    finally:
        if process.stdin:
            process.stdin.close()
        if process.poll() is None:
            process.terminate()
        try:
            process.wait(timeout=12)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        if process.stdout:
            process.stdout.close()


def wait_for_backend(proc, env, log, private_key, pt=None):
    deadline = time.monotonic() + 120
    with requests.Session() as client:
        client.trust_env = False
        while proc.poll() is None and time.monotonic() < deadline:
            if pt and pt.poll() is not None:
                break
            try:
                reply = client.get(env["API_BASE"] + "/version", timeout=2, allow_redirects=False)
                if reply.status_code == 200:
                    response = client.get(env["DCN_CONTRACTS_URL"] + "/health",
                                          headers={"X-DCN-Contracts-Key": env["DCN_CONTRACTS_API_KEY"],
                                                   "X-DCN-Project": "local"},
                                          timeout=4, allow_redirects=False)
                    assert response.status_code == 200 and response.json()["chain_id"] == 31337
                    assert proc.poll() is None
                    print(json.dumps({"api": env["API_BASE"], "version": reply.json()["version"]}), flush=True)
                    return
            except (requests.ConnectionError, requests.Timeout):
                pass
            time.sleep(.15)
    tail = log.read_text(errors="replace")[-2000:]
    tail = tail.replace(private_key.removeprefix("0x"), "[redacted]").replace(env["DCN_CONTRACTS_API_KEY"], "[redacted]")
    raise RuntimeError(f"Native server failed to start (exit {proc.poll()})\n{tail}")


def install_runtime(build, dest):
    binary = dest / "bin"
    binary.mkdir(parents=True)
    for name in ("DecentralisedArtServer", "build_timestamp", "solc-macos", "solc-linux"):
        if (build / name).is_file():
            shutil.copy2(build / name, binary / name)
    for pattern in ("libevmone*.dylib", "libevmone.so*"):
        for library in build.glob(pattern):
            shutil.copy2(library, binary / library.name)
    (dest / "resources").symlink_to(ROOT / "resources", target_is_directory=True)
    (dest / "pt").symlink_to((build / "pt").resolve(strict=True), target_is_directory=True)
    return (binary / "DecentralisedArtServer").resolve(strict=True)


def check_event_index(env, rpc):
    height = int(request_rpc(rpc, "eth_blockNumber", []), 16)
    logs = request_rpc(rpc, "eth_getLogs", [{"fromBlock": "0x0", "toBlock": hex(height)}])
    expected = [(item["blockHash"], int(item["logIndex"], 16), item["transactionHash"],
                 item["address"], item["topics"], item["data"]) for item in reversed(logs)]
    assert len({item[3] for item in expected}) >= 2
    with requests.Session() as session:
        session.trust_env = False
        session.headers.update({"X-DCN-Contracts-Key": env["DCN_CONTRACTS_API_KEY"]})
        def get(path, params=None):
            response = session.get(env["DCN_CONTRACTS_URL"] + path, params=params,
                                   timeout=5, allow_redirects=False)
            assert response.status_code == 200, (path, response.status_code)
            return response.json()
        deadline = time.monotonic() + 15
        while get("/event-index")["tip"] < height:
            assert time.monotonic() < deadline, "Event index stalled"
            time.sleep(0.1)
        actual = []
        params = {"include_data": "true", "limit": 2}
        for _ in range(len(expected) + 1):
            page = get("/events", params)
            actual.extend((item["block_hash"], item["log_index"], item["transaction_hash"],
                           item["address"], item["topics"], item["data"]) for item in page["items"])
            if not page["has_more"]:
                break
            params["cursor"] = page["next_cursor"]
        assert actual == expected
        print(json.dumps({"logs_equal_rpc": len(actual), "indexed_through": height}), flush=True)


async def during_outage(env, rpc_url):
    """Make a new publication on Hardhat while the Contracts process is dead."""
    server = StdioServerParameters(
        command=sys.executable, args=["-B", "-m", "decentralised_art_mcp.server", "stdio"],
        env=env, cwd=env["HOME"],
    )
    async with stdio_client(server) as (reader, writer), ClientSession(reader, writer) as session:
        await session.initialize()
        page = await session.list_tools()
        while page.nextCursor:
            page = await session.list_tools(params=proto.PaginatedRequestParams(cursor=page.nextCursor))

        async def call(tool, **kw):
            result = (await session.call_tool("core." + tool, kw)).structuredContent
            assert result and result["ok"], tool
            return result["data"]

        name = "outage_add"
        with anyio.fail_after(55):
            entity = await call("create_transformation", account_id="local_pt",
                                payload={"name": name, "sol_src": "return x + args[0] + 1;"})
            assert entity["name"] == name
            tx = await call("publish_entity", kind="transformation", name=name,
                            account_id="local_pt", chain_id=31337, record_path="pt/outage_add.json",
                            max_fee_per_gas=10**11, max_total_fee=10**18)
            assert tx["status"] == "mined"
            receipt = request_rpc(rpc_url, "eth_getTransactionReceipt", [tx["tx_hash"]])
            assert receipt["status"] == "0x1" and int(receipt["blockNumber"], 16) == tx["block_number"]
            assert (await call("get_nonce", address=receipt["from"]))["nonce"]
            replay = await call("get_feed_stream_replay", since_seq=0, limit=4, timeout=4)
            assert replay["meta"]["requested_since_seq"] == 0
            assert any(line.startswith("min_available_seq=") for line in replay["comments"])
            result = await call("execute_connector", connector_name="local_line", particles_count=4)
            assert result["execution_mode"] == "chain"
            assert result["particles"] == [{"data": [0, 3, 6, 9], "path": "/local_line:0"}]
            print(json.dumps({"outage_publication_block": tx["block_number"],
                              "outage_sse_replay": True, "outage_pt_nonce": True}), flush=True)


@contextlib.contextmanager
def split_servers(command, contracts_port, env, server_env, log):
    """Keep the original PT process alive across a crash of the Contracts process."""
    root = log.parent
    pt_dir, contracts_dir = root / "pt-generation", root / "contracts-generation"
    pt_dir.mkdir()
    contracts_dir.mkdir()
    key = server_env["DCN_TEST_DEPLOY_KEY"]
    pt_env = {name: env[name] for name in ("PATH", "HOME", "TMPDIR", "LANG")}
    # Broken Contracts settings must not affect PT, even on a fresh install.
    pt_env.update(DCN_SERVICE_MODE="pt", DCN_TEST_DEPLOY_KEY=key,
                  DCN_CONTRACTS_RPC="invalid", DCN_PROJECTS="invalid")
    contracts_env = dict(server_env, DCN_SERVICE_MODE="contracts")
    del contracts_env["DCN_TEST_DEPLOY_KEY"]
    contracts_command = [command[0], "--port", str(contracts_port), "--events-chain-id", "31337"]
    pt_url = env["API_BASE"]
    contracts_url = env["DCN_CONTRACTS_URL"]
    pt_origin = pt_url.removesuffix("/chain")
    contracts_origin = contracts_url.removesuffix("/chain/contracts")
    assert pt_origin != contracts_origin
    assert all(re.fullmatch(r"http://127\.0\.0\.1:\d+", u) for u in (pt_origin, contracts_origin))
    with requests.Session() as session, log.open("w") as console, contextlib.ExitStack() as survivors:
        session.trust_env = False
        streams = dict(stdin=subprocess.DEVNULL, stdout=console, stderr=subprocess.STDOUT)

        def contracts_server():
            return child(contracts_command, cwd=contracts_dir, env=contracts_env, **streams)

        def catalogue():
            response = session.get(contracts_url + "/deployments", params={"chain_id": 31337},
                                   headers={"X-DCN-Contracts-Key": env["DCN_CONTRACTS_API_KEY"],
                                            "X-DCN-Project": "local"}, timeout=5, allow_redirects=False)
            assert response.status_code == 200
            addresses = {item["address"] for item in response.json()["items"]}
            assert len(addresses) == 3
            return addresses

        with child(command, cwd=pt_dir, env=pt_env, **streams) as pt:
            with contracts_server() as initial:
                wait_for_backend(initial, env, log, key, pt)
                for origin, path, method in (
                    (pt_origin, "/chain/contracts/health", "GET"),
                    (pt_origin, "/contracts/health", "GET"),
                    (pt_origin, "/chain/contracts/demand", "POST"),
                    (contracts_origin, "/chain/version", "GET"),
                    (contracts_origin, "/version", "GET"),
                    (contracts_origin, "/chain/execute", "POST"),
                ):
                    response = session.request(method, origin + path, json={} if method == "POST" else None,
                                               timeout=5, allow_redirects=False)
                    assert response.status_code == 404, (path, response.status_code)
                yield
                saved = catalogue()
                assert initial.poll() is None and pt.poll() is None
                initial.kill()
                assert initial.wait(timeout=12) < 0
            anyio.run(during_outage, env, server_env["DCN_CONTRACTS_RPC"])
            response = session.post(pt_url + "/execute", timeout=10, allow_redirects=False,
                                    json={"connector_name": "local_line", "particles_count": 4, "dynamic_ri": {}})
            assert response.status_code == 200 and pt.poll() is None
            assert response.json()["particles"] == [{"data": [0, 3, 6, 9], "path": "/local_line:0"}]
            restarted = survivors.enter_context(contracts_server())
            wait_for_backend(restarted, env, log, key, pt)
            assert catalogue() == saved
        assert pt.poll() is not None and restarted.poll() is None
        assert catalogue() == saved
    for path in ("registry.sqlite", "events/events_hot.sqlite", "feed/feed.sqlite", "deployment.json"):
        assert (pt_dir / "storage" / path).is_file(), path
    assert (pt_dir / "logs").is_dir()
    for location in (root / "chain", contracts_dir):
        assert not (location / "storage").exists() and not (location / "logs").exists()
    assert not list(pt_dir.rglob("contracts.sqlite"))
    print(json.dumps({"split": True, "cross_routes_404": 6, "pt_execute_during_contracts_outage": True,
                      "contracts_after_pt_stop": True, "deployments_after_restart": len(saved),
                      "isolated_storage": True}), flush=True)


def run():
    if not __debug__:
        raise RuntimeError("Run the integration exercise with assertions enabled")
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mcp", type=Path, default=ROOT.parent / "mcp")
    parser.add_argument("--build", type=Path, default=ROOT / "build-agent")
    parser.add_argument("--events", action="store_true", help="Compare the universal feed with all local RPC logs")
    parser.add_argument("--split", action="store_true", help="Run separate PT and Contracts processes and check recovery")
    args = parser.parse_args()
    mcp = args.mcp.resolve(strict=True)
    build = args.build.resolve(strict=True)
    node = shutil.which("node")
    if not node:
        raise RuntimeError("Node is required for the local Hardhat fixture")
    with tempfile.TemporaryDirectory(prefix="native-mcp-") as home:
        # SQLite opens private storage without following symlinks.
        folder = Path(home).resolve(strict=True)
        home = str(folder)
        work = folder / "chain"
        binary = install_runtime(build, work)
        solc = build / ("solc-macos" if sys.platform == "darwin" else "solc-linux")
        env = {
            "PATH": os.environ["PATH"], "HOME": home, "TMPDIR": home, "LANG": "en_US.UTF-8",
            "PYTHONNOUSERSITE": "1", "PYTHONDONTWRITEBYTECODE": "1", "PYTHONPATH": str(mcp / "src"),
            "DCN_CONTRACTS_API_KEY": secrets.token_hex(32), "DCN_EVM_PROJECT": "local",
            "DCN_PT_CHAIN_ID": "31337", "DCN_EVM_CHAIN_ID": "31337", "DECENTRALISED_ART_TIMEOUT": "45",
            "DECENTRALISED_ART_ACCOUNT_ROOT": str(folder / "accounts"),
            "DECENTRALISED_ART_ARTIFACT_ROOT": str(folder / "artifacts"),
        }
        with child([node, str(Path(__file__).with_suffix(".mjs").resolve())], cwd=home, env=env,
                   stdin=subprocess.PIPE, stdout=subprocess.PIPE) as hardhat:
            with selectors.DefaultSelector() as selector:
                selector.register(hardhat.stdout, selectors.EVENT_READ)
                if not selector.select(timeout=20):
                    raise RuntimeError("Hardhat failed to start")
                url = hardhat.stdout.readline().strip()
            assert hardhat.poll() is None and request_rpc(url, "eth_chainId", []) == "0x7a69"
            assert "hardhat" in request_rpc(url, "web3_clientVersion", []).lower()
            with socket.socket() as probe, socket.socket() as second:
                probe.bind(("127.0.0.1", 0))
                port = probe.getsockname()[1]
                if args.split:
                    second.bind(("127.0.0.1", 0))
                contracts_port = second.getsockname()[1] if args.split else port
            origin = f"http://127.0.0.1:{port}"
            env.update(API_BASE=origin + "/chain", DCN_CONTRACTS_URL=f"http://127.0.0.1:{contracts_port}/chain/contracts")
            os.environ.clear()
            os.environ.update(env)
            os.chdir(home)
            sys.path.insert(0, str(mcp / "src"))
            from decentralised_art_mcp.accounts import create_local_account
            approver, deployer = Account.create(), Account.create()
            sender = create_local_account("audit_local")["address"]
            env.update(DCN_EVM_SENDER=sender, DCN_EVM_APPROVER=approver.address)
            os.environ.update(env)
            request_rpc(url, "hardhat_setBalance", [deployer.address, hex(10**20)])
            key = "0x" + deployer.key.hex().removeprefix("0x")
            server_env = {
                **env, "DCN_CONTRACTS_CHAIN_ID": "31337", "DCN_CONTRACTS_RPC": url,
                "DCN_CONTRACTS_DIR": str(folder / "contracts"), "DCN_CONTRACTS_POLL_MS": "1000",
                "DCN_COMPILER": "local", "DCN_COMPILER_ROOT": str(ROOT / "contracts"),
                "DCN_SOLC_30": str(solc.resolve(strict=True)), "DCN_NODE": node,
                "DCN_RELAY": "enabled", "DCN_TEST_DEPLOY_KEY": key,
            }
            if args.events:
                server_env.update(DCN_CONTRACTS_EVENTS="1", DCN_CONTRACTS_EVENT_POLL_MS="250")
            command = [
                str(binary), "--port", str(port), "--chain-local-source", "--chain-rpc", url,
                "--events-chain-id", "31337", "--chain-confirmations", "0", "--execute-block-tag", "latest",
                "--publish", "--publish-deploy", "--deployer-key-env", "DCN_TEST_DEPLOY_KEY",
                "--events-projector-ms", "100", "--chain-poll-ms", "100", "--auth-origin", origin,
            ]
            log = folder / "native.log"
            journal_root = folder / "contracts" / "journal"

            def exercise():
                anyio.run(test, env, mcp, url, approver)
                if args.events:
                    check_event_index(env, url)

            if args.split:
                journal_root = folder / "contracts-journal"
                server_env["DCN_JOURNAL_DIR"] = str(journal_root)
                with split_servers(command, contracts_port, env, server_env, log):
                    exercise()
            else:
                with log.open("w") as console, child(command, cwd=work, env=server_env, stdin=subprocess.DEVNULL,
                                                     stdout=console, stderr=subprocess.STDOUT) as proc:
                    wait_for_backend(proc, env, log, key)
                    exercise()
                    assert proc.poll() is None
            # Opening the disposable WAL database may recreate its sidecars.
            # Restrict queries to reads before checking it against the journal.
            db_path = (folder / "contracts" / "contracts.sqlite").resolve(strict=True)
            journal = (journal_root / ".dcn-local-31337.sqlite").resolve(strict=True)
            with contextlib.closing(sqlite3.connect(db_path)) as db:
                db.execute("ATTACH DATABASE ? AS guard", (str(journal),))
                db.execute("PRAGMA query_only=ON")
                assert db.execute("PRAGMA main.integrity_check").fetchall() == [("ok",)]
                assert db.execute("PRAGMA guard.integrity_check").fetchall() == [("ok",)]
                assert db.execute("PRAGMA main.foreign_key_check").fetchone() is None
                mined = db.execute("SELECT id,result FROM evm_outcomes WHERE state='mined' ORDER BY id").fetchall()
                mirrored = db.execute(
                    "SELECT id,result FROM guard.safe_evm_outcomes WHERE state='mined' ORDER BY id"
                ).fetchall()
                assert len(mined) == 5 and mirrored == mined
            print(json.dumps({"retained_mined": 5, "journal_integrity": "ok"}), flush=True)


async def test(env, mcp, url, approver):
    from decentralised_art_mcp import contract_approval, contract_records

    spec = importlib.util.spec_from_file_location("fixture", mcp / "scripts/test_contracts_local.py")
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)
    assert fixture.CHAIN == 31337
    fixture.RPC, fixture.SERVICE = url, env["DCN_CONTRACTS_URL"]
    server = StdioServerParameters(
        command=sys.executable,
        args=["-B", "-m", "decentralised_art_mcp.server", "stdio"],
        env=env,
        cwd=env["HOME"],
    )

    def rpc(name, args):
        return request_rpc(url, name, args)

    first_evm = anyio.Event()
    both_published = anyio.Event()
    after_health = anyio.Event()
    evm_blocks, pt_blocks = [], []
    signed = set()

    async def wait_for_publications():
        with anyio.fail_after(60):
            await both_published.wait()

    async def call(tool, **args):
        result = await session.call_tool("core." + tool, args)
        content = result.structuredContent
        assert content and content["ok"], (tool, str(content.get("error"))[:260] if content else "missing result")
        return content["data"]

    async def pt_test():
        await after_health.wait()
        account = await call("create_account", account_id="local_pt")
        assert account["address"] != owner.address
        rpc("hardhat_setBalance", [account["address"], hex(10**19)])

        async def publish(kind, name):
            settings = {
                "kind": kind, "name": name, "account_id": "local_pt", "chain_id": 31337,
                "record_path": f"pt/{name}.json", "max_fee_per_gas": 10**11, "max_total_fee": 10**18,
            }
            mined = await call("publish_entity", **settings)
            assert mined["status"] == "mined"
            receipt = rpc("eth_getTransactionReceipt", [mined["tx_hash"]])
            assert receipt["status"] == "0x1" and receipt["from"].lower() == account["address"].lower()
            assert int(receipt["blockNumber"], 16) == mined["block_number"]
            assert (await call("publish_entity", **settings))["tx_hash"] == mined["tx_hash"]
            pt_blocks.append(mined["block_number"])
            print(json.dumps({"pt_publish": kind, "block": mined["block_number"],
                              "tx": mined["tx_hash"], "replayed": True}), flush=True)

        await call("list_formats", limit=5)
        nonce = await call("get_nonce", address=account["address"])
        assert nonce.get("message") and nonce.get("nonce")
        assert env["API_BASE"].split("/")[2] in nonce["message"]
        stream = await call("get_feed_stream_replay", since_seq=0, limit=4, timeout=4)
        assert stream["meta"]["requested_since_seq"] == 0
        assert any(c.startswith("min_available_seq=") for c in stream["comments"])
        print(json.dumps({"pt_sse": "stream_meta", "pt_nonce": True}), flush=True)

        name = "local_add"
        draft = await call("create_transformation", account_id="local_pt",
                           payload={"name": name, "sol_src": "return x + args[0];"})
        assert draft["name"] == name and draft["args_count"] == 1
        for _ in range(20):
            if (await call("transformation_exists", name=name))["exists"]:
                break
            await anyio.sleep(.1)
        else:
            raise AssertionError("No transformation after projection")

        connector = await call("create_connector", account_id="local_pt", payload={
            "name": "local_line", "dimensions": [{"transformations": [{"name": name, "args": [3]}]}],
        })
        assert connector["name"] == "local_line"
        address = account["address"].lower().removeprefix("0x")
        assert connector["owner"].lower().removeprefix("0x") == address
        for _ in range(20):
            if (await call("connector_exists", name="local_line"))["exists"]:
                break
            await anyio.sleep(.1)
        else:
            raise AssertionError("No connector after projection")
        actual = await call("get_connector", name="local_line")
        assert actual["owner"].lower().removeprefix("0x") == address
        result = await call("simulate_connector", connector_name="local_line", particles_count=4)
        assert result["execution_mode"] == "simulation"
        print(json.dumps({"pt_draft": True, "pt_auth": True, "pt_result": result}), flush=True)
        assert result["particles"] == [{"data": [0, 3, 6, 9], "path": "/local_line:0"}]
        with anyio.fail_after(60):
            await first_evm.wait()
        await publish("transformation", name)
        await publish("connector", "local_line")
        assert int(rpc("eth_getTransactionCount", [account["address"], "latest"]), 16) == 2

        execute = await call("execute_connector", connector_name="local_line", particles_count=4)
        assert execute["execution_mode"] == "chain" and execute["particles"] == result["particles"]
        block = hex(execute["block_number"])
        assert rpc("eth_getBlockByNumber", [block, False])["hash"] == execute["block_hash"]
        for field in ("runner", "registry"):
            assert rpc("eth_getCode", [execute[field], block]) != "0x"
        print(json.dumps({"pt_execute": execute}), flush=True)
        both_published.set()

    class Wire:
        """Route the MCP checkout's EVM assertions through the same stdio session as PT."""
        def invoke(self, name, params):
            assert name.startswith("core.evm_")
            args = dict(params)
            if name == "core.evm_send":
                args["account_id"] = "audit_local"
                digest = args["proposal_id"]
                # The disposable approver signs the exact locally stored proposal.
                # Its key never enters the MCP process or the backend environment.
                if digest not in signed:
                    record = contract_records.load("proposals", digest)
                    assert record["base_url"] == env["DCN_CONTRACTS_URL"]
                    assert record["intent"]["chain_id"] == 31337
                    text = contract_approval.message(digest, record)
                    signature = approver.sign_message(encode_defunct(text=text)).signature.hex()
                    contract_records.install_approval(digest, "0x" + signature.removeprefix("0x"))
                    signed.add(digest)
            if name == "core.evm_prepare" and args.get("method") == "perform(address)":
                anyio.from_thread.run(wait_for_publications)
            out = anyio.from_thread.run(session.call_tool, name, args)
            if name == "core.evm_health":
                anyio.from_thread.run_sync(after_health.set)
            reply = out.structuredContent
            if name == "core.evm_confirm" and reply.get("ok") and reply["data"].get("status") == "mined":
                evm_blocks.append(reply["data"]["block_number"])
                anyio.from_thread.run_sync(first_evm.set)
            return reply

    async with stdio_client(server) as (reader, writer), ClientSession(reader, writer) as session:
        with anyio.fail_after(180):
            await session.initialize()
            tools = []
            page = await session.list_tools()
            while True:
                tools.extend(t.name for t in page.tools)
                if not page.nextCursor:
                    break
                page = await session.list_tools(params=proto.PaginatedRequestParams(cursor=page.nextCursor))
            count = sum(t.startswith("core.evm_") for t in tools)
            print(json.dumps({"stdio": True, "advertised": len(tools), "evm": count}), flush=True)
            demand_tools = {"core.evm_demand", "core.evm_demand_start", "core.evm_demand_status"}
            assert count == 26 and demand_tools.issubset(tools)
            assert {"core.evm_dependencies", "core.evm_observations"}.issubset(tools)
            acc = await call("create_account", account_id="audit_local")
            owner = types.SimpleNamespace(address=acc["address"])
            assert owner.address == env["DCN_EVM_SENDER"]
            rpc("hardhat_setBalance", [owner.address, hex(10**19)])
            fixture.build_registries = lambda: (Wire(), None)
            async with anyio.create_task_group() as group:
                group.start_soon(pt_test)
                await anyio.to_thread.run_sync(fixture.exercise, owner)
            assert len(evm_blocks) == len(signed) == 5
            assert evm_blocks[0] < pt_blocks[0] < pt_blocks[1] < evm_blocks[-1]
            assert int(rpc("eth_getTransactionCount", [owner.address, "latest"]), 16) == 5
            print(json.dumps({"evm_mined_blocks": evm_blocks}), flush=True)
            again = await call("simulate_connector", connector_name="local_line", particles_count=4)
            assert again["particles"] == [{"data": [0, 3, 6, 9], "path": "/local_line:0"}]


if __name__ == "__main__":
    run()
