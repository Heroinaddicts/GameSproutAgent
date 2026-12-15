"""Exercise the live receipt reader beyond the previous 1,024-entry cache."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from RecoveredReadTests import RecoveredReadFixture, digest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import ticket_context


class ReceiptHistory(unittest.TestCase):
    def test_warm_scan_atomic_replacement_and_deletion(self):
        with tempfile.TemporaryDirectory() as directory:
            f = RecoveredReadFixture(Path(directory), None)
            profile = ticket_context.io_path(f.root)
            receipts = profile / "project-tool-runs" / digest(f.actor.encode())
            count = 1100
            for index in range(count):
                f.record(str(index), "morning", "ticket_build", {"system": "go", "cwd": "."},
                         {"kind": "build", "ok": True, "candidate_version": digest(str(index).encode()),
                          "exit_code": 0, "mode": "default"})
            reads = []
            original = Path.read_bytes

            def watched(path):
                if path.parent == receipts:
                    reads.append(path)
                return original(path)

            def snapshot(expected, expected_reads):
                reads.clear()
                with patch.object(Path, "read_bytes", watched):
                    state, _ = ticket_context.tool_progress(profile, f.project, f.actor, f.thread,
                                                            1, f.revision, ["src"], [])
                self.assertEqual(len(reads), expected_reads)
                self.assertEqual(state["last_build"]["call_id"], str(expected))
                return state["last_build"]["candidate_version"]

            latest = str(count-1)
            expected = digest(latest.encode())
            self.assertEqual(snapshot(latest, count), expected)
            self.assertEqual(snapshot(latest, 0), expected)
            name = digest("\0".join((f.thread, "morning", latest)).encode()) + ".json"
            target = receipts / name
            old = target.read_bytes()
            replacement = target.with_suffix(".pending")
            replacement.write_bytes(old.replace(expected.encode(), b"a"*64))
            replacement.replace(target)
            self.assertEqual(snapshot(latest, 1), "a"*64)
            self.assertEqual(snapshot(latest, 0), "a"*64)
            # Replacing a row by a foreign revision must drop the prior evidence as well.
            data = json.loads(old)
            data["ticketRevision"] += 1
            replacement.write_text(json.dumps(data), encoding="utf-8")
            replacement.replace(target)
            previous = digest(str(count-2).encode())
            self.assertEqual(snapshot(count-2, 1), previous)
            replacement.write_bytes(old)
            replacement.replace(target)
            self.assertEqual(snapshot(latest, 1), expected)
            target.unlink()
            self.assertEqual(snapshot(count-2, 0), previous)


if __name__ == "__main__":
    unittest.main()
