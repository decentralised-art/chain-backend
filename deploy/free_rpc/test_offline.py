"""Offline RPC profile tests. Set DCN_REPLAY to a captured rpc.jsonl + traces/ directory for C++."""
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import tempfile
import socket
import time
import unittest
from unittest.mock import Mock, patch

from dcn_bridge import PROXY_SLOTS, Limited, Upstream, delay, fetch, key_for
from dcn_mainnet import BUDGET, GENESIS, server, verify


KEYS = {"CHAINNODES": "fake-Key123456", "VALIDATION_CLOUD": "fake-Key456789"}
FIRST = 26679958
LAST = 26680204
INCOMING = "0x1642634c8cb1c9f1b84c9a1a08534f8c3f4e89f8"
OUTGOING = "0xc2803bb723a726c269e1ea58985b6166cc7297d1"


def rpc_request(method):
    return {"jsonrpc": "2.0", "id": 8, "method": method, "params": []}


class BridgeTests(unittest.TestCase):
    def test_both_providers_stay_below_free_limits(self):
        for method, cost in {"trace_block": 80, "trace_filter": 80, "eth_getBlockByNumber": 40, "eth_chainId": 10}.items():
            price = BUDGET["methods"].get(method, BUDGET["default_cu"])
            self.assertGreaterEqual(price, 1)
            self.assertGreaterEqual(price * 40, cost)
        for limit in (BUDGET["monthly_cu"], BUDGET["daily_cu"] * 31):
            self.assertLess(limit * 40, 50_000_000)
            self.assertLess(limit, 12_500_000)

    def test_only_provider_urls_or_single_tokens(self):
        for provider, prefix in (
            ("CHAINNODES", "https://mainnet.chainnodes.org/"),
            ("VALIDATION_CLOUD", "https://mainnet.ethereum.validationcloud.io/v1/"),
        ):
            token = KEYS[provider]
            self.assertEqual(key_for(provider, token), token)
            self.assertEqual(key_for(provider, prefix + token), token)
            for value in ("", "........", "http://localhost/" + token, "https://example.invalid/" + token,
                          prefix.replace("https://", "http://") + token, prefix + "../" + token,
                          prefix + token + "?a=1", prefix + token + "#frag", token + "%2fother",
                          token + "\r\nX-Test: value", prefix + token + "/extra"):
                with self.subTest(provider=provider, value=value), self.assertRaises(ValueError):
                    key_for(provider, value)

    def test_forbidden_methods_never_reach_transport(self):
        for provider, key in KEYS.items():
            transport = Mock()
            upstream = Upstream(provider, key, transport)
            denied = ["eth_sendRawTransaction", "eth_sendTransaction", "debug_traceTransaction", "eth_call"]
            if provider == "CHAINNODES":
                denied.extend(["trace_filter", "trace_block"])
            for method in denied:
                with self.subTest(provider=provider, method=method), self.assertRaises(ValueError):
                    upstream.request(rpc_request(method))
            for bad in ({"params": {}}, {"jsonrpc": "1.0"}):
                with self.assertRaises(ValueError):
                    upstream.request(dict(rpc_request("eth_chainId"), **bad))
            transport.assert_not_called()

    def test_quality_reads_are_opt_in_and_limited_to_historical_proxy_sampling(self):
        beacon = dict(to=INCOMING, data="0x5c60da1b")
        tag = hex(FIRST)
        allowed = [("eth_getCode", [INCOMING, tag]), ("eth_call", [beacon, tag])]
        allowed.extend(("eth_getStorageAt", [INCOMING, slot, tag]) for slot in PROXY_SLOTS)
        for provider, key in KEYS.items():
            reply = {"jsonrpc": "2.0", "id": 8, "result": []}
            transport = Mock(return_value=reply)
            locked = Upstream(provider, key, transport)
            enabled = Upstream(provider, key, transport, quality=True)
            for method, params in allowed:
                with self.assertRaises(ValueError):
                    locked.request(dict(rpc_request(method), params=params))
            denied = [("eth_sendRawTransaction", ["0x"]), ("eth_getCode", [INCOMING, "latest"]),
                      ("eth_getStorageAt", [INCOMING, "0x1", tag]), ("eth_call", [beacon, tag, {}]),
                      ("eth_call", [dict(beacon, value="0x1"), tag]), ("eth_call", [dict(beacon, data="0x"), tag]),
                      ("eth_call", [dict(beacon, to="0x4"), tag]), ("eth_call", [beacon, "pending"])]
            for method, params in denied:
                with self.assertRaises(ValueError):
                    enabled.request(dict(rpc_request(method), params=params))
            transport.assert_not_called()
            for method, params in allowed + [("trace_block", [tag]), ("trace_filter", [{"toBlock": tag}])]:
                self.assertEqual(enabled.request(dict(rpc_request(method), params=params)), {"result": []})
            self.assertEqual(transport.call_count, len(allowed) + 2)

    def test_response_identity_and_error_redaction(self):
        provider = "CHAINNODES"
        key = KEYS[provider]
        request = rpc_request("eth_chainId")
        for bad in ({"id": 9}, {"jsonrpc": "1.0"}):
            reply = {"jsonrpc": "2.0", "id": 8, "result": "0x1", **bad}
            with self.assertRaises(ValueError):
                Upstream(provider, key, Mock(return_value=reply)).request(request)
        reply = {"jsonrpc": "2.0", "id": 8, "error": {"code": -32601, "message": key, "data": key}}
        reply["id"] = None
        result = Upstream(provider, key, Mock(return_value=reply)).request(request)
        self.assertEqual(result, {"error": {"code": -32601, "message": "RPC error"}})

    @patch("http.client.HTTPSConnection")
    def test_permanent_http_failures_and_quota_are_not_transient(self, https):
        provider = "CHAINNODES"
        key = KEYS[provider]
        request = rpc_request("eth_chainId")
        response = https.return_value.getresponse.return_value
        response.getheader.return_value = "120"
        response.read.return_value = json.dumps({"error": {"message": "Monthly quota exhausted: " + key}}).encode()
        for status, category in ((400, 400), (401, 401), (402, 402), (403, 403), (429, 402)):
            with self.subTest(status=status):
                response.status = status
                upstream = Upstream(provider, key, fetch)
                self.assertEqual(upstream.request(request), {"error": {"code": category, "message": "RPC error"}})
                self.assertEqual(upstream.resume_at, 0)
        for code in (-32000, -32005, -32077, 429):
            error = dict(code=code, message="Monthly quota exhausted: " + key, data={"api_key": key})
            transport = Mock(return_value=dict(jsonrpc="2.0", id=8, error=error))
            self.assertEqual(Upstream(provider, key, transport).request(request),
                             {"error": {"code": 402, "message": "RPC error"}})

    @patch("http.client.HTTPSConnection")
    def test_http_and_rpc_backoff_preserve_actual_delay(self, https):
        provider = "CHAINNODES"
        key = KEYS[provider]
        request = rpc_request("eth_chainId")
        response = https.return_value.getresponse.return_value
        response.status = 429
        response.getheader.return_value = "120"
        response.read.return_value = b'{"error":{"code":429,"data":{"backoff_seconds":90}}}'
        upstream = Upstream(provider, key, fetch)
        with patch("dcn_bridge.time.monotonic", return_value=1000) as now:
            with self.assertRaises(Limited) as raised:
                upstream.request(request)
            self.assertEqual(raised.exception.seconds, 120)
            now.return_value = 1100.2
            with self.assertRaises(Limited) as again:
                upstream.request(request)
            self.assertEqual(again.exception.seconds, 20)
            https.assert_called_once()
        error = dict(code=-32077, message=key, data={"backoff_seconds": 138, "api_key": key})
        transport = Mock(return_value=dict(jsonrpc="2.0", id=8, error=error))
        with self.assertRaises(Limited) as raised:
            Upstream(provider, key, transport).request(request)
        self.assertEqual(raised.exception.seconds, 138)
        self.assertNotIn(key, str(raised.exception))
        with patch("dcn_bridge.time.time", return_value=1):
            self.assertEqual(delay("Thu, 01 Jan 1970 00:02:01 GMT"), 120)
        self.assertEqual(delay("invalid"), 60)
        self.assertEqual(delay("1"), 60)


