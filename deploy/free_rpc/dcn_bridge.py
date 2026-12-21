"""Read-only loopback transports for the DCN Contracts mainnet index."""
import http.client
import json
import re
import secrets
import threading
import time
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# Provider tokens are single path segments, never URLs supplied to a transport.
PROVIDERS = {
    "CHAINNODES": ("mainnet.chainnodes.org", "/"),
    "VALIDATION_CLOUD": ("mainnet.ethereum.validationcloud.io", "/v1/"),
}
READS = {"eth_chainId", "eth_getBlockByNumber"}
TRACES = {"trace_block", "trace_filter"}
MAX_REPLY = 30_000_000


def key_for(provider, value):
    host, path = PROVIDERS[provider]
    key = value.strip().removeprefix("https://" + host + path)
    if not re.fullmatch(r"[a-zA-Z0-9._~-]{8,512}", key) or key.strip(".") == "":
        raise ValueError(f"Niepoprawny klucz lub adres RPC dla {provider}.")
    return key


def fetch(provider, key, payload):
    host, path = PROVIDERS[provider]
    conn = http.client.HTTPSConnection(host, timeout=12)
    try:
        conn.request("POST", path + key_for(provider, key), payload, {"Content-Type": "application/json"})
        response = conn.getresponse()
        if response.status != 200:
            raise OSError("HTTP " + str(response.status))
        data = response.read(MAX_REPLY + 1)
        if len(data) > MAX_REPLY:
            raise OSError("response limit")
        return json.loads(data)
    finally:
        conn.close()


class Upstream:
    def __init__(self, provider, key, transport):
        self.provider, self.key, self.transport = provider, key_for(provider, key), transport
        self.lock = threading.Lock()
        self.next_call = 0

    def request(self, obj):
        method = obj["method"]
        if (obj.get("jsonrpc") != "2.0" or not isinstance(obj.get("params"), list)
                or not (method in READS or (self.provider == "VALIDATION_CLOUD" and method in TRACES))):
            raise ValueError("RPC method denied")
        # Forward exactly one request. Re-encode so duplicate JSON fields and batches cannot bypass the list.
        payload = json.dumps({k: obj[k] for k in ("method", "id", "params", "jsonrpc")}).encode()
        with self.lock:
            time.sleep(max(0, self.next_call - time.monotonic()))
            self.next_call = time.monotonic() + 0.065
        reply = self.transport(self.provider, self.key, payload)
        if reply.get("jsonrpc") != "2.0" or (reply.get("id") != obj["id"] and not (
                reply.get("id") is None and "error" in reply and "result" not in reply)):
            raise ValueError("Bad RPC response")
        if "error" in reply:
            code = reply["error"].get("code")
            return {"error": {"code": code if type(code) is int else -32000, "message": "RPC error"}}
        return {"result": reply["result"]}


@contextmanager
def bridge(provider, key, transport=fetch):
    upstream = Upstream(provider, key, transport)
    route = "/" + secrets.token_hex(24)

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            if self.path != route or self.headers.get("Transfer-Encoding"):
                self.send_error(403)
                return
            seq = None
            try:
                length = int(self.headers["Content-Length"])
                if not 0 < length <= 16384:
                    raise ValueError()
                obj = json.loads(self.rfile.read(length))
                seq = obj["id"]
                reply = upstream.request(obj)
            except Exception as exc:
                why = str(exc) if type(exc) is OSError and re.fullmatch(r"HTTP \d{3}", str(exc)) else type(exc).__name__
                print(f"{provider} – błąd RPC ({why})", flush=True)
                if isinstance(exc, TimeoutError):
                    self.send_error(504)
                    return
                reply = {"error": {"code": -32099, "message": "RPC unavailable"}}
            data = json.dumps(dict(reply, id=seq, jsonrpc="2.0"), separators=(",", ":")).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, args=(.1,), daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}{route}"
        finally:
            server.shutdown()
            thread.join()
