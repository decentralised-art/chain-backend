"""Read-only loopback transports for the DCN Contracts mainnet index."""
import http.client
import json
import math
import re
import secrets
import threading
import time
from contextlib import contextmanager
from email.utils import parsedate_to_datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# Provider tokens are single path segments, never URLs supplied to a transport.
PROVIDERS = {
    "CHAINNODES": ("mainnet.chainnodes.org", "/"),
    "VALIDATION_CLOUD": ("mainnet.ethereum.validationcloud.io", "/v1/"),
}
READS = {"eth_chainId", "eth_getBlockByNumber"}
TRACES = {"trace_block", "trace_filter"}
MAX_REPLY = 30_000_000
PROXY_SLOTS = (
    "0x360894a13ba1a3210667c828492db98dca3e2076cc3735a920a3ca505d382bbc",
    "0xa3f0ad74e5423aebfd80d3ef4346578335a9a72aeaee59ff6cb3582b35133d50",
)


class MethodDenied(ValueError):
    """The configured transport does not allow this method or parameter shape."""


def proxy_read(method, params):
    if not params or not isinstance(params[-1], str) or not re.fullmatch("0x(?:0|[1-9a-f][0-9a-f]{0,13})", params[-1]):
        return False

    def address(value):
        return isinstance(value, str) and re.fullmatch("0x[0-9a-f]{40}", value) is not None

    if method == "eth_getCode":
        return len(params) == 2 and address(params[0])
    if method == "eth_getStorageAt":
        return len(params) == 3 and address(params[0]) and params[1] in PROXY_SLOTS
    if method == "eth_call":
        call = params[0]
        return (len(params) == 2 and isinstance(call, dict) and set(call) == {"to", "data"}
                and address(call["to"]) and call["data"] == "0x5c60da1b")
    return False


def key_for(provider, value):
    host, path = PROVIDERS[provider]
    key = value.strip().removeprefix("https://" + host + path)
    if not re.fullmatch(r"[a-zA-Z0-9._~-]{8,512}", key) or key.strip(".") == "":
        raise ValueError(f"Niepoprawny klucz lub adres RPC dla {provider}.")
    return key


class Limited(OSError):
    def __init__(self, seconds):
        super().__init__("HTTP 429")
        self.seconds = seconds


def delay(value):
    try:
        if isinstance(value, str) and not value.strip().isdigit():
            # HTTP Retry-After also accepts an absolute HTTP date.
            seconds = math.ceil(parsedate_to_datetime(value).timestamp() - time.time())
        else:
            seconds = math.ceil(float(value))
        return min(86400, max(60, seconds))
    except (ValueError, TypeError, OverflowError, OSError):
        return 60


def category(error):
    """Classify before discarding provider text. Only known codes can leave this bridge."""
    code = error.get("code")
    if type(code) is not int:
        code = -32000
    text = str(error.get("message", "")).lower()
    if code in (400, 401, 402, 403, -32600, -32601, -32602, -32700, -32004):
        return code
    if any(term in text for term in ("monthly", "daily request count", "quota", "usage limit", "credit limit")):
        return 402
    if code in (429, -32077):
        return 429
    if any(term in text for term in ("too many results", "too many logs", "block range", "response size",
                                     "range too large", "query returned more than", "specify an address")):
        return -32097
    if code == -32005 or any(term in text for term in ("rate limit", "request rate", "too many requests", "throttl")):
        return 429
    if code == -32098 or "timeout" in text or "timed out" in text:
        return -32098
    if code in (-32603, -32099):
        return -32099
    return -32000


def backoff(error):
    data = error.get("data")
    return delay(data.get("backoff_seconds") if isinstance(data, dict) else None)