class Replay:
    """Recorded trace pages with deterministic filler hashes for unobserved transactions."""

    def __init__(self, directory):
        self.calls = []
        self.headers = {}
        self.pages = {}
        log = [json.loads(line) for line in (directory / "rpc.jsonl").read_text(encoding="utf-8").splitlines()]
        for row in log:
            if row["method"] == "eth_getBlockByNumber" and row.get("height") is not None:
                height = row["height"]
                self.headers[height] = {
                    "number": hex(height), "hash": row["hash"],
                    "transactions": [f"0x{height:032x}{i:032x}" for i in range(row["count"])],
                }
        for row in log:
            if row["method"] not in ("trace_block", "trace_filter"):
                continue
            path = (directory / row["raw"]).resolve(strict=True)
            if path.parent != (directory / "traces").resolve(strict=True):
                raise ValueError("Invalid trace path")
            raw = path.read_bytes()
            if hashlib.sha256(raw).hexdigest() != row["capture_sha256"]:
                raise ValueError("Trace capture digest mismatch")
            frames = json.loads(raw)["result"]
            for frame in frames:
                header = self.headers[frame["blockNumber"]]
                if header["hash"] != frame["blockHash"]:
                    raise ValueError("Trace capture block mismatch")
                header["transactions"][frame["transactionPosition"]] = frame["transactionHash"]
            if row["method"] == "trace_block":
                self.pages[row["height"]] = frames
            else:
                self.pages[(row["from_block"], row["to_block"], row["direction"],
                            row["address"], row["after"], row["limit"])] = frames
        self.headers[0] = {"number": "0x0", "hash": GENESIS, "transactions": []}

    def __call__(self, provider, key, payload):
        if key != KEYS[provider]:
            raise ValueError("Unexpected provider token")
        request = json.loads(payload)
        method, params = request["method"], request["params"]
        self.calls.append((provider, method, params))
        if method == "eth_chainId":
            result = "0x1"
        elif method == "eth_getBlockByNumber":
            tag, full = params
            if full is not False:
                raise ValueError("Only block transaction hashes are needed")
            height = LAST + 25 if tag == "latest" else int(tag, 16)
            result = self.headers.get(height, {"number": hex(height), "hash": f"0x{height:064x}",
                                               "transactions": []})
        elif method == "trace_block":
            result = self.pages[int(params[0], 16)]
        elif method == "trace_filter":
            query, = params
            field, direction = ("toAddress", "in") if "toAddress" in query else ("fromAddress", "out")
            address, = query[field]
            result = self.pages[(int(query["fromBlock"], 16), int(query["toBlock"], 16),
                                 direction, address, query["after"], query["count"])]
        else:
            raise ValueError("Unexpected RPC method")
        return {"jsonrpc": "2.0", "id": request["id"], "result": result}


