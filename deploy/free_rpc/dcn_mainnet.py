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

import dcn_limits
from dcn_bridge import PROVIDERS, bridge, fetch, key_for

ROOT = Path(__file__).resolve().parents[2]
CREDENTIALS = Path.home() / ".config" / "dcn-local" / "mainnet-free"
STATE = CREDENTIALS / "state"
ACCOUNTING = CREDENTIALS / "accounting"
GENESIS = "0xd4e56740f876aef8c010b86a40d5f56745a118d0906a34e69aec8c0db1cb8fa3"
PROJECT = "local-free"
# A budget unit covers up to 40 Validation Cloud CU or a single Chainnodes read.
BUDGET = dict(default_cu=1, daily_cu=30000, monthly_cu=900000, methods={method: 2 for method in (
    "trace_filter", "trace_block", "eth_getCode", "eth_getStorageAt", "eth_call"
)})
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
    grant = dict(secret="DCN_KEY_LOCAL", scopes=["read", "follow"], client="reader")
    project = dict(project=PROJECT, port=port, senders=[], access=[grant])
    return dict(
        HOME=str(home), TMPDIR=str(home), PATH="/usr/bin:/bin",
        DCN_CONTRACTS_DIR=str(state / "db"), DCN_CONTRACTS_CHAIN_ID="1",
        DCN_PROJECT=PROJECT, DCN_KEY_LOCAL=local_key,
        DCN_PROJECTS=json.dumps(dict(chain_id=1, projects=[project], pt_senders=[])),
        DCN_CONTRACTS_ON_DEMAND="1", DCN_CONTRACTS_POLL_MS="0", DCN_CONTRACTS_EVENTS="0",
        DCN_CONTRACTS_CONFIRMATIONS="12", DCN_RELAY="off", DCN_COMPILER="off",
        DCN_TRACE_PROFILE=json.dumps(dict(format="receipts-v1", genesis=GENESIS, probe_height=26679958)),
        DCN_CONTRACTS_RPC=primary, DCN_REFERENCE_RPC=control)


def usage():
    for provider, counters in dcn_limits.usage(ACCOUNTING).items():
        name = "Validation Cloud CU" if provider == "VC" else "Chainnodes RPC"
        print(f"{name} · dziś UTC {counters['day']}/{counters['day_cap']} · "
              f"miesiąc {counters['month']}/{counters['month_cap']} · odrzucone {counters['rejected']}")


class Busy(RuntimeError):
    """The monitor encountered a temporary admission limit."""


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
        if res.status not in (200, 202):
            code = value.get("code", "api_error")
            error = f"HTTP {res.status} ({code})"
            if res.status == 429 and code == "busy":
                raise Busy(error)
            if code in ("node_unavailable", "rpc_timeout"):
                raise RetryableRead(error)
            raise RuntimeError(error)
        return value
    finally:
        connection.close()


