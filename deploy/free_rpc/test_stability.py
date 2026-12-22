"""Local C++ process acceptance. No remote transport, keys, or chain state required."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, ExitStack
from pathlib import Path
from unittest.mock import patch
import http.client
import json
import secrets
import tempfile
import threading
import time
import unittest

import dcn_limits
import dcn_mainnet as d

KEYS = dict(VALIDATION_CLOUD="fixture-cloud", CHAINNODES="fixture-nodes")


class Fixture:
    def __init__(self):
        self.methods = []
        self.failure = None
        self.probe = False
        self.empty_trace = None
        self.start_delay = 0
        self.drift = 0
        self.gate = threading.Event()
        self.gate.set()
        self.entered = threading.Event()

    def __call__(self, provider, key, payload):
        q = json.loads(payload)
        m = q["method"]
        if not self.methods and self.start_delay:
            time.sleep(self.start_delay)
        self.methods.append((provider, m))
        answer = dict(jsonrpc="2.0", id=q["id"])
        if m == "eth_chainId":
            result = "0x1"
        elif m == "eth_getBlockByNumber":
            tag = q["params"][0]
            n = (500 + self.drift * (provider == "CHAINNODES")) if tag == "latest" else int(tag, 16)
            if self.probe and tag == "latest":
                n = 26680100
            result = dict(number=hex(n), hash=d.GENESIS if not n else f"0x{n:064x}", transactions=[])
            if self.probe and n == 26679958:
                result["transactions"] = ["0x" + "1"*64]
        elif m in ("trace_filter", "trace_block"):
            self.entered.set()
            if not self.gate.wait(30):
                raise TimeoutError()
            if m == "trace_filter" and self.failure:
                if isinstance(self.failure, Exception):
                    raise self.failure
                return dict(answer, error=dict(code=self.failure, message="redacted"))
            result = []
            if self.probe and self.empty_trace != m:
                result = [dict(blockHash=f"0x{26679958:064x}", blockNumber=26679958, transactionPosition=0,
                               transactionHash="0x"+"1"*64, type="call", traceAddress=[], subtraces=0, result={},
                               action={"from":"0x"+"a"*40, "to":"0x"+"b"*40, "callType":"call", "input":"0x"})]
        else:
            raise AssertionError(m)
        return dict(answer, result=result)


def query(height, detached=False):
    return {"height": height, "address": "0x" + "b" * 40, "direction": "in", "chain_id": 1,
            "method": "trace_filter", "async": detached}


def request(state, path, body=None, key=None):
    info = json.loads((state / "client.json").read_text())
    c = http.client.HTTPConnection("127.0.0.1", info["port"], timeout=25)
    try:
        c.request("POST" if body else "GET", "/chain/contracts/" + path,
                  json.dumps(body) if body else None, {"Content-Type": "application/json",
                  "X-DCN-Project": d.PROJECT, "X-DCN-Contracts-Key": key or info["token"]})
        r = c.getresponse()
        return r.status, json.loads(r.read()), r.getheader("Retry-After")
    finally:
        c.close()


@contextmanager
def local(root, fake, floors=None, port=0):
    with patch("http.client.HTTPSConnection", side_effect=AssertionError("External traffic forbidden")) as no_remote:
        with d.server(root / "state", KEYS, port, transport=fake, accounting=root / "accounts", floors=floors) as client:
            yield client
        no_remote.assert_not_called()


class Stability(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.root = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        self.fake = Fixture()
        self.state = self.root / "state"

    def test_reference_requires_a_different_listener(self):
        base = d.config

        def same_listener(*args):
            env = base(*args)
            env["DCN_REFERENCE_RPC"] = env["DCN_CONTRACTS_RPC"].replace("127.0.0.1:", "127.0.0.1:0") + "/other"
            return env

        with patch.object(d, "config", same_listener), self.assertRaisesRegex(RuntimeError, "nie uruchomił się"):
            with local(self.root, self.fake):
                self.fail("Reference shared the primary RPC listener")
        self.assertEqual(self.fake.methods, [])

    def test_graph_uses_shared_read_scope_without_rpc_even_during_indexing(self):
        reader = secrets.token_urlsafe(34)
        base = d.config

        def configure(*args):
            env = base(*args)
            inv = json.loads(env["DCN_PROJECTS"])
            inv["projects"][0]["access"].append(dict(secret="DCN_KEY_SECOND", scopes=["read"]))
            env.update(DCN_KEY_SECOND=reader, DCN_PROJECTS=json.dumps(inv))
            return env

        self.fake.probe = True
        height = 26679958
        target, caller = "0x" + "b" * 40, "0x" + "a" * 40
        args = f"?chain_id=1&scope=demand&from_block={height}&to_block={height}"
        graph = "dependencies/" + target + args + "&direction=in"
        reverse = "observations/" + caller + args + "&direction=out"
        with patch.object(d, "config", configure), local(self.root, self.fake) as client:
            self.assertEqual(request(self.state, graph, key="wrong")[0], 401)
            self.assertEqual(request(self.state, "demand", query(height), key=reader)[0], 403)
            self.assertEqual(client(graph)["cache_coverage"], "none")
            self.assertEqual(client(reverse)["items"], [])
            self.assertEqual(self.fake.methods, [])
            self.fake.gate.clear()
            try:
                pending = client("demand", query(height, True))
                self.assertTrue(self.fake.entered.wait(5))
                self.assertEqual(client(graph)["edges"], [])
                self.assertEqual(request(self.state, "demand?job_id=" + pending["job_id"], key=reader)[0], 403)
            finally:
                self.fake.gate.set()
            for _ in range(50):
                checked = client("demand?job_id=" + pending["job_id"])
                if "items" in checked:
                    break
                time.sleep(.1)
            evidence = checked["items"][0]["evidence_id"]
            calls = list(self.fake.methods)
            status, report, _ = request(self.state, graph, key=reader)
            self.assertEqual(status, 200)
            self.assertEqual(report["cache_coverage"], "covered")
            self.assertEqual(report["edges"][0]["evidence_id"], evidence)
            self.assertEqual(client(reverse)["items"][0]["evidence_id"], evidence)
            self.assertEqual(client(reverse)["cache_coverage"], "none")
            self.assertEqual(self.fake.methods, calls)

    def test_async_dedup_limits_and_credential(self):
        extra = secrets.token_urlsafe(34)
        base = d.config

        def configure(*args):
            env = base(*args)
            inv = json.loads(env["DCN_PROJECTS"])
            inv["projects"][0]["access"].append(dict(secret="DCN_KEY_SECOND", scopes=["follow"]))
            env.update(DCN_KEY_SECOND=extra, DCN_PROJECTS=json.dumps(inv))
            return env

        with patch.object(d, "config", configure), local(self.root, self.fake) as client:
            self.fake.gate.clear()
            try:
                with ThreadPoolExecutor(max_workers=6) as pool:
                    jobs = list(pool.map(lambda _: request(self.state, "demand", query(40, True)), range(6)))
                self.assertEqual({j[0] for j in jobs}, {202})
                self.assertEqual(len({j[1]["job_id"] for j in jobs}), 1)
                self.assertTrue(self.fake.entered.wait(5))
                path = "demand?job_id=" + jobs[0][1]["job_id"]
                self.assertEqual(request(self.state, path)[0], 202)
                self.assertEqual(request(self.state, path, key=extra)[0], 404)
                self.assertEqual(request(self.state, "metrics")[0], 403)
                for i in range(7):
                    self.assertEqual(request(self.state, "demand", query(41+i, True))[0], 202)
                status, error, wait = request(self.state, "demand", query(99, True))
                self.assertEqual((status, error["code"], wait), (429, "demand_queue_full", "1"))
                info = client.monitor("metrics")
                self.assertEqual(info["queue"]["demand"]["coalesced"], 5)
                self.assertEqual(info["queue"]["demand"]["outstanding"], 8)
                self.assertGreater(info["rpc_budget"]["providers"]["VC"]["reserved_cu"], 0)
                self.assertEqual(self.fake.methods.count(("VALIDATION_CLOUD", "trace_filter")), 1)
            finally:
                self.fake.gate.set()
            for _ in range(120):
                status, page, _ = request(self.state, path)
                if status != 202:
                    break
                time.sleep(.04)
            self.assertEqual(status, 200)
            self.assertTrue(page["checked"])

    def test_active_readiness_and_drift(self):
        self.fake.drift = 1
        with local(self.root, self.fake) as client:
            self.assertFalse(client("demand", query(40))["cache_hit"])
            self.fake.failure = -32601
            status = client.monitor("ready")
            self.assertTrue(status["database_readable"] and status["chain_verified"])
            self.assertFalse(status["ready"])
            self.assertEqual(status["reason"], "rpc_method_unavailable")
            self.assertTrue(status["trace_methods"]["trace_block"]["available"])
            self.assertGreater(status["trace_methods"]["trace_filter"]["last_success_ms"], 0)
            self.assertEqual(request(self.state, "demand", query(41))[0], 503)
            self.fake.failure = -32602
            self.assertEqual(request(self.state, "demand", query(41))[1]["code"], "rpc_invalid_request")
            self.fake.failure = TimeoutError()
            self.assertEqual(request(self.state, "demand", query(41))[1]["code"], "rpc_timeout")
            self.fake.failure = None
            self.assertTrue(client.monitor("ready")["ready"])
            self.fake.drift = 2
            self.assertFalse(client.monitor("ready")["chain_verified"])
            self.fake.drift = 0
            self.fake.failure = OSError("HTTP 429")
            status, error, wait = request(self.state, "demand", query(41))
            self.assertEqual((status, error["code"], wait), (429, "rpc_rate_limited", "60"))
            total = len(self.fake.methods)
            self.assertTrue(client("demand?chain_id=1&height=40&method=trace_filter&address=0x"+"b"*40)["cache_hit"])
            self.assertEqual(len(self.fake.methods), total)

    def test_each_provider_stops_before_transport(self):
        for name in ("VC", "CN"):
            root = self.root / name
            cap = dcn_limits.POLICY[name]
            floors = {name: {"month_cu": cap["monthly_cu"] - cap["reserve_cu"] + 1}}
            with local(root, self.fake, floors) as client:
                self.assertEqual(request(root/"state", "demand", query(40))[0], 429)
                self.assertEqual(self.fake.methods, [])
                self.assertTrue(client.monitor("metrics")["rpc_budget"]["providers"][name]["alerts"])
                self.assertEqual(dcn_limits.usage(root/"accounts")[name]["month"], floors[name]["month_cu"])

    def test_positive_canary_rejects_empty_valid_json(self):
        self.fake.probe = True
        with local(self.root, self.fake) as client:
            info = client.monitor("ready")
            self.assertTrue(info["ready"], info)
            for method in ("trace_filter", "trace_block"):
                self.fake.empty_trace = method
                info = client.monitor("ready")
                self.assertFalse(info["ready"], info)
                self.assertFalse(info["trace_methods"][method]["available"])
                self.assertGreater(info["trace_methods"][method]["last_failure_ms"], 0)

    def test_access_denied_and_retry_after(self):
        import dcn_bridge
        with local(self.root, self.fake):
            self.fake.failure = OSError("HTTP 401")
            status, error, _ = request(self.state, "demand", query(40))
            self.assertEqual((status, error["code"]), (503, "rpc_access_denied"))
            self.assertEqual(sum(m=="trace_filter" for _, m in self.fake.methods), 1)
            self.fake.failure = dcn_bridge.Limited(123)
            status, error, wait = request(self.state, "demand", query(41))
            self.assertEqual((status, error["code"], wait), (429, "rpc_rate_limited", "123"))
            ledger = self.root / "accounts"
            before = dcn_limits.usage(ledger)["VC"]["day"]
            self.assertEqual(request(self.state, "demand", query(42))[0], 429)
            self.assertEqual(dcn_limits.usage(ledger)["VC"]["day"], before)

    def test_slow_default_post_detaches_then_completes(self):
        with local(self.root, self.fake) as client:
            # Across multiple RPCs exceed the API deadline without forcing the 15 s per-call retry.
            self.fake.start_delay = 9
            self.fake.gate.clear()
            body = query(41)
            del body["async"]
            try:
                status, pending, wait = request(self.state, "demand", body)
                self.assertEqual((status, wait), (202, "1"))
                path = "demand?job_id=" + pending["job_id"]
                self.assertEqual(request(self.state, path)[0], 202)
            finally:
                self.fake.gate.set()
            for _ in range(50):
                result = client(path)
                if "items" in result:
                    break
                time.sleep(.1)
            self.assertIn("items", result)
            self.assertEqual(sum(m=="trace_filter" for _, m in self.fake.methods), 1)

    def test_two_servers_compete_for_one_remaining_reservation(self):
        for provider, cap in dcn_limits.POLICY.items():
            with self.subTest(provider=provider), ExitStack() as stack:
                root = self.root / provider
                ledger = root / "accounts"
                floor = cap["monthly_cu"] - cap["reserve_cu"]
                states = [root / "one", root / "two"]
                fake = Fixture()
                remote = stack.enter_context(patch("http.client.HTTPSConnection", side_effect=AssertionError))
                clients = [stack.enter_context(
                    d.server(state, KEYS, 0, transport=fake, accounting=ledger,
                             floors={provider: {"month_cu": floor}}))
                    for state in states]
                fake.gate.clear()
                try:
                    with ThreadPoolExecutor(max_workers=8) as pool:
                        results = list(pool.map(
                            lambda i: request(states[i % 2], "demand", query(i+50, True)), range(8)))
                    accepted = [(i, r) for i, r in enumerate(results) if r[0] == 202]
                    self.assertEqual(len(accepted), 1)
                    self.assertEqual(sum(r[0] == 429 and r[1]["code"] == "rpc_budget_exceeded"
                                         for r in results), 7)
                    self.assertTrue(fake.entered.wait(3))
                    for client in clients:
                        self.assertTrue(client.monitor("metrics")["rpc_budget"]["providers"][provider]["alerts"])
                finally:
                    fake.gate.set()
                i, job = accepted[0]
                for _ in range(50):
                    page = clients[i % 2]("demand?job_id=" + job[1]["job_id"])
                    if "items" in page:
                        break
                    time.sleep(.1)
                self.assertIn("items", page)
                self.assertEqual(sum(m == "trace_filter" for _, m in fake.methods), 1)
                counters = dcn_limits.usage(ledger)[provider]
                self.assertEqual(counters["month"], cap["monthly_cu"])
                self.assertEqual(counters["rejected"], 7)
                remote.assert_not_called()

    def test_project_restore_and_legacy_requires_floor(self):
        self.state.mkdir(mode=0o700)
        (self.state / "established").touch()
        with self.assertRaisesRegex(RuntimeError, "usage-floor"):
            with local(self.root, self.fake):
                self.fail("A legacy workspace may not reset the accounts")
        baseline = {name:dict(month_cu=70, day_cu=50) for name in ("VC","CN")}
        with local(self.root, self.fake, baseline) as client:
            port = json.loads((self.state / "client.json").read_text())["port"]
            job = client("demand", query(40, True))
            self.assertIn(job["state"], ("queued", "running"))
            for _ in range(50):
                result = client("demand?job_id="+job["job_id"])
                if "items" in result:
                    break
                time.sleep(.1)
            self.assertIn("items", result)
        folder = self.root / "accounts"
        self.assertTrue(dcn_limits.guard_path(folder).is_file())
        usage = dcn_limits.usage(folder)
        for v in usage.values():
            self.assertGreater(v["day"], 50)
        with local(self.root, self.fake, baseline, port):
            self.assertEqual(dcn_limits.usage(folder), usage)

    def test_separate_price_lists_and_headroom(self):
        vc, cn = dcn_limits.POLICY["VC"], dcn_limits.POLICY["CN"]
        self.assertEqual(vc["methods"], {"eth_chainId":10, "eth_getBlockByNumber":40,
                         "trace_block":80, "trace_filter":80, "eth_getLogs":80})
        self.assertEqual(cn["default_cu"], 1)
        for policy, free in ((vc, 50_000_000), (cn, 12_500_000)):
            self.assertLess(policy["monthly_cu"], free)
            self.assertLessEqual(31 * policy["daily_cu"], policy["monthly_cu"])
            self.assertLess(policy["client_daily_cu"], policy["daily_cu"])
            self.assertLess(policy["client_monthly_cu"], policy["monthly_cu"])

    def test_supervisor_tolerates_busy(self):
        from unittest.mock import Mock
        client = Mock()
        client.monitor.side_effect = [d.Busy("429"), {"chain_id": 1}]
        outcomes = []
        d.supervise(client, wait=lambda _: len(outcomes) == 2, report=outcomes.append)
        self.assertEqual(outcomes, ["busy", "ok"])


if __name__ == "__main__":
    unittest.main()