def fetch(provider, key, payload):
    host, path = PROVIDERS[provider]
    conn = http.client.HTTPSConnection(host, timeout=12)
    try:
        conn.request("POST", path + key_for(provider, key), payload, {"Content-Type": "application/json"})
        response = conn.getresponse()
        if response.status == 429:
            wait = delay(response.getheader("Retry-After"))
            try:
                body = json.loads(response.read(4096))
            except (ValueError, OSError, http.client.HTTPException):
                # A truncated error body must not discard the known HTTP rate limit.
                body = {}
            error = body.get("error", body) if isinstance(body, dict) else {}
            if isinstance(error, dict):
                if category(error) == 402:
                    raise OSError("HTTP 402")
                wait = max(wait, backoff(error))
            raise Limited(wait)
        if response.status != 200:
            raise OSError("HTTP " + str(response.status))
        data = response.read(MAX_REPLY + 1)
        if len(data) > MAX_REPLY:
            raise OSError("response limit")
        return json.loads(data)
    finally:
        conn.close()


class Upstream:
    def __init__(self, provider, key, transport, logs=False, *, quality=False):
        self.provider, self.key, self.transport = provider, key_for(provider, key), transport
        self.lock = threading.Lock()
        self.next_call = 0
        self.resume_at = 0
        self.logs = logs and provider == "CHAINNODES"
        self.quality = quality and not logs

    def pause(self, seconds):
        with self.lock:
            now = time.monotonic()
            self.resume_at = max(self.resume_at, now + seconds)
            raise Limited(math.ceil(self.resume_at - now)) from None

    def request(self, obj):
        method = obj["method"]
        if (obj.get("jsonrpc") != "2.0" or not isinstance(obj.get("params"), list)
                or not (method in READS or (self.logs and method == "eth_getLogs") or
                        ((self.provider == "VALIDATION_CLOUD" or self.quality) and method in TRACES) or
                        (self.quality and proxy_read(method, obj["params"])))):
            raise MethodDenied("RPC method denied")
        # Forward exactly one request. Re-encode so duplicate JSON fields and batches cannot bypass the list.
        payload = json.dumps({k: obj[k] for k in ("method", "id", "params", "jsonrpc")}).encode()
        with self.lock:
            now = time.monotonic()
            if self.resume_at > now:
                raise Limited(math.ceil(self.resume_at - now))
            time.sleep(max(0, self.next_call - time.monotonic()))
            self.next_call = time.monotonic() + 0.065
        try:
            reply = self.transport(self.provider, self.key, payload)
        except OSError as exc:
            if isinstance(exc, Limited) or str(exc) == "HTTP 429":
                self.pause(delay(getattr(exc, "seconds", 60)))
            if str(exc) in ("HTTP 400", "HTTP 401", "HTTP 402", "HTTP 403", "HTTP 422"):
                code = 400 if str(exc) == "HTTP 422" else int(str(exc)[-3:])
                return {"error": {"code": code, "message": "RPC error"}}
            if str(exc) in ("HTTP 504", "HTTP 408"):
                raise TimeoutError() from None
            raise
        if reply.get("jsonrpc") != "2.0" or (reply.get("id") != obj["id"] and not (
                reply.get("id") is None and "error" in reply and "result" not in reply)):
            raise ValueError("Bad RPC response")
        if "error" in reply:
            code = category(reply["error"])
            if code == 429:
                self.pause(backoff(reply["error"]))
            return {"error": {"code": code, "message": "RPC error"}}
        return {"result": reply["result"]}


@contextmanager
def bridge(provider, key, transport=fetch, *, logs=False, quality=False):
    upstream = Upstream(provider, key, transport, logs, quality=quality)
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
                if isinstance(exc, MethodDenied):
                    code = -32601
                elif isinstance(exc, Limited):
                    code = 429
                elif isinstance(exc, TimeoutError):
                    code = -32098
                elif type(exc) is OSError and str(exc) == "response limit":
                    code = -32097
                else:
                    code = -32099
                reply = {"error": {"code": code, "message": "RPC unavailable"}}
                if isinstance(exc, Limited):
                    # The local JSON-RPC client accepts an error data string.
                    reply["error"]["data"] = str(exc.seconds)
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
