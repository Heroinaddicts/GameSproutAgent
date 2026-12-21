"""Measure real file reads and enumerations through the relay's public projections."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
import os
import shutil
from pathlib import Path
import sys
import tempfile
from time import perf_counter
import unittest
from unittest.mock import patch

from RecoveredReadTests import RecoveredReadFixture, digest
from TicketWorkStateTests import ReceiptManifest, encode, fixture_path, publish_build_inputs, publish_origin, save

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import ticket_context


@contextmanager
def measured():
    reads, scans = [], []
    original, scan, listing = ticket_context.read_state_bytes, os.scandir, os.listdir

    def watched(path):
        reads.append(path)
        return original(path)

    def count(fn):
        def wrapper(path="."):
            scans.append(path)
            return fn(path)
        return wrapper

    with patch.object(ticket_context, "read_state_bytes", watched), patch.object(os, "scandir", count(scan)), \
            patch.object(os, "listdir", count(listing)):
        yield reads, scans


def progress(f):
    return ticket_context.tool_progress(ticket_context.io_path(f.root), f.project, f.actor, f.thread,
                                        1, f.revision, ["src"], [])[0]


def executed(f,key):
    target = dict(system="go",cwd="src",mode="default")
    version = publish_build_inputs(f.manifest.path.parent,f.workspace,"inventory-workspace",2,f.actor,
                                   f.thread,"morning",key,target)
    f.record(key,"morning","ticket_build",target,
             dict(target,kind="build",ok=True,exit_code=0,candidate_version=version,reused=False,
                  original_call_id=key,evidence_kind="executed"),processCandidate=version)


def build(f, index):
    target = dict(system="go",cwd=".",mode="default")
    version = digest(str(index).encode())
    return f.receipt(str(index), "morning", "ticket_build", target,
                     dict(target,kind="build",ok=True,candidate_version=version,exit_code=0,
                          original_call_id=str(index),reused=False,evidence_kind="executed"),
                     processCandidate=version,processAction=digest(("go-"+str(index)).encode()))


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


@contextmanager
def writer(path, share):
    import _winapi
    # Keep DELETE access throughout the read, as in a Windows atomic rename.
    delete_access = 0x10000
    handle = _winapi.CreateFile(str(path), _winapi.GENERIC_WRITE | delete_access,
                                share, 0, _winapi.OPEN_EXISTING, 0, 0)
    try:
        yield
    finally:
        _winapi.CloseHandle(handle)


class ReceiptHistory(unittest.TestCase):
    def test_current_binding_only(self):
        with tempfile.TemporaryDirectory() as directory:
            f = RecoveredReadFixture(Path(directory),None)
            private = f.manifest.path.parent
            identity = fixture_path(private/"identity.json")
            current = identity.read_bytes()
            executed(f,"proof")
            self.assertTrue(progress(f)["last_build"]["current"])
            for field in ("group","projectRoot"):
                damaged=json.loads(current)
                if field=="group":
                    damaged[field]="retired"
                else:
                    damaged.pop(field)
                save(private/"identity.json",damaged)
                with self.assertRaises(ValueError):
                    progress(f)
                self.assertEqual(json.loads(identity.read_bytes()),damaged)
                identity.write_bytes(current)
            imports=fixture_path(private/"imports.json")
            imports.write_bytes(b'{"files":{}}')
            with self.assertRaises(ValueError):
                progress(f)
            self.assertEqual(imports.read_bytes(),b'{"files":{}}')
            imports.unlink()
            self.assertTrue(progress(f)["last_build"]["current"])
            for changes in (dict(importsVersion=digest(b"")),dict(ticketDirectory=str(Path(directory)/"unrelated"))):
                f.record("foreign","morning","ticket_build",dict(system="go",cwd="src"),
                         dict(kind="build",ok=True,exit_code=0,candidate_version=digest(b"foreign")),**changes)
                self.assertIsNone(progress(f)["last_build"],changes)
                self.assertTrue(progress(f)["receipt_evidence_unavailable"],changes)

    def test_failed_verification_requires_same_target_and_candidate(self):
        with tempfile.TemporaryDirectory() as directory:
            f = RecoveredReadFixture(Path(directory), None)
            candidates = {}
            def report(key, ok=True, candidate="a", system="cmake", cwd="src", mode="test", reused=False):
                target = dict(system=system,cwd=cwd,mode=mode)
                fixture_path(f.workspace/f.path).write_bytes(candidate.encode())
                version = digest(json.dumps([(f.path,digest(candidate.encode()))],separators=(",",":")).encode())
                candidates[candidate] = version
                if ok and not reused:
                    self.assertEqual(publish_build_inputs(f.manifest.path.parent,f.workspace,"inventory-workspace",
                                     2,f.actor,f.thread,"morning",key,target),version)
                f.record(key,"morning","ticket_build",target,
                         dict(target,kind="build",ok=ok,candidate_version=version,exit_code=0 if ok else 1,
                              evidence_kind="prior_success" if reused else "executed",reused=reused,
                              original_call_id="old-success" if reused else key,source_read_only=True),
                         status="completed" if ok else "failed",processCandidate=version)
            report("red",False)
            self.assertEqual(progress(f)["last_failure"]["call_id"], "red")
            for field, value in (("cwd","."),("mode","default"),("system","go"),("reused",True)):
                report("green-"+field,**{field:value})
                with self.subTest(field=field):
                    state = progress(f)
                    self.assertEqual((state["last_failure"] or {}).get("call_id"),"red")
                    self.assertEqual(state["unresolved_build_count"],1)
                    self.assertEqual([row["call_id"] for row in state["unresolved_build_failures"]],["red"])
            report("red-b",False,candidate="b",cwd="other")
            self.assertEqual(progress(f)["unresolved_build_count"],2)
            report("cached-green-a",candidate="a",reused=True)
            self.assertEqual(progress(f)["unresolved_build_count"],2)
            report("green-other",candidate="b",cwd="other")
            state = progress(f)
            self.assertEqual(state["unresolved_build_count"],1)
            self.assertEqual(state["last_failure"]["call_id"],"red")
            report("green-new-candidate",candidate="b")
            state = progress(f)
            self.assertIsNone(state["last_failure"])
            self.assertEqual(state.get("unresolved_build_count",0),0)
            self.assertFalse(state.get("unresolved_build_failures"))
            self.assertEqual([(r["call_id"],r["candidate_version"]) for r in state["build_failure_history"]],
                             [("red",candidates["a"]),("red-b",candidates["b"])])

    def test_trusted_read_only_command_keeps_build_current(self):
        for changed in (False,True,None):
            with self.subTest(changed=changed), tempfile.TemporaryDirectory() as directory:
                f = RecoveredReadFixture(Path(directory), None)
                executed(f,"first")
                self.assertTrue(progress(f)["last_build"]["current"])
                f.record("cmd","morning","run_isolated_command",{"command":"pwd"},
                         {"ok":True,"exit_code":0,"workspaceChanged":False},
                         **({} if changed is None else {"workspaceChanged":changed}))
                self.assertIs(progress(f)["last_build"]["current"],changed is False)

    def test_edit_evidence_tracks_file_on_disk(self):
        with tempfile.TemporaryDirectory() as directory:
            f = RecoveredReadFixture(Path(directory), None)
            path = fixture_path(f.workspace / f.path)
            f.record("edit","morning","ticket_apply_patch",{"path":f.path},
                     {"ok":True,"path":f.path,"status":"modified","version":f.version})
            self.assertIs(progress(f)["edits"][0]["current"],True)
            for operation in ("replace","delete"):
                if operation == "replace":
                    path.write_bytes(b"replacement")
                else:
                    path.unlink()
                with self.subTest(operation=operation):
                    self.assertIn(progress(f)["edits"][0]["current"], (False,None))

    @unittest.skipUnless(os.name == "nt", "Windows file sharing")
    def test_native_menu_during_budget_publication(self):
        from xml.etree import ElementTree
        from NativeToolsFixture import projected_menu

        with tempfile.TemporaryDirectory() as directory:
            profile = Path(directory)
            budget = profile / "budget"
            budget.mkdir()
            source = Path(ticket_context.__file__).parent
            for entry in ElementTree.parse(source / "budget.qrc").iter("file"):
                shutil.copyfile(source / entry.text, budget / entry.get("alias", entry.text))
            policy = budget / "sessions.json"
            facts = dict(session_id="worker", project_id="p", sandbox="workspace-write")
            agent = dict(thread="t", role="component_lead", pinnedContext=facts)
            state = dict(agents={"worker": agent}, projectSessions={"p": [dict(id="worker", role="component")]})
            tools = {name: dict(inputSchema={"type": "object"}, description=name)
                     for name in ("read_file", "edit_file")}
            save(policy, state)
            share_read, share_delete = 1, 4
            with writer(policy, share_read | share_delete):
                self.assertEqual(set(projected_menu(profile, "t", tools)), set(tools))
            with writer(policy, share_delete), self.assertRaises(PermissionError):
                projected_menu(profile, "t", tools)
            facts["sandbox"] = "read-only"
            replacement = policy.with_suffix(".new")
            save(replacement, state)
            replacement.replace(policy)
            self.assertEqual(set(projected_menu(profile, "t", tools)), {"read_file"})

    @unittest.skipUnless(os.name == "nt", "Windows file sharing")
    def test_review_dispatch_during_atomic_replacement(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            dispatch = root / "collaboration-dispatch.json"
            job = dict(owner="lead", eventId="review-1", turn="review-turn", number=1,
                       revision=3, kind="review", phase="running")
            save(dispatch, dict(version=1, jobs=[job], turns=[]))
            save(root / "collaborations/1.json", dict(project="demo", number=1, requester="lead",
                 responder="worker", title="Review", acceptance="Verify", events=[
                     dict(action="create"), dict(action="accept"),
                     dict(action="deliver", actor="worker", snapshot="candidate")]))
            facts = dict(project_id="demo", agent_id="lead", session_id="lead",
                         isolated_work_order=True, verificationOnly=True)

            def review():
                return ticket_context.work_context(root, facts, "thread", job["turn"], None)[0]

            share_read, share_write, share_delete = 1, 2, 4
            with writer(dispatch, share_read | share_write | share_delete):
                state = review()
                self.assertEqual(state["ticket"]["kind"], "review")
                self.assertEqual(state["delivery"]["snapshot"], "candidate")
                self.assertTrue(state["workflow"]["verificationOnly"])
            with writer(dispatch, share_write | share_delete), self.assertRaises(PermissionError):
                review()
            replacement = dispatch.with_suffix(".new")
            save(replacement, dict(version=1, jobs=[], turns=[]))
            replacement.replace(dispatch)
            self.assertIsNone(review())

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

    def test_entire_revision_unavailable_for_broken_receipt_chain(self):
        with tempfile.TemporaryDirectory() as directory:
            f = RecoveredReadFixture(Path(directory), None)
            seed_builds(f,513)
            f.manifest.publish()
            path = fixture_path(f.manifest.path)
            head = json.loads(path.read_bytes())
            self.assertEqual(len(head["items"]),1)
            page = path.with_name(f"{path.stem}-{head['previous']}.json")
            raw = page.read_bytes()
            middle = json.loads(raw)
            tail = path.with_name(f"{path.stem}-{middle['previous']}.json")
            self.assertEqual(digest(tail.read_bytes()),middle["previous"])
            self.assertEqual(len(json.loads(tail.read_bytes())["items"]),256)
            self.assertEqual(progress(f)["last_build"]["call_id"],"512")
            for case, broken in [
                ("missing",None),("digest",raw+b" "),
                ("foreign",encode(dict(middle,project="foreign"))),
                ("short",encode(dict(middle,items=middle["items"][:-1]))),
                ("duplicate",encode(dict(middle,items=head["items"]+middle["items"][1:]))),
                ("missing-tail",encode(dict(middle,previous="0"*64))),
            ]:
                with self.subTest(case=case):
                    if case == "missing":
                        page.unlink()
                    elif case == "digest":
                        page.write_bytes(broken)
                    else:
                        previous = digest(broken)
                        path.with_name(f"{path.stem}-{previous}.json").write_bytes(broken)
                        save(f.manifest.path,dict(head,previous=previous))
                    self.assertIsNone(progress(f)["last_build"],"partial revision accepted")
                    page.write_bytes(raw)
                    save(f.manifest.path,head)
                    self.assertEqual(progress(f)["last_build"]["call_id"],"512")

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

            def snapshot(expected, expected_reads):
                with measured() as (reads, scans):
                    state, _ = ticket_context.tool_progress(profile, f.project, f.actor, f.thread,
                                                            1, f.revision, ["src"], [])
                self.assertEqual(scans, [])
                self.assertEqual(sum(path.parent == receipts for path in reads), expected_reads)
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
            self.assertIsNone(progress(f)["last_build"],"foreign receipt masked a missing failure")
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
