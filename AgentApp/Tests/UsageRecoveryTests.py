"""Offline ledger admission, abrupt relay exit and recovery across processes."""
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Barrier, Event, Thread
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.parse import urlsplit
from uuid import uuid4

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import budget_guard as guard

AT = 1797249141  # 2026-12-14, off peak in UTC+8
REQUEST = {"model": "deepseek-flash", "input": "probe", "max_output_tokens": 500}
LIMITS = (1, 1, 1)


class Peer(BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.server.posts.append((self.path, json.loads(body)))
        self.server.seen.set()
        self.server.release.wait(15)


def attempt(root, port, *, work=1, limits=LIMITS, retry=True, inputs=6000, now=AT, cancel=False, settle=False):
    # A new Handler AND a new relay server on every call force recovery from disk.
    h = object.__new__(guard.Handler)
    h.server = SimpleNamespace(policy=root / "sessions.json")
    h.endpoint = SimpleNamespace(counter=SimpleNamespace(deepseek=True), limits=limits,
                                 upstream=urlsplit(f"http://127.0.0.1:{port}/v1"))
    h.billing_context = dict(project_id="p", session_id="s", agent_id="a",
                             session_work={"id": "slot", "number": work})
    h.native_retry, h.attempts = retry, 0
    h.receipt, h.billing_ticket, h.binding_task = uuid4().hex, None, None
    h.headers, h.preflight, h.route_meta = {}, {}, {}
    h.meter_agent, h.upstream_authorization = "a", ""
    h.disconnected = lambda: cancel
    events = []

    def complete(agent, req, counted, paid):
        h.sent = True
        h.provider_usage(req, {"status": "completed",
                               "usage": {"input_tokens": counted, "input_tokens_details": {"cached_tokens": 0},
                                         "output_tokens": 10}})
        return True

    if settle:
        h.send_upstream = complete
    with patch.object(guard.time, "time", return_value=now), patch.object(guard, "event", lambda **v: events.append(v)):
        h.forward_once("a", dict(REQUEST), inputs)
    return [e["task_usage"] for e in events if e.get("kind") == "task_usage"]


class UsageRecovery(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def test_reconnect_and_native_correction_share_the_persisted_limit(self):
        path = self.root / "provider-usage.jsonl"
        fresh = lambda: guard.task_usage.Ledger(path)
        # A paid native correction exhausts the task's one slot even in a new relay.
        attempt(self.root,0,limits=(0,0,1),retry=True,settle=True)
        row, = map(json.loads, path.read_bytes().splitlines())
        self.assertTrue(row["retry"])
        self.assertFalse(fresh().claim_connection_retry(row["task"],1))
        # Conversely, an unsent reconnect has no charge, but also consumes
        # the task's retry admission. Test both the hint and actual reserve.
        other = "a1"*32
        self.assertTrue(fresh().claim_connection_retry(other,1))
        self.assertFalse(fresh().correction_available(bytes(32),other,1))
        with self.assertRaises(guard.task_usage.BudgetRejected):
            fresh().reserve(other,REQUEST["model"],(0,0,1),True,100,500,AT)
        self.assertTrue(fresh().correction_available(bytes(32),other,2))
        self.assertEqual(len(path.read_bytes().splitlines()),1)

    def test_one_correction_per_turn_across_cold_relays(self):
        path = self.root / "provider-usage.jsonl"
        turn = bytes.fromhex("ab"*32)
        billing = "cd"*32
        receipt, fresh = bytes.fromhex("01"*32), bytes.fromhex("02"*32)
        proposal = bytes.fromhex("03"*32)
        ledgers = [guard.task_usage.Ledger(path) for _ in range(8)]
        start, ready = Barrier(len(ledgers), timeout=10), Barrier(len(ledgers), timeout=10)

        def claim(ledger):
            start.wait()
            self.assertFalse(ledger.rejected_proposal(turn,proposal))
            ready.wait()
            return ledger.issue_correction(turn, billing, receipt,proposal)

        with ThreadPoolExecutor(max_workers=len(ledgers)) as pool:
            self.assertEqual(sum(pool.map(claim, ledgers)), 1)
        restored = guard.task_usage.Ledger(path)
        self.assertTrue(restored.rejected_proposal(turn,proposal))
        self.assertFalse(restored.rejected_proposal(turn,bytes(32)))
        self.assertFalse(restored.issue_correction(turn, billing, fresh,proposal))
        self.assertFalse(restored.consume_correction(turn, "ef"*32, receipt,proposal))
        self.assertFalse(restored.consume_correction(turn, billing, fresh,proposal))
        self.assertFalse(restored.consume_correction(turn,billing,receipt,bytes(32)))
        with ThreadPoolExecutor(max_workers=len(ledgers)) as pool:
            self.assertEqual(sum(pool.map(lambda db:db.consume_correction(turn,billing,receipt,proposal),ledgers)),1)
        self.assertFalse(restored.consume_correction(turn,billing,receipt,proposal))
        other = bytes.fromhex("bc"*32)
        self.assertFalse(restored.consume_correction(other, billing, fresh,proposal))
        self.assertFalse(restored.issue_correction(other, billing, receipt,proposal))
        self.assertTrue(restored.issue_correction(other, billing, fresh,proposal))
        self.assertTrue(restored.consume_correction(other, billing, fresh,proposal))
        self.assertFalse(path.exists() and path.stat().st_size, "A claim alone counted as provider usage")
        with guard.task_usage.sqlite3.connect(restored.holds) as db:
            self.assertEqual(db.execute("SELECT count(*) FROM holds").fetchone()[0], 0)
            self.assertEqual(db.execute("SELECT count(*) FROM consumed_corrections").fetchone()[0], 2)
            db.execute("DROP TABLE consumed_corrections")
        db.close()
        corrupt = guard.task_usage.Ledger(path)
        with self.assertRaises(guard.task_usage.BudgetRejected):
            corrupt.rejected_proposal(turn,proposal)
        with self.assertRaises(guard.task_usage.BudgetRejected):
            corrupt.consume_correction(turn, billing, receipt,proposal)

    def test_concurrent_cold_start(self):
        # Each relay owns a different Ledger and lock. Two half-fen reservations fit exactly.
        ledgers = [guard.task_usage.Ledger(self.root / "provider-usage.jsonl") for _ in range(8)]
        start = Barrier(len(ledgers), timeout=10)
        opened, peer_done = Event(), Event()
        connect = guard.task_usage.sqlite3.connect
        self.assertEqual(guard.task_usage.price(REQUEST["model"], AT, 3000, 0, 500), 5_000_000)

        def pause_creator(*args, **kwargs):
            # Stop the first writer at file creation, before its first schema statement.
            db = connect(*args, **kwargs)
            if not opened.is_set():
                opened.set()
                peer_done.wait(2)
            return db

        def reserve(ledger):
            start.wait()
            if ledger is not ledgers[0]:
                self.assertTrue(opened.wait(5), "No database was opened")
            try:
                return ledger.reserve("shared", REQUEST["model"], (1, 0, -1), False, 3000, 500, AT)
            except guard.task_usage.BudgetRejected as exc:
                self.assertIn("任务预算", str(exc), repr(exc.__cause__))
                return None
            finally:
                if ledger is not ledgers[0]:
                    peer_done.set()

        with patch.object(guard.task_usage.sqlite3, "connect", pause_creator):
            with ThreadPoolExecutor(max_workers=len(ledgers)) as pool:
                tokens = [token for token in pool.map(reserve, ledgers) if token is not None]
        self.assertEqual(len(tokens), 2)
        self.assertEqual(len(set(tokens)), 2)

    def test_killed_after_submission(self):
        with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as peer:
            peer.posts, peer.seen, peer.release = [], Event(), Event()
            thread = Thread(target=peer.serve_forever, daemon=True)
            thread.start()
            try:
                with subprocess.Popen([sys.executable, "-B", __file__, "--send", str(self.root), str(peer.server_port)],
                                      stderr=subprocess.PIPE, text=True) as child:
                    try:
                        seen = peer.seen.wait(10)
                        alive = child.poll() is None
                    finally:
                        if child.poll() is None:
                            child.kill()
                        _, errors = child.communicate(timeout=5)
                    self.assertTrue(seen and alive and child.returncode, errors)
                self.assertEqual(peer.posts, [("/v1/responses", REQUEST)])
                # Keep the endpoint reachable. Any unexpected repeat will be recorded immediately.
                peer.release.set()
                for name, work, cap, retry in (("task", 1, (1, 0, -1), False),
                                               ("daily", 2, (0, 1, -1), False),
                                               ("retry", 1, (0, 0, 1), True)):
                    with self.subTest(gate=name):
                        with self.assertRaises(guard.task_usage.BudgetRejected) as rejected:
                            attempt(self.root, peer.server_port, work=work, limits=cap, retry=retry)
                        held = rejected.exception.totals
                        self.assertEqual(held["daily_held_nano_cny"], 8_000_000)
                        self.assertEqual(held["held_nano_cny"], 8_000_000 if work == 1 else 0)
                        self.assertNotIn("cost_nano_cny", held)
                        self.assertEqual(held["daily_cost_nano_cny"], 0)
                self.assertEqual(len(peer.posts), 1)
            finally:
                peer.release.set()
                peer.shutdown()
                thread.join()

        # 8,000,000 held, 100 inputs + 10 outputs actually billed per confirmed receipt.
        unit = guard.task_usage.price(REQUEST["model"], AT, 100, 0, 10)
        for n in (1, 2):
            (usage,) = attempt(self.root, 0, inputs=100, retry=False, settle=True, limits=(0, 0, -1))
            self.assertEqual((usage["requests"], usage["unknown_requests"], usage["retries"]), (1 + n, 1, 1))
            self.assertEqual((usage["held_nano_cny"], usage["daily_held_nano_cny"]), (8_000_000, 8_000_000))
            self.assertEqual((usage["cost_nano_cny"], usage["daily_cost_nano_cny"]), (n * unit, n * unit))
        tomorrow = AT + 86400
        (other,) = attempt(self.root, 0, work=2, now=tomorrow, settle=True)
        self.assertEqual((other["held_nano_cny"], other["daily_held_nano_cny"]), (0, 0))
        with self.assertRaises(guard.task_usage.BudgetRejected):
            attempt(self.root, 0, limits=(1, 0, -1), now=tomorrow, retry=False, cancel=True)

    def test_cancel_before_send_and_settle(self):
        self.assertEqual(attempt(self.root, 0, cancel=True), [])
        (usage,) = attempt(self.root, 0, settle=True)
        self.assertEqual((usage["requests"], usage["retries"], usage["unknown_requests"]), (1, 1, 0))
        self.assertEqual((usage["held_nano_cny"], usage["daily_held_nano_cny"]), (0, 0))
        self.assertEqual(usage["cost_nano_cny"], guard.task_usage.price(REQUEST["model"], AT, 6000, 0, 10))
        with self.assertRaises(guard.task_usage.BudgetRejected):
            attempt(self.root, 0, limits=(1, 0, -1), retry=False, cancel=True)

    def test_empty_journal_before_first_reservation(self):
        child = subprocess.run([sys.executable, "-B", __file__, "--empty", str(self.root)], timeout=12)
        self.assertEqual(child.returncode, 72)
        journal = self.root / "provider-usage.jsonl"
        self.assertEqual(journal.read_bytes(), b"")
        self.assertTrue(guard.task_usage.Ledger(journal).holds.is_file())
        (usage,) = attempt(self.root, 0, settle=True)
        self.assertEqual((usage["requests"], usage["unknown_requests"], usage["held_nano_cny"]), (1, 0, 0))
        self.assertEqual(len(journal.read_bytes().splitlines()), 1)

    def test_durable_receipt_before_reservation_commit(self):
        # The receipt is on disk, but the process has not committed the hold deletion.
        child = subprocess.run([sys.executable, "-B", __file__, "--synced", str(self.root)], timeout=12)
        self.assertEqual(child.returncode, 73)
        journal = self.root / "provider-usage.jsonl"
        (row,) = [json.loads(line) for line in journal.read_bytes().splitlines()]
        self.assertEqual(row["cost_nano_cny"], guard.task_usage.price(REQUEST["model"], AT, 6000, 0, 10))
        # A denial during reconciliation must not lose the receipt or retain a double charge.
        with self.assertRaises(guard.task_usage.BudgetRejected):
            attempt(self.root, 0, retry=False, cancel=True)
        (usage,) = attempt(self.root, 0, inputs=100, retry=False, settle=True)
        self.assertEqual((usage["requests"], usage["unknown_requests"], usage["retries"]), (2, 0, 1))
        self.assertEqual((usage["held_nano_cny"], usage["daily_held_nano_cny"]), (0, 0))
        expected = row["cost_nano_cny"] + guard.task_usage.price(REQUEST["model"], AT, 100, 0, 10)
        self.assertEqual((usage["cost_nano_cny"], usage["daily_cost_nano_cny"]), (expected, expected))
        self.assertEqual(len(journal.read_bytes().splitlines()), 2)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--send"]:
        attempt(Path(sys.argv[2]), int(sys.argv[3]))
    elif sys.argv[1:2] in (["--synced"], ["--empty"]):
        sync = os.fsync
        journal = Path(sys.argv[2]) / "provider-usage.jsonl"

        def crash_after_sync(fd):
            sync(fd)
            info = os.fstat(fd)
            if journal.exists() and os.path.samestat(info, journal.stat()):
                if sys.argv[1] == "--empty" and not info.st_size:
                    os._exit(72)
                if sys.argv[1] == "--synced" and info.st_size:
                    os._exit(73)

        with patch.object(guard.task_usage.os, "fsync", crash_after_sync):
            attempt(Path(sys.argv[2]), 0, settle=True)
    else:
        unittest.main()
