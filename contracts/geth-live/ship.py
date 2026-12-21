#!/usr/bin/env python3
"""Ship Geth's atomic block files to one local DCN instance (POSIX).

Run with DCN_LIVE_KEY in the environment. The spool must be a private directory.
A pending file is retried after a restart, even if a POST succeeded before a crash.
For a reorg, move the desired file from orphaned/ or sent/ back into the inbox.
Rotate the archive directories according to the operator's retention policy.
"""

import argparse
import contextlib
import fcntl
import http.client
import json
import os
import re
import stat
import sys
import time

NAME = re.compile(r"0x[0-9a-f]{64}\.json")
MAX_BYTES = 2 * 1024 * 1024
DIRECTORY = os.O_DIRECTORY | os.O_RDONLY | os.O_NOFOLLOW


@contextlib.contextmanager
def directories(path):
    # Hold descriptors across claims and moves. An active writer can publish
    # another file at the same name without changing the in-flight delivery.
    with contextlib.ExitStack() as stack:
        root = os.open(path, DIRECTORY)
        stack.callback(os.close, root)
        fcntl.flock(root, fcntl.LOCK_EX | fcntl.LOCK_NB)
        dirs = {"inbox": root}
        for folder in ("pending", "sent", "rejected", "orphaned"):
            try:
                os.mkdir(folder, mode=0o700, dir_fd=root)
            except FileExistsError:
                pass
            dirs[folder] = os.open(folder, DIRECTORY, dir_fd=root)
            stack.callback(os.close, dirs[folder])
        yield dirs


def load_block(directory, name):
    info = os.stat(name, dir_fd=directory, follow_symlinks=False)
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_size > MAX_BYTES:
        raise ValueError("Invalid block file")
    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
    with os.fdopen(fd, "rb") as stream:
        if not os.path.samestat(info, os.fstat(fd)):
            raise ValueError("Block file changed during claim")
        raw = stream.read(MAX_BYTES + 1)
    if len(raw) != info.st_size:
        raise ValueError("Unexpected block size")
    block = json.loads(raw.decode("utf-8"))
    if (not isinstance(block, dict) or block.get("version") != 1
            or block.get("hash") != name[:-5]
            or block.get("source") not in ("geth_live", "geth_replay")
            or type(block.get("chain_id")) is not int or type(block.get("height")) is not int
            or not isinstance(block.get("transactions"), list)):
        raise ValueError("Unexpected block envelope")
    return raw, block


def post(port, project, secret, raw):
    # A direct socket ignores proxy settings and never follows redirects.
    headers = {"Content-Type": "application/json", "X-DCN-Project": project,
               "X-DCN-Contracts-Key": secret}
    with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=30)) as conn:
        conn.request("POST", "/chain/contracts/live-calls", body=raw, headers=headers)
        response = conn.getresponse()
        data = response.read(65537)
        try:
            body = json.loads(data) if len(data) <= 65536 else None
        except (ValueError, RecursionError):
            body = None
        return response.status, body if isinstance(body, dict) else {}


def disposition(block, status, reply):
    if status == 200:
        if (all(reply.get(k) == block[k] for k in ("chain_id", "height", "hash", "source"))
                and type(reply.get("covered_transactions")) is int
                and reply["covered_transactions"] >= len(block["transactions"])):
            return "sent"
        return "retry"
    if status == 409:
        code = reply.get("code")
        if code == "live_block_pending":
            return "pending"
        if code == "live_block_mismatch":
            return "orphaned"
        if code in ("live_receipt_mismatch", "live_conflict"):
            return "rejected"
    if status in (400, 413, 422):
        return "rejected"
    if status in (401, 403, 404, 405) or 300 <= status < 400:
        return "config_error"
    return "retry"


def scan(dirs, send):
    counts = dict(sent=0, pending=0, orphaned=0, rejected=0, retry=0, config_error=0)
    inbox, pending = dirs["inbox"], dirs["pending"]
    claimed = set(os.listdir(pending))
    names = sorted(n for n in claimed.union(os.listdir(inbox)) if NAME.fullmatch(n))
    for name in names:
        if name not in claimed:
            os.replace(name, name, src_dir_fd=inbox, dst_dir_fd=pending)
        try:
            raw, block = load_block(pending, name)
        except (ValueError, RecursionError):
            outcome = "rejected"
        else:
            try:
                outcome = disposition(block, *send(raw))
            except (OSError, http.client.HTTPException):
                outcome = "retry"
        counts[outcome] += 1
        if outcome in ("retry", "config_error"):
            break
        if outcome != "pending":
            os.replace(name, name, src_dir_fd=pending, dst_dir_fd=dirs[outcome])
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spool", required=True, type=os.path.abspath)
    parser.add_argument("--port", required=True, type=int)
    parser.add_argument("--project", required=True)
    parser.add_argument("--once", action="store_true", help="Exit 0 delivered, 2 pending, 1 error")
    args = parser.parse_args()
    secret = os.environ.get("DCN_LIVE_KEY", "")
    if not re.fullmatch(r"[!-~]{24,256}", secret):
        parser.error("Set DCN_LIVE_KEY to the local admin credential")
    if not 1 <= args.port <= 65535 or not re.fullmatch(r"[A-Za-z0-9_-]{1,48}", args.project):
        parser.error("Invalid port or project")

    def send(raw):
        time.sleep(0.25)
        return post(args.port, args.project, secret, raw)

    delay = 5
    with directories(args.spool) as dirs:
        while True:
            result = scan(dirs, send)
            print(json.dumps(result), flush=True)
            if result["config_error"]:
                return 1
            if args.once:
                if result["orphaned"] or result["rejected"]:
                    return 1
                return 2 if result["pending"] or result["retry"] else 0
            delay = min(60, delay * 2) if result["retry"] else 5
            time.sleep(delay)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except OSError as exc:
        sys.exit(f"Spool failure ({type(exc).__name__})")
