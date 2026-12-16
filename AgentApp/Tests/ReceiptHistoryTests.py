"""Measure real file reads and enumerations through the relay's public projections."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
import os
from pathlib import Path
import sys
import tempfile
from time import perf_counter
import unittest
from unittest.mock import patch

from RecoveredReadTests import RecoveredReadFixture, digest
from TicketWorkStateTests import ReceiptManifest, fixture_path, publish_origin, save

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import ticket_context


@contextmanager
def measured():
    reads, scans = [], []
    original, scan, listing = Path.read_bytes, os.scandir, os.listdir

    def watched(path):
        reads.append(path)
        return original(path)

    def count(fn):
        def wrapper(path="."):
            scans.append(path)
            return fn(path)
        return wrapper

    with patch.object(Path, "read_bytes", watched), patch.object(os, "scandir", count(scan)), \
            patch.object(os, "listdir", count(listing)):
        yield reads, scans


def progress(f):
    return ticket_context.tool_progress(ticket_context.io_path(f.root), f.project, f.actor, f.thread,
                                        1, f.revision, ["src"], [])[0]


def build(f, index):
    return f.receipt(str(index), "morning", "ticket_build", {"system": "go", "cwd": "."},
                     {"kind": "build", "ok": True, "candidate_version": digest(str(index).encode()),
                      "exit_code": 0, "mode": "default"})


def store_build(receipt):
    path, row = receipt
    save(path, row, create_parent=False)
    return ReceiptManifest.entry(path)


def seed_builds(f, count):
    start = perf_counter()
    # Keep the fixture clock and manifest on this thread. Only independent
    # file writes and read-backs overlap. map yields in original call order.
    with ThreadPoolExecutor(max_workers=2) as pool:
        for first in range(f.clock, count, 128):
            batch = [build(f, i) for i in range(first, min(first + 128, count))]
            if first == 0:
                path, _ = batch[0]
                fixture_path(path).parent.mkdir(parents=True, exist_ok=True)
            f.manifest.entries.update(pool.map(store_build, batch))
    print(f"history={count} seed_batch_s={perf_counter()-start:.3f}", flush=True)


class ReceiptHistory(unittest.TestCase):
    def test_history_size_and_one_long_revision(self):
        with tempfile.TemporaryDirectory(prefix="receipt-history-") as directory:
            f = RecoveredReadFixture(Path(directory), None)
            manifest = f.manifest
            for size in (1000,16384,20000):
                seed_builds(f, size)
                self.assertEqual(len(manifest.entries), size)
                index = size - 1
                all_refs = manifest.entries
                latest = next(reversed(all_refs))
                manifest.entries = {latest:all_refs[latest]}
                manifest.publish()
                manifest.entries = all_refs
                with measured() as (reads, scans):
                    state = progress(f)
                files = [p for p in reads if "project-tool-runs" in p.parts]
                self.assertEqual(scans, [])
                self.assertEqual([p.stem for p in files], [latest])
                self.assertEqual(state["last_build"]["call_id"],str(index))
                print(f"history={index+1} active=1 reads={len(reads)} receipts={len(files)} scans={len(scans)}", flush=True)
            start = perf_counter()
            manifest.publish()
            print(f"history=20000 publish_s={perf_counter()-start:.3f}", flush=True)
            for expected in (19997,0):  # three headers are already warm
                start = perf_counter()
                with measured() as (reads, scans):
                    state = progress(f)
                count = sum("project-tool-runs" in p.parts for p in reads)
                self.assertEqual(scans, [])
                self.assertEqual(count,expected)
                self.assertEqual(state["last_build"]["call_id"],"19999")
                print(f"history=20000 active=20000 reads={len(reads)} receipts={count} scans={len(scans)} "
                      f"projection_s={perf_counter()-start:.3f}", flush=True)
            start = perf_counter()
        print(f"history=20000 cleanup_s={perf_counter()-start:.3f}", flush=True)

    def test_signed_origin_without_enumeration(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            origin = dict(thread="lead-thread",turn="初始回合",userRequest="Check")
            ticket = dict(project="demo",requester="lead",number=1,origin=origin)
            peer = dict(ticket,number=2,responder="test",title="Check",events=[dict(action=a) for a in
                        ("create","accept","deliver","sign")])
            save(root / "collaborations/2.json",peer)
            save(root / "collaborations/3.json",dict(peer,number=3,project="other"))
            save(root / "collaborations/4.json",dict(peer,number=4,origin=dict(origin,turn="other")))
            save(root / "collaborations/5.json",dict(peer,number=5,parentNumber=1))
            context = dict(callable_sessions=[dict(id="test",name="Verifier")])

            def siblings(expected):
                with measured() as (reads, scans):
                    rows = ticket_context.sibling_assignments(ticket_context.io_path(root),ticket,context,[],set())
                self.assertEqual([(r["number"],r["status"]) for r in rows],expected)
                self.assertEqual(scans,[])
                return [p.name for p in reads if p.parent.name == "collaborations"]

            siblings([])
            path = publish_origin(root,"demo","lead",origin,[1,2])
            self.assertEqual(siblings([(2,"signed")]),["2.json"])
            save(path,dict(json.loads(path.read_bytes()),thread="foreign"))
            self.assertEqual(siblings([]),[])
            publish_origin(root,"demo","lead",origin,[1,2,3,4,5])
            siblings([(2,"signed")])
            path.unlink()
            siblings([])

    def test_warm_scan_atomic_replacement_and_deletion(self):
        with tempfile.TemporaryDirectory(prefix="receipt-replacement-") as directory:
            f = RecoveredReadFixture(Path(directory), None)
            profile = ticket_context.io_path(f.root)
            receipts = profile / "project-tool-runs" / digest(f.actor.encode())
            count = 1100
            seed_builds(f, count)
            self.assertEqual(len(f.manifest.entries), count)
            f.manifest.publish()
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
            self.assertIsNone(progress(f)["last_build"],"stale digest authorized a different receipt")
            f.manifest.add(f.root / "project-tool-runs" / receipts.name / name)
            self.assertEqual(snapshot(latest, 1), "a"*64)
            self.assertEqual(snapshot(latest, 0), "a"*64)
            # Replacing a row by a foreign revision must drop the prior evidence as well.
            data = json.loads(old)
            data["ticketRevision"] += 1
            replacement.write_text(json.dumps(data), encoding="utf-8")
            replacement.replace(target)
            f.manifest.add(f.root / "project-tool-runs" / receipts.name / name)
            previous = digest(str(count-2).encode())
            self.assertEqual(snapshot(count-2, 1), previous)
            replacement.write_bytes(old)
            replacement.replace(target)
            f.manifest.add(f.root / "project-tool-runs" / receipts.name / name)
            self.assertEqual(snapshot(latest, 1), expected)
            target.unlink()
            self.assertIsNone(progress(f)["last_build"],"missing referenced failure could hide a newer result")
            del f.manifest.entries[target.stem]
            f.manifest.publish()
            self.assertEqual(snapshot(count-2, 0), previous)
            f.manifest.path.unlink()
            with measured() as (reads, scans):
                self.assertIsNone(progress(f)["last_build"])
            self.assertFalse(scans or any("project-tool-runs" in p.parts for p in reads))


if __name__ == "__main__":
    unittest.main()