def runtime(home):
    package = os.environ.get("DCN_RELEASE_ROOT")
    if package:
        # The combined test process stores PT files next to its executable.
        # Each replay gets a disposable runtime, separate from the verified package.
        release = Path(package).resolve(strict=True)
        for directory in ("bin", "lib", "pt", "resources"):
            if directory == "lib" and not (release / directory).exists():
                continue
            shutil.copytree(release / directory, home / directory)
        return home / "bin" / "DecentralisedArtServer"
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
def server(state, keys, port, transport=fetch, *, accounting=None, floors=None,
           event_from=None, event_poll_ms=60000, aggregate=None, quality=False):
    state = state.resolve()
    state.mkdir(parents=True, mode=0o700, exist_ok=True)
    if state.stat().st_mode & 0o077:
        raise RuntimeError("Katalog lokalny DCN musi mieć uprawnienia 700.")
    if transport is fetch and accounting is not None:
        raise RuntimeError("Wymagana wspólna historia dla rzeczywistych RPC.")
    accounting = ACCOUNTING if accounting is None else accounting
    if (state / "accounted").exists() and not (accounting / "established").is_file():
        raise RuntimeError("Brak historii rachunków. Uruchomienie zatrzymane.")
    baseline = STATE if accounting == ACCOUNTING else state
    if not (accounting / "established").exists() and (
            (baseline / "established").exists() or
            (baseline / "db" / PROJECT / "rpc-budget.sqlite").exists()):
        if not all({"day_cu", "month_cu"} <= (floors or {}).get(name, {}).keys()
                   for name in dcn_limits.POLICY):
            raise RuntimeError("Wymagane uzgodnienie istniejących kont przez --usage-floor.")
    events = event_from is not None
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
        providers = ("CHAINNODES", "VALIDATION_CLOUD") if events else ("VALIDATION_CLOUD", "CHAINNODES")
        urls = [stack.enter_context(bridge(p, keys[p], transport, logs=events, quality=quality)) for p in providers]
        token = secrets.token_urlsafe(32)
        monitor = secrets.token_urlsafe(32)
        env = config(home, state, port, token, *urls)
        # Keep the pre-existing local journal path. Starting PT here would compile
        # unrelated contracts and contend with its own separate service.
        env.update(DCN_SERVICE_MODE="contracts", DCN_JOURNAL_DIR=str(state / "db" / PROJECT / "journal"))
        inventory = json.loads(env["DCN_PROJECTS"])
        inventory["projects"][0]["access"].append(
            dict(secret="DCN_KEY_SUPERVISOR", scopes=["monitor"], client="monitor"))
        env.update(DCN_KEY_SUPERVISOR=monitor, DCN_PROJECTS=json.dumps(inventory),
                   DCN_RPC_ACCOUNTS=json.dumps(dcn_limits.ledger(accounting, events, floors)))
        if aggregate is not None:
            env["DCN_RPC_BUDGET"] = json.dumps(aggregate)
        if events:
            env.update(DCN_CONTRACTS_ON_DEMAND="0", DCN_CONTRACTS_EVENTS="1",
                       DCN_CONTRACTS_EVENT_FROM=str(event_from), DCN_CONTRACTS_INDEX_FROM=str(event_from),
                       DCN_CONTRACTS_EVENT_POLL_MS=str(event_poll_ms), DCN_CONTRACTS_EVENT_BATCH="12",
                       DCN_CONTRACTS_EVENT_KEEP_BLOCKS="7200")
        access = state / "client.json"
        def client(path, body=None):
            return rpc_api(port, token, path, body)

        def inspect(path="health"):
            return rpc_api(port, monitor, path)
        client.monitor = inspect

        proc = subprocess.Popen([binary, "--port", str(port), "--events-chain-id", "1"],
                                cwd=home, env=env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 70
            while proc.poll() is None and time.monotonic() < deadline:
                try:
                    if inspect().get("chain_id") == 1:
                        break
                except (ConnectionError, http.client.HTTPException):
                    pass
                time.sleep(.15)
            else:
                raise RuntimeError("Lokalny backend C++ nie uruchomił się.")
            with tempfile.NamedTemporaryFile(mode="w", dir=state, delete=False) as fd:
                json.dump(dict(port=port, project=PROJECT, token=token), fd)
            os.replace(fd.name, access)
            (accounting / "established").touch(mode=0o600)
            (state / "accounted").touch(mode=0o600)
            (state / "established").touch(mode=0o600)
            client.running = lambda: proc.poll() is None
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


def verify(client, *, quality=False):
    first, last = 26679958, 26680204
    incoming = "0x1642634c8cb1c9f1b84c9a1a08534f8c3f4e89f8"
    outgoing = "0xc2803bb723a726c269e1ea58985b6166cc7297d1"

    def probe(method, **params):
        query = {"chain_id": 1, "method": method, "limit": 500, "refresh": True, "async": False, **params}
        if quality:
            query["verify_traces"] = True
        for attempt in range(3):
            try:
                result = client("demand", query)
                break
            except RetryableRead as err:
                if attempt == 2:
                    raise
                print(f"Ponawiam odczyt przez serwer z aktywnym budżetem ({err}).", flush=True)
                time.sleep(2 + attempt)
        if quality and result.get("trace_verification") != "dual":
            raise RuntimeError(f"Brak porównania raportów dla {method}")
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


def supervise(client, *, wait=time.sleep, report=None):
    failures = 0
    while not wait(15):
        if not client.running():
            raise RuntimeError("Proces serwera zakończył pracę.")
        try:
            if client.monitor().get("chain_id") != 1:
                raise RuntimeError("Nieprawidłowa sieć monitora.")
            failures = 0
            status = "ok"
        except Busy:
            status = "busy"
        except (OSError, http.client.HTTPException):
            failures += 1
            if failures >= 4:
                raise
            status = "transient"
        if report:
            report(status)


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--usage", action="store_true", help="Pokaż lokalne liczniki bez użycia sieci.")
    mode.add_argument("--check", action="store_true", help="Sprawdź trzy próbki mainnet i zakończ.")
    parser.add_argument("--quality", action="store_true",
                        help="Zezwól na porównanie śladów i historyczne odczyty proxy. W trybie --check porównaj ślady.")
    parser.add_argument("--usage-floor", nargs=4, type=int,
                        metavar=("VC_DAY", "VC_MONTH", "CN_DAY", "CN_MONTH"),
                        help="Podnieś lokalne liczniki do co najmniej wartości z paneli, bez obniżania salda.")
    args = parser.parse_args()
    floors = {}
    if args.usage_floor is not None:
        if args.usage or min(args.usage_floor) < 0:
            parser.error("Podaj liczniki nieujemne przy starcie serwera.")
        vd, vm, cd, cm = args.usage_floor
        floors = dict(VC=dict(day_cu=vd, month_cu=vm), CN=dict(day_cu=cd, month_cu=cm))
    if args.usage:
        usage()
        return

    def stop(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, stop)
    with server(STATE, credentials(), PORT, floors=floors, quality=args.quality) as client:
        if args.check:
            verify(client, quality=args.quality)
            return
        print(f"Ethereum mainnet · http://127.0.0.1:{PORT}/chain/contracts/demand", flush=True)
        print(f"Dostęp lokalny w {STATE / 'client.json'}. Ctrl+C zatrzymuje serwer.", flush=True)
        supervise(client)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
    except (RuntimeError, ValueError, OSError, sqlite3.Error, http.client.HTTPException) as exc:
        sys.exit(f"DCN – {exc}")
