#!/usr/bin/env python3
"""Run the locally built C++ backend on mainnet, exclusively for on-demand reads."""
import argparse
from contextlib import contextmanager, ExitStack
import fcntl
import http.client
import json
import os
from pathlib import Path
import secrets
import shutil
import signal
import sqlite3
import socket
import subprocess
import sys
import tempfile
import time

from dcn_bridge import PROVIDERS, bridge, fetch, key_for

ROOT = Path(__file__).resolve().parents[2]
CREDENTIALS = Path.home() / ".config" / "dcn-local" / "mainnet-free"
STATE = CREDENTIALS / "state"
GENESIS = "0xd4e56740f876aef8c010b86a40d5f56745a118d0906a34e69aec8c0db1cb8fa3"
PROJECT = "local-free"
# A budget unit covers up to 40 Validation Cloud CU or a single Chainnodes read.
BUDGET = dict(default_cu=1, daily_cu=30000, monthly_cu=900000, methods={'trace_filter': 2, 'trace_block': 2})
PORT = 18745


def credentials():
    keys = {}
    for provider in PROVIDERS:
        file = CREDENTIALS / (provider + ".key")
        if (not file.is_file() or file.is_symlink() or file.stat().st_mode & 0o077 or
                file.stat().st_uid != os.getuid() or CREDENTIALS.stat().st_mode & 0o077):
            raise RuntimeError(f"Brak prywatnego pliku {file} z uprawnieniami 600.")
        keys[provider] = key_for(provider, file.read_text())
    return keys


def config(home, state, port, local_key, primary, control):
    grant = dict(secret="DCN_KEY_LOCAL", scopes=["read", "follow"])
    project = dict(project=PROJECT, port=port, senders=[], access=[grant])
    return dict(
        HOME=str(home), TMPDIR=str(home), PATH="/usr/bin:/bin",
        DCN_CONTRACTS_DIR=str(state / "db"), DCN_CONTRACTS_CHAIN_ID="1",
        DCN_PROJECT=PROJECT, DCN_KEY_LOCAL=local_key,
        DCN_PROJECTS=json.dumps(dict(chain_id=1, projects=[project], pt_senders=[])),
        DCN_CONTRACTS_ON_DEMAND="1", DCN_CONTRACTS_POLL_MS="0", DCN_CONTRACTS_EVENTS="0",
        DCN_CONTRACTS_CONFIRMATIONS="12", DCN_RELAY="off", DCN_COMPILER="off",
        DCN_TRACE_PROFILE=json.dumps(dict(format="receipts-v1", genesis=GENESIS)),
        DCN_CONTRACTS_RPC=primary, DCN_REFERENCE_RPC=control, DCN_RPC_BUDGET=json.dumps(BUDGET))


def usage():
    db = STATE / "db" / PROJECT / "rpc-budget.sqlite"
    if not db.is_file():
        raise RuntimeError("Profil nie ma jeszcze zapisanego użycia.")
    # A stopped WAL database may have neither -wal nor -shm. Only use immutable access
    # when holding the launcher's shared lock, with no pending WAL.
    with ExitStack() as stack:
        lock = stack.enter_context((STATE / "run.lock").open("rb"))
        uri = db.as_uri() + "?mode=ro"
        try:
            fcntl.flock(lock, fcntl.LOCK_SH | fcntl.LOCK_NB)
            if not Path(str(db) + "-wal").exists():
                uri = db.as_uri() + "?immutable=1"
        except BlockingIOError:
            pass
        conn = sqlite3.connect(uri, uri=True)
        stack.callback(conn.close)
        daily, monthly, calls, rejected = conn.execute("""
            SELECT COALESCE(SUM(CASE WHEN day=date('now') THEN cu ELSE 0 END), 0),
                   COALESCE(SUM(cu),0), COALESCE(SUM(calls),0), COALESCE(SUM(rejected),0)
            FROM rpc_usage WHERE substr(day,1,7)=strftime('%Y-%m','now')
        """).fetchone()
    print(f"Budżet lokalny (UTC) · dziś {daily}/{BUDGET['daily_cu']} · w miesiącu {monthly}/{BUDGET['monthly_cu']}")
    print(f"Wywołania w miesiącu {calls} · odrzucone przez limit {rejected}")


class RetryableRead(RuntimeError):
    """Retry the whole read via the native budget, never at the HTTPS layer."""


def rpc_api(port, token, path, body=None):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=100)
    headers = {"X-DCN-Project": PROJECT, "X-DCN-Contracts-Key": token, "Content-Type": "application/json"}
    try:
        connection.request("POST" if body else "GET", "/chain/contracts/" + path,
                           json.dumps(body) if body else None, headers)
        res = connection.getresponse()
        value = json.loads(res.read())
        if res.status != 200:
            code = value.get("code", "api_error")
            error = f"HTTP {res.status} ({code})"
            if code in ("node_unavailable", "provider_disagreement") or (
                    code == "rpc_rejected" and value.get("message", "").endswith("provider returned HTTP 504")):
                raise RetryableRead(error)
            raise RuntimeError(error)
        return value
    finally:
        connection.close()


