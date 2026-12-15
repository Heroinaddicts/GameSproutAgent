"""Offline tests of the relay's bounded recovery records."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import recovery_memory as memory
from recovery_policy import PROTOCOL_HINTS


def protocol_store(path):
    return memory.Memory(path, PROTOCOL_HINTS)


SCOPE = "a" * 64
OTHER = "b" * 64
NOW = 1800000000
ROW = dict(scope=SCOPE, code="batch", failures=1, format_passed=0, failed_at=NOW)


class RecoveryMemoryTests(unittest.TestCase):
    def setUp(self):
        root = TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.path = Path(root.name) / "memory.json"
        clock = patch.object(memory.time, "time", return_value=NOW)
        self.now = clock.start()
        self.addCleanup(clock.stop)

    def test_restart_and_late_confirmations(self):
        store = protocol_store(self.path)
        self.assertEqual(store.snapshot(SCOPE), {})
        self.assertFalse(store.confirm_format(SCOPE, "batch", 0))
        self.assertFalse(self.path.exists())
        self.assertTrue(store.reject(SCOPE, "batch"))
        self.assertEqual(json.loads(self.path.read_bytes()), {"version": 1, "entries": [ROW]})
        self.assertTrue(store.confirm_format(SCOPE, "batch", 1))
        self.assertTrue(store.reject(OTHER, "batch"))
        store = protocol_store(self.path)
        self.assertEqual(store.snapshot(SCOPE), {"batch": (1, 1)})
        self.assertEqual(store.snapshot(OTHER), {"batch": (1, 0)})
        self.assertTrue(store.reject(SCOPE, "batch"))
        self.assertFalse(store.confirm_format(SCOPE, "batch", 1))
        self.assertFalse(store.confirm_format(SCOPE, "section_size", 2))
        self.assertEqual(protocol_store(self.path).snapshot(SCOPE), {"batch": (2, 0)})

    def test_only_digests_fixed_codes_and_exact_integer_counts(self):
        store = protocol_store(self.path)
        for scope in ("private text", SCOPE.upper(), SCOPE + "\n", "f" * 63, "g" * 64, [], None):
            self.assertFalse(store.reject(scope, "batch"))
            self.assertFalse(store.confirm_format(scope, "batch", 1))
            self.assertEqual(store.snapshot(scope), {})
        for code in ("private text", "BATCH", "batch ", "", True, None, {}):
            self.assertFalse(store.reject(SCOPE, code))
            self.assertFalse(store.confirm_format(SCOPE, code, 1))
        self.assertFalse(self.path.exists())
        for code in ("batch", "checkpoint", "repeat_read", "output_limit", "tool_unavailable",
                     "section_size", "section_fields", "write_mode"):
            self.assertTrue(store.reject(SCOPE, code))
        before = self.path.read_bytes()
        for count in (True, 1.0, "1", [], None, 0, -1):
            self.assertFalse(store.confirm_format(SCOPE, "batch", count))
        self.assertEqual(self.path.read_bytes(), before)
        self.assertEqual(protocol_store(self.path).snapshot(SCOPE), dict.fromkeys(PROTOCOL_HINTS, (1, 0)))

    def test_expiration_uses_last_failure_not_confirmation(self):
        store = protocol_store(self.path)
        self.assertTrue(store.reject(SCOPE, "batch"))
        self.assertTrue(store.reject(OTHER, "batch"))
        self.now.return_value += 30 * 86400 - 1
        self.assertTrue(store.confirm_format(SCOPE, "batch", 1))
        self.assertTrue(store.reject(OTHER, "batch"))
        self.now.return_value += 1
        self.assertEqual(store.snapshot(SCOPE), {})
        store = protocol_store(self.path)
        self.assertFalse(store.confirm_format(SCOPE, "batch", 1))
        self.assertEqual(store.snapshot(OTHER), {"batch": (2, 0)})
        self.assertTrue(store.reject(SCOPE, "batch"))
        self.assertEqual(store.snapshot(SCOPE), {"batch": (1, 0)})
        self.assertEqual(len(json.loads(self.path.read_bytes())["entries"]), 2)

    def test_capacity_keeps_recent_failures_even_in_the_same_second(self):
        scopes = [f"{index:064x}" for index in range(129)]
        self.path.write_bytes(json.dumps({"version": 1, "entries": [
            dict(ROW, scope=scope) for scope in scopes[:-1]]}).encode())
        store = protocol_store(self.path)
        self.assertTrue(store.reject(scopes[0], "batch"))
        self.assertTrue(store.confirm_format(scopes[1], "batch", 1))
        self.assertTrue(store.reject(scopes[-1], "batch"))
        store = protocol_store(self.path)
        self.assertEqual(len(json.loads(self.path.read_bytes())["entries"]), 128)
        self.assertEqual(store.snapshot(scopes[0]), {"batch": (2, 0)})
        self.assertEqual(store.snapshot(scopes[1]), {})
        self.assertEqual(store.snapshot(scopes[-1]), {"batch": (1, 0)})

    def test_bad_file_is_ignored_and_replaced_with_only_new_facts(self):
        data = {"version": 1, "entries": [ROW]}
        bad = [dict(data, version=v) for v in (True, 1.0, 2)]
        bad += [dict(data, extra="private text"), dict(data, entries={}), {}, [], None]
        for raw in [b"{", b"\xff", b"[" * 5000, b" " * 65537 + json.dumps(data).encode(),
                    *(json.dumps(item).encode() for item in bad)]:
            self.path.write_bytes(raw)
            store = protocol_store(self.path)
            self.assertEqual(store.snapshot(SCOPE), {})
            self.assertTrue(store.reject(SCOPE, "batch"))
            self.assertEqual(json.loads(self.path.read_bytes()), data)

    def test_untrusted_rows_never_survive_the_next_save(self):
        changes = (
            {"scope": "private text"}, {"code": "private text"}, {"extra": "private text"},
            {"code": []}, {"failures": True}, {"format_passed": False}, {"failed_at": True},
            {"failures": 0}, {"format_passed": -1}, {"failures": 1.0}, {"failed_at": NOW + 1},
            {"failures": memory.MAX_COUNT + 1}, {"format_passed": memory.MAX_COUNT + 1})
        invalid = [{**ROW, "scope": f"{i:064x}", **change} for i, change in enumerate(changes)]
        valid = dict(ROW, scope=OTHER)
        self.path.write_bytes(json.dumps({"version": 1, "entries": [valid, *invalid, [], {}, None]}).encode())
        store = protocol_store(self.path)
        self.now.return_value += 1
        for row in invalid:
            self.assertEqual(store.snapshot(row["scope"]), {})
        self.assertTrue(store.confirm_format(OTHER, "batch", 1))
        self.assertEqual(json.loads(self.path.read_bytes())["entries"], [dict(valid, format_passed=1)])

    def test_counter_bounds(self):
        row = dict(ROW, failures=memory.MAX_COUNT, format_passed=memory.MAX_COUNT)
        self.path.write_bytes(json.dumps({"version": 1, "entries": [row]}).encode())
        store = protocol_store(self.path)
        self.assertFalse(store.confirm_format(SCOPE, "batch", memory.MAX_COUNT))
        self.assertTrue(store.reject(SCOPE, "batch"))
        self.assertEqual(protocol_store(self.path).snapshot(SCOPE), {"batch": (memory.MAX_COUNT, 0)})

    def test_write_failure_preserves_previous_file_and_snapshot(self):
        store = protocol_store(self.path)
        self.assertTrue(store.reject(SCOPE, "batch"))
        before = self.path.read_bytes()
        with patch.object(memory.os, "replace", side_effect=OSError):
            self.assertFalse(store.reject(SCOPE, "batch"))
            self.assertFalse(store.confirm_format(SCOPE, "batch", 1))
        self.assertEqual(list(self.path.parent.iterdir()), [self.path])
        self.assertEqual(self.path.read_bytes(), before)
        self.assertEqual(store.snapshot(SCOPE), {"batch": (1, 0)})
        self.assertTrue(store.confirm_format(SCOPE, "batch", 1))
        self.assertFalse(protocol_store(self.path / "missing").reject(SCOPE, "batch"))
        self.assertEqual(protocol_store(self.path.parent).snapshot(SCOPE), {})

    def test_threaded_updates_survive_restart(self):
        store = protocol_store(self.path)
        with ThreadPoolExecutor(max_workers=6) as workers:
            self.assertTrue(all(workers.map(lambda _: store.reject(SCOPE, "batch"), range(18))))
            self.assertTrue(all(workers.map(lambda _: store.confirm_format(SCOPE, "batch", 18), range(12))))
        self.assertEqual(protocol_store(self.path).snapshot(SCOPE), {"batch": (18, 12)})


if __name__ == "__main__":
    unittest.main()