@unittest.skipUnless(os.environ.get("DCN_REPLAY"), "Set DCN_REPLAY to a local capture directory")
class MainnetReplayTests(unittest.TestCase):
    @patch("http.client.HTTPSConnection", side_effect=AssertionError("External RPC disabled"))
    def test_timeout_charges_both_attempts(self, https):
        replay = Replay(Path(os.environ["DCN_REPLAY"]))
        failures = []

        def timeout_once(provider, key, payload):
            if json.loads(payload)["method"] == "trace_block" and not failures:
                failures.append(True)
                raise TimeoutError()
            return replay(provider, key, payload)

        with tempfile.TemporaryDirectory() as tmp:
            state = Path(tmp) / "state"
            with server(state, KEYS, 0, transport=timeout_once, accounting=Path(tmp)/"account", aggregate=BUDGET) as client:
                verify(client)
            self.assertEqual(len(failures), 1)
            import sqlite3
            db = state / "db" / "local-free" / "rpc-budget.sqlite"
            with sqlite3.connect(db) as conn:
                totals = conn.execute("SELECT SUM(calls),SUM(cu) FROM rpc_usage WHERE method='trace_block'").fetchone()
            self.assertEqual(totals, (2, 4))
        https.assert_not_called()

    @patch("http.client.HTTPSConnection", side_effect=AssertionError("External RPC disabled"))
    def test_limit_rejects_before_dispatch_and_survives_restart(self, https):
        replay = Replay(Path(os.environ["DCN_REPLAY"]))
        with tempfile.TemporaryDirectory() as tmp, patch.dict(BUDGET, daily_cu=1):
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", 0))
                port = sock.getsockname()[1]
            for _ in range(2):
                with server(Path(tmp) / "state", KEYS, port, transport=replay, accounting=Path(tmp)/"account", aggregate=BUDGET) as client:
                    with self.assertRaisesRegex(RuntimeError, "429 .*rpc_budget_exceeded"):
                        client("demand", dict(chain_id=1, height=FIRST, method="trace_block"))
                self.assertEqual(len(replay.calls), 1)
        https.assert_not_called()

    @patch("http.client.HTTPSConnection", side_effect=AssertionError("External RPC disabled"))
    def test_idle_then_three_requests_and_cached_reads(self, https):
        replay = Replay(Path(os.environ["DCN_REPLAY"]))
        with tempfile.TemporaryDirectory() as tmp, server(Path(tmp) / "state", KEYS, 0, transport=replay, accounting=Path(tmp)/"account", aggregate=BUDGET) as client:
            time.sleep(.25)
            self.assertEqual(replay.calls, [])
            posts = []

            def observe(path, body=None):
                if body is not None:
                    self.assertIs(body.get("refresh"), True)
                    posts.append((path, body))
                return client(path, body)

            verify(observe)
            self.assertEqual(len(posts), 3)
            counts = Counter((provider, method) for provider, method, _ in replay.calls)
            for provider in KEYS:
                self.assertGreaterEqual(counts[provider, "eth_chainId"], 3)
                self.assertGreaterEqual(counts[provider, "eth_getBlockByNumber"], 3)
            self.assertEqual(counts["VALIDATION_CLOUD", "trace_block"], 1)
            self.assertEqual(counts["VALIDATION_CLOUD", "trace_filter"], 3)
            self.assertEqual(counts["CHAINNODES", "trace_block"], 0)
            self.assertEqual(counts["CHAINNODES", "trace_filter"], 0)
            before = len(replay.calls)
            path = posts[0][0]
            for query, source, expected in (
                (f"height={FIRST}", "trace_block", 241),
                (f"from_block={FIRST}&to_block={FIRST+2}&address={INCOMING}&direction=in", "trace_filter", 133),
                (f"height={LAST}&address={OUTGOING}&direction=out", "trace_filter", 94),
            ):
                page = client(f"{path}?chain_id=1&{query}&method={source}&limit=500")
                self.assertTrue(page["cache_hit"])
                self.assertFalse(page["checked"])
                self.assertFalse(page["complete"])
                self.assertEqual(page["source"], source)
                self.assertEqual(len(page["items"]), expected)
                self.assertIsNone(page["next_cursor"])
                if source == "trace_filter":
                    args = query.replace(f"height={LAST}", f"from_block={LAST}&to_block={LAST}")
                    account = INCOMING if expected == 133 else OUTGOING
                    args = args.replace(f"&address={account}", "")
                    for view, key in [("dependencies", "edges"), ("observations", "items")]:
                        joined = client(f"{view}/{account}?chain_id=1&scope=demand&{args}&limit=200")
                        self.assertEqual(joined["cache_coverage"], "covered")
                        self.assertFalse(joined["complete"])
                        self.assertEqual([x["evidence_id"] for x in joined[key]],
                                         [x["evidence_id"] for x in page["items"]])
            self.assertEqual(len(replay.calls), before)
        https.assert_not_called()


if __name__ == "__main__":
    unittest.main()
