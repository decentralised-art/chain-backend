"""Offline shipper tests. All transport responses are local test doubles."""

import contextlib
import io
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import ship


def block(height=1):
    return {"version": 1, "chain_id": 1, "height": height, "hash": f"0x{height:064x}",
            "parent": f"0x{height-1:064x}", "source": "geth_live", "transactions": []}


def accepted(raw):
    record = json.loads(raw)
    return 200, dict(record, covered_transactions=len(record["transactions"]))


class ShipperTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def publish(self, height=1):
        record = block(height)
        path = self.root / (record["hash"] + ".json")
        path.write_text(json.dumps(record))
        return path

    def scan(self, send):
        with ship.directories(self.root) as dirs:
            return ship.scan(dirs, send)

    def test_out_of_order_and_retry(self):
        first = self.publish()
        second = self.publish(2)
        (self.root / ".writing.tmp").write_text("unfinished")
        (self.root / "other.json").write_text("unrelated")
        result = self.scan(lambda raw: (409, {"code": "live_block_pending"})
                           if json.loads(raw)["height"] == 1 else accepted(raw))
        self.assertEqual((result["sent"], result["pending"]), (1, 1))
        self.assertTrue((self.root / "pending" / first.name).exists())
        self.assertTrue((self.root / "sent" / second.name).exists())
        self.assertEqual(self.scan(accepted)["sent"], 1)
        self.assertEqual(sum(self.scan(lambda _: self.fail("duplicate")).values()), 0)

    def test_transport_failure_and_recovery(self):
        self.publish()
        for status in (429, 500, 503):
            self.assertEqual(self.scan(lambda _: (status, {}))["retry"], 1)
        self.assertEqual(self.scan(lambda _: (200, {"hash": "bad"}))["retry"], 1)

        def lost_reply(_):
            raise TimeoutError()

        self.assertEqual(self.scan(lost_reply)["retry"], 1)
        self.assertEqual(self.scan(accepted)["sent"], 1)

    def test_resend_orphan_and_isolate_conflicts(self):
        path = self.publish()
        result = self.scan(lambda _: (409, {"code": "live_block_mismatch"}))
        self.assertEqual(result["orphaned"], 1)
        (self.root / "orphaned" / path.name).rename(path)
        self.assertEqual(self.scan(accepted)["sent"], 1)
        self.publish(2)
        self.assertEqual(self.scan(lambda _: (409, {"code": "live_conflict"}))["rejected"], 1)

    def test_claim_survives_interruption_and_republication(self):
        path = self.publish()

        def interrupted(_):
            self.publish()
            raise KeyboardInterrupt

        with self.assertRaises(KeyboardInterrupt):
            self.scan(interrupted)
        self.assertTrue(path.exists())
        self.assertTrue((self.root / "pending" / path.name).exists())
        self.assertEqual(self.scan(accepted)["sent"], 1)
        self.assertEqual(self.scan(accepted)["sent"], 1)
        self.assertEqual(self.scan(accepted)["sent"], 0)

    def test_do_not_open_symlinks_or_corrupt_blocks(self):
        target = self.publish()
        target.write_bytes(b"bad")
        (self.root / (block(2)["hash"] + ".json")).symlink_to(target)
        self.publish(3).write_text(json.dumps(block(4)))
        with self.publish(5).open("wb") as stream:
            stream.truncate(ship.MAX_BYTES + 1)
        self.assertEqual(self.scan(lambda _: self.fail("attempted to post"))["rejected"], 4)
        self.assertTrue((self.root / "rejected" / (block(2)["hash"] + ".json")).is_symlink())

    def test_no_symlink_spool_destination(self):
        (self.root / "sent").symlink_to(self.root, target_is_directory=True)
        with self.assertRaises(OSError):
            self.scan(accepted)

    @patch("ship.time.sleep")
    @patch("ship.http.client.HTTPConnection")
    def test_cli_loopback_only_and_no_secret_output(self, connect, _sleep):
        self.publish()
        output = io.StringIO()
        secret = "local-testing-only-" + "x" * 24
        args = ["ship.py", "--once", "--project", "test", "--port", "4270", "--spool", str(self.root)]
        response = connect.return_value.getresponse.return_value
        response.read.return_value = b"{}"
        with patch.dict(os.environ, DCN_LIVE_KEY=secret), patch("sys.argv", args), \
                contextlib.redirect_stdout(output):
            for status, code in ((302, 1), (403, 1), (429, 2)):
                response.status = status
                self.assertEqual(ship.main(), code)
            response.status = 200
            response.read.return_value = json.dumps(dict(block(), covered_transactions=0)).encode()
            self.assertEqual(ship.main(), 0)
        self.assertNotIn(secret, output.getvalue())
        self.assertEqual(connect.call_count, 4)
        connect.assert_called_with("127.0.0.1", 4270, timeout=30)
        call = connect.return_value.request.call_args
        self.assertEqual(call.args, ("POST", "/chain/contracts/live-calls"))
        self.assertEqual(call.kwargs["headers"]["X-DCN-Contracts-Key"], secret)
        self.assertEqual(call.kwargs["headers"]["X-DCN-Project"], "test")


if __name__ == "__main__":
    unittest.main()
