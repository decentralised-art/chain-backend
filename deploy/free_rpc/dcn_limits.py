"""Shared account policy for the two local, read-only Ethereum transports."""
import os
from pathlib import Path
import sqlite3

# Charge the largest allowed method unless a lower method-specific price is known.
POLICY = {
    "VC": dict(daily_cu=1250000, monthly_cu=40000000, client_daily_cu=1200000,
               client_monthly_cu=39000000, default_cu=80, reserve_cu=290,
               methods={"eth_chainId": 10, "eth_getBlockByNumber": 40,
                        "trace_block": 80, "trace_filter": 80, "eth_getLogs": 80}),
    "CN": dict(daily_cu=320000, monthly_cu=10000000, client_daily_cu=310000,
               client_monthly_cu=9500000, default_cu=1, reserve_cu=6),
}


def private_dir(folder):
    folder = Path(folder)
    folder.mkdir(mode=0o700, parents=True, exist_ok=True)
    if folder.is_symlink() or folder.stat().st_uid != os.getuid() or folder.stat().st_mode & 0o077:
        raise RuntimeError("Katalog liczników musi być prywatny (700).")
    return folder.resolve()


def guard_path(folder):
    folder = Path(folder)
    return folder.parent / "guard" / (folder.name + ".pin")


def ledger(folder, events=False, floors=None):
    folder = private_dir(folder)
    path = folder / "rpc-accounts.sqlite"
    established = folder / "established"
    guard = guard_path(folder)
    private_dir(guard.parent)
    if Path(str(path) + ".pin").exists():
        raise RuntimeError("Wymagana migracja pliku kontrolnego przy zatrzymanych procesach RPC.")
    if established.exists() and not (path.is_file() and guard.is_file()):
        raise RuntimeError("Brak historii zużycia RPC. Uruchomienie zatrzymane.")
    return dict(path=str(path), guard_path=str(guard), providers=POLICY, initialize=not established.exists(),
                primary="CN" if events else "VC", reference="VC" if events else "CN",
                floors=floors or {})


def usage(folder):
    path = Path(folder) / "rpc-accounts.sqlite"
    guard = guard_path(folder)
    if not path.is_file() or not guard.is_file() or guard.is_symlink() or path.is_symlink():
        raise RuntimeError("Brak wspólnej historii zużycia RPC.")
    conn = sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)
    try:
        conn.execute("ATTACH DATABASE ? AS pin", (guard.as_uri()+"?mode=ro",))
        conn.execute("BEGIN")
        if not conn.execute("SELECT 1 FROM rpc_policy a JOIN pin.rpc_guard b USING(instance,sequence)").fetchone():
            raise RuntimeError("Niespójna historia zużycia RPC.")
        result = {}
        for provider, cap in POLICY.items():
            today, month, rejected = conn.execute("""
                SELECT coalesce(sum(cu) FILTER(WHERE day=date('now')),0),
                       coalesce(sum(cu),0),coalesce(sum(rejected),0)
                FROM rpc_account_usage
                WHERE provider=? AND substr(day,1,7)=strftime('%Y-%m','now')
            """, (provider,)).fetchone()
            result[provider] = dict(day=today,month=month,rejected=rejected,
                                    day_cap=cap["daily_cu"],month_cap=cap["monthly_cu"])
        return result
    finally:
        conn.close()