def runtime(home):
    build = ROOT / "build-agent"
    binaries = home / "bin"
    binaries.mkdir()
    for path in [build / "DecentralisedArtServer", build / "build_timestamp", *build.glob("libevmone*"),
                 *build.glob("solc-*")]:
        if path.is_file():
            shutil.copy2(path, binaries / path.name)
    for name in ("pt", "resources"):
        (home / name).symlink_to((build / name).resolve(strict=True), target_is_directory=True)
    return binaries / "DecentralisedArtServer"


@contextmanager
def server(state, keys, port, transport=fetch):
    state = state.resolve()
    state.mkdir(parents=True, mode=0o700, exist_ok=True)
    if state.stat().st_mode & 0o077:
        raise RuntimeError("Katalog lokalny DCN musi mieć uprawnienia 700.")
    if state == STATE.resolve() and (state / "established").exists() and not (
            state / "db" / PROJECT / "rpc-budget.sqlite").is_file():
        raise RuntimeError("Brak historii zużycia RPC. Uruchomienie zatrzymane.")
    with ExitStack() as stack:
        lock = stack.enter_context((state / "run.lock").open("a"))
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        with socket.socket() as test:
            test.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            test.bind(("127.0.0.1", port))
            test.listen(1)
            port = test.getsockname()[1]
        home = Path(stack.enter_context(tempfile.TemporaryDirectory(dir=state)))
        binary = runtime(home)
        urls = [stack.enter_context(bridge(p, keys[p], transport)) for p in ('VALIDATION_CLOUD', 'CHAINNODES')]
        token = secrets.token_urlsafe(32)
        env = config(home, state, port, token, *urls)
        access = state / "client.json"
        def client(path, body=None):
            return rpc_api(port, token, path, body)

        proc = subprocess.Popen([binary, "--port", str(port), "--events-chain-id", "1"],
                                cwd=home, env=env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 70
            while proc.poll() is None and time.monotonic() < deadline:
                try:
                    if client("health").get("chain_id") == 1:
                        break
                except (ConnectionError, http.client.HTTPException):
                    pass
                time.sleep(.15)
            else:
                raise RuntimeError("Lokalny backend C++ nie uruchomił się.")
            with tempfile.NamedTemporaryFile(mode="w", dir=state, delete=False) as fd:
                json.dump(dict(port=port, project=PROJECT, token=token), fd)
            os.replace(fd.name, access)
            (state / "established").touch(mode=0o600)
            yield client
        finally:
            access.unlink(missing_ok=True)
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(12)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def verify(client):
    first, last = 26679958, 26680204
    incoming = "0x1642634c8cb1c9f1b84c9a1a08534f8c3f4e89f8"
    outgoing = "0xc2803bb723a726c269e1ea58985b6166cc7297d1"

    def probe(method, **params):
        query = dict(chain_id=1, method=method, limit=500, refresh=True, **params)
        for attempt in range(3):
            try:
                result = client("demand", query)
                break
            except RetryableRead as err:
                if attempt == 2:
                    raise
                print(f"Ponawiam odczyt przez serwer z aktywnym budżetem ({err}).", flush=True)
                time.sleep(2 + attempt)
        if not result["checked"] or result["cache_hit"] or result["source"] != method or result["next_cursor"]:
            raise RuntimeError(f"Niepotwierdzone źródło danych dla {method}")
        print(method, params.get("direction", "block"), len(result["items"]), flush=True)
        return result["items"]

    block = probe("trace_block", height=first)
    received = probe("trace_filter", from_block=first, to_block=first+2, address=incoming, direction="in")
    sent = probe("trace_filter", height=last, address=outgoing, direction="out")
    def identities(rows):
        return [(r["tx_hash"], r["trace_address"], r["from"], r["to"], r["op"]) for r in rows]

    if (len(block), len(received), len(sent)) != (241, 133, 94):
        raise RuntimeError("Wynik różni się od lokalnych wzorców 241/133/94. Sprawdź pokrycie i paginację.")
    if (identities(r for r in block if r["to"] == incoming) !=
            identities(r for r in received if r["height"] == first)):
        raise RuntimeError("Niezgodne wyniki trace_filter i trace_block dla tego samego adresu.")
    print("Zgodne z próbką. Test nie gwarantuje kompletności innych bloków.")


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--usage", action="store_true", help="Pokaż lokalne liczniki bez użycia sieci.")
    mode.add_argument("--check", action="store_true", help="Sprawdź trzy próbki mainnet i zakończ.")
    args = parser.parse_args()
    if args.usage:
        usage()
        return

    def stop(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, stop)
    with server(STATE, credentials(), PORT) as client:
        if args.check:
            verify(client)
            return
        print(f"Ethereum mainnet · http://127.0.0.1:{PORT}/chain/contracts/demand", flush=True)
        print(f"Dostęp lokalny w {STATE / 'client.json'}. Ctrl+C zatrzymuje serwer.", flush=True)
        while True:
            time.sleep(15)
            client("health")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
    except (RuntimeError, ValueError, OSError, sqlite3.Error, http.client.HTTPException) as exc:
        sys.exit(f"DCN – {exc}")
