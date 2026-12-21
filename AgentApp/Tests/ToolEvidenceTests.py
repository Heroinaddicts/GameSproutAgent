"""Only current, completed project tool pairs backed by host records are evidence."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import tool_evidence
import lesson_engine
from ticket_context import io_path
from RecoveryMemoryTests import MemoryPeer


def digest(text):
    return hashlib.sha256(text.encode()).hexdigest()


class ToolEvidenceTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.turn = "turn"
        self.store = self.root / "project-tool-runs" / digest("session")
        self.store.mkdir(parents=True)
        self.args = {"path": "中文/报告.txt", "count": 1}

    def pair(self, key="id", name="read_file", args=None, output="read complete", ok=True, **fields):
        args = self.args if args is None else args
        self.path = self.store / (digest("thread\0" + self.turn + "\0" + key) + ".json")
        self.record = dict(session="session", thread="thread", turn=self.turn, id=key, name=name,
                           startedMs=time.time_ns()//1_000_000,
                           status="completed" if ok else "failed", args=args, output=output)
        self.record.update(fields)
        self.save()
        return [dict(type="function_call", name=name,
                     call_id=key, arguments=json.dumps(args)),
                dict(type="function_call_output", call_id=key, output=output)]

    def save(self, **changes):
        self.path.write_text(json.dumps({**self.record, **changes}), encoding="utf-8")

    def extract(self, items, ticket=None):
        return tool_evidence.recent(self.root, "session", "thread", "turn", items, ticket)

    def test_new_error_and_native_success_have_two_distinct_host_proofs(self):
        output = '{"ok":false,"code":"NEW_BACKEND_FAULT","message":"private detail"}'
        first, returned = self.pair("a", output=output, ok=False)
        first["arguments"] = json.dumps(dict(self.args, public_note="private note"))
        returned["output"] = [dict(type="input_text", text="Wall time: 0.1234 seconds\nOutput:"),
                              dict(type="input_text", text=json.dumps(json.loads(output), sort_keys=True))]
        next_call, success = self.pair("b", output="version=" + "a"*64 + "\n中文/报告.txt:1:ok")
        next_call.update(namespace=None)
        success["output"] = "Wall time: 1 seconds\r\nOutput:\r\n" + success["output"]
        result = self.extract([first, next_call, success, returned])
        self.assertEqual([(r["id"], r["ok"]) for r in result], [("a", False), ("b", True)])
        self.assertFalse(any("fingerprint" in row for row in result))
        self.assertEqual(len({r["proof"] for r in result}), 2)
        self.assertTrue(all(len(r["proof"]) == 64 for r in result))
        self.assertEqual(result[0]["args"], self.args)
        self.assertNotIn("private", str(result))

    def test_incomplete_duplicate_cross_turn_and_foreign_calls_are_ignored(self):
        call, out = self.pair()
        for items in ([call], [out], [out, call], [call, call, out], [call, out, out],
                      [dict(call, namespace="other"), out], [call, dict(out, status="incomplete")],
                      [call, dict(out, output="invented")], [dict(call, arguments='{"count":true}'), out],
                      [call, dict(type="compaction"), out], [call, out, dict(role="user", content="again")],
                      [call, dict(out, internal_chat_message_metadata_passthrough={"turn_id":"old"})],
                      [call, out, dict(type="function_call_output", name="gamesprout_collaboration_event")]):
            self.assertFalse(self.extract(items))
        for change in (dict(status="cancelled"), dict(status="running"), dict(turn="old"), dict(session="other"),
                       dict(name="not_this_call"), dict(id="other"), dict(args=dict(self.args, count=True))):
            self.save(**change)
            self.assertFalse(self.extract([call,out]))

    def test_ticket_scope_and_command_status(self):
        items = self.pair(name="run_isolated_command", args={"command":"test"}, ok=False,
                          output="exit_code=2\ncustom failure", ticketNumber=2, ticketRevision=3)
        ticket = dict(number=2,revision=3)
        self.assertFalse(self.extract(items, None))
        self.assertFalse(self.extract(items, dict(ticket,revision=4)))
        self.assertFalse(self.extract(items, dict(ticket,number=1)))
        self.assertFalse(self.extract(items,ticket)[0]["ok"])
        self.save(status="completed")
        self.assertFalse(self.extract(items,ticket))
        self.assertFalse(self.extract(self.pair(output='{"ok":false}')))
        self.assertFalse(self.extract(self.pair(ok=False,output='{"ok":true}')))

    def test_normalized_arguments_match_only_the_bound_host_operation(self):
        args = {"command":"test"}
        pair = self.pair(name="run_project_command",args=args,output="exit_code=0\nOK")
        pair[0]["arguments"] = json.dumps(dict(args,root="source"))
        self.assertTrue(self.extract(pair)[0]["ok"])
        pair = self.pair(name="export_command",args=dict(args,path="@output/result"))
        pair[0]["arguments"] = json.dumps(dict(args,path="result"))
        self.assertTrue(self.extract(pair)[0]["ok"])
        pair = self.pair(name="ticket_build",args=dict(fresh=True),ticketNumber=6,ticketRevision=1)
        pair[0]["arguments"] = "{}"
        self.assertTrue(self.extract(pair,dict(number=6,revision=1))[0]["ok"])
        pair[0]["arguments"] = '{"fresh":"false"}'
        self.assertFalse(self.extract(pair,dict(number=6,revision=1)))

    def test_duplicate_json_fields_false_status_and_stale_ticket(self):
        call, out = self.pair(args=dict(path="ok"))
        self.assertFalse(self.extract([dict(call,arguments='{"path":"old","path":"ok"}'),out]))
        self.assertFalse(self.extract([call,dict(out,isError=True)]))
        self.assertFalse(self.extract([call,dict(out,success=False)]))
        self.assertFalse(self.extract([call,dict(out,name="unrelated")]))
        call, out = self.pair(ticketNumber=8,ticketRevision=2)
        self.assertFalse(self.extract([call,out],dict(number=8,revision=2,latest_revision=3)))
        self.assertFalse(self.extract([call,out],dict(number=8,revision=2,kind="execute",responder="other")))

    def test_contradictions_and_untrusted_statuses_are_rejected_both_ways(self):
        for ok, raw in ((False, "exit_code=0\nOK"), (True, '{"exit_code":false}'),
                        (True, '{"exit_code":"0"}'), (True, '{"error":{"message":"failed"}}'),
                        (True, '{"success":false}'), (True, '{"isError":true}'),
                        (False, '{"exit_code":0}'), (True, '{"ok":true,"ok":false}')):
            with self.subTest(raw=raw):
                self.assertFalse(self.extract(self.pair(ok=ok, output=raw)))
        call, out = self.pair(ok=False, output="failed")
        for fields in (dict(isError=False), dict(success=True), dict(isError=1),
                       dict(namespace="untrusted"), dict(internal_chat_message_metadata_passthrough=[])):
            self.assertFalse(self.extract([call, dict(out, **fields)]))
        self.assertFalse(self.extract([dict(call, arguments='{"path":NaN}'), out]))
        self.assertFalse(self.extract([call,dict(out,output="Wall time: 1 seconds\nOutput:\nfailed trailing")]))

    def test_ticket_workspace_scopes_are_not_interchangeable(self):
        ticket = dict(number=2, revision=3, kind="execute", responder="session", latest_revision=3,
                      workspace_id="w", phase="running")
        pair = self.pair(name="ticket_read_file", ticketNumber=2, ticketRevision=3, workspaceId="w")
        self.assertTrue(self.extract(pair,ticket))
        for override in (dict(phase="blocked"), dict(workspace_id="other"), dict(latest_revision=True),
                         dict(responder="other"), dict(kind="review"), dict(number=True)):
            self.assertFalse(self.extract(pair,dict(ticket,**override)))

    def test_missing_malformed_and_oversized_host_files_are_not_proofs(self):
        items = self.pair()
        for body in (b"not-json",b"[]",b"\xff",b"["*4000,b" "*1048577 + json.dumps(self.record).encode()):
            self.path.write_bytes(body)
            self.assertFalse(self.extract(items))
        self.path.unlink()
        self.assertFalse(self.extract(items))

    def test_limit_preserves_distinct_proofs(self):
        items = []
        for index in range(17):
            items.extend(self.pair(str(index), ok=False, output=f"Range {index} unavailable"))
        rows = self.extract(items)
        self.assertEqual([row["id"] for row in rows], [str(i) for i in range(5,17)])
        self.assertFalse(any(r["ok"] for r in rows))
        self.assertEqual(len({r["proof"] for r in rows}), len(rows))

    def test_host_assignment_marks_a_fresh_request_and_malformed_latest_is_not_blank(self):
        def strict(items):
            return tool_evidence.recent(self.root,"session","thread","turn",items,require_latest=True)
        pair = self.pair()
        assignment = dict(type="function_call_output",name="gamesprout_collaboration_event")
        self.assertEqual(strict(pair+[assignment]),[])
        self.assertIsNone(strict([assignment,pair[0]]))
        self.assertIsNone(strict([assignment,None]))

    def test_engine_can_load_beside_the_relay_without_sys_path_changes(self):
        spec = importlib.util.spec_from_file_location("isolated_lessons", lesson_engine.__file__)
        isolated = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(isolated)
        self.assertIsNot(isolated.tool_evidence, tool_evidence)

    def test_ticket_and_direct_work_require_matching_workspace_and_revision(self):
        directory = self.root / "workspaces" / digest("p") / "tickets" / "8"
        directory.mkdir(parents=True)
        workspace = self.root / "project"
        workspace.mkdir()
        identity = dict(number=8,actorId="session",projectId="p",workspaceId="w",projectRoot=str(workspace))
        self.path = directory / "identity.json"
        self.record = identity
        self.save()
        ticket = dict(number=8,revision=3,latest_revision=3,responder="session",kind="execute",phase="running")
        scope = dict(work_state=dict(ticket=ticket,workspace_id="w"),isolated_work_order=True,isolated_executor=True)
        bind = lambda ctx: lesson_engine._binding(self.root,ctx,"p","session")
        bound = bind(scope)
        pair = self.pair("ticket",name="ticket_read_file",ticketNumber=8,ticketRevision=3,
                         workspaceId="w",ticketDirectory=str(directory),cwd=str(workspace))
        self.assertTrue(self.extract(pair,bound))
        for changes in (dict(ticketRevision=2),dict(ticketDirectory=str(directory.parent/"9")),dict(workspaceId="wrong"),
                        dict(cwd=str(self.root/"different"))):
            self.save(**changes)
            self.assertFalse(self.extract(pair,bound))
        for override in (dict(superseded=True),dict(ticket=dict(ticket,latest_revision=4)),
                         dict(workspace_id="other"),dict(ticket=dict(ticket,responder="other"))):
            self.assertFalse(bind(dict(scope,work_state={**scope["work_state"],**override})))
        direct = dict(session_work=dict(id="slot",number=8),work_state=dict(workflow={"mode":"debug"}))
        self.save(ticketRevision=1)
        self.assertTrue(self.extract(pair,bind(direct)))
        (directory/"identity.json").write_text(json.dumps(dict(identity,actorId="other")),encoding="utf-8")
        self.assertFalse(bind(direct))
        self.assertFalse(bind(scope))

    @unittest.skipUnless(os.name == "nt", "Windows extended names")
    def test_real_extended_workspace_and_plain_host_receipt(self):
        extended = io_path(self.root)
        directory = self.root / "workspaces" / digest("project") / "tickets" / "8"
        workspace = self.root / "fixture-project"
        workspace.mkdir(parents=True)
        directory.mkdir(parents=True)
        ident = dict(projectId="project",actorId="session",number=8,workspaceId="w",projectRoot=str(workspace))
        (directory / "identity.json").write_text(json.dumps(ident),encoding="utf-8")
        ticket = tool_evidence.bind_workspace(extended,"project","session",dict(number=8,revision=1))
        self.assertTrue(str(extended).startswith("\\\\?\\"))
        self.assertIsNotNone(ticket)
        pair = self.pair(name="ticket_read_file",ticketNumber=8,ticketRevision=1,workspaceId="w",
                         ticketDirectory=directory.as_posix(),cwd=workspace.as_posix())
        def read():
            return tool_evidence.recent(extended,"session","thread","turn",pair,ticket)
        ordinary, = read()
        self.save(ticketDirectory=str(io_path(directory)),cwd=str(io_path(workspace)))
        self.assertEqual(read()[0]["target"], ordinary["target"])
        for bad in (dict(cwd=str(directory / "other")),dict(ticketDirectory=str(directory.parent / "9")),
                    dict(ticketDirectory=str(directory)+r"\other\.."),dict(workspaceId="another"),
                    dict(ticketRevision=2),dict(cwd=r"\\?\GLOBALROOT\Device\HarddiskVolume1\workspace")):
            self.save(**bad)
            self.assertFalse(read(),bad)

    @unittest.skipUnless(os.name == "nt", "Windows UNC keys")
    def test_unc_comparison_never_opens_a_share(self):
        key = tool_evidence.path_key
        name = key(r"\\?\UNC\Host\Share\folder")
        self.assertEqual(name,key("//host/share/Folder"))
        self.assertNotEqual(name,key(r"\\host\other\folder"))
        self.assertNotEqual(name,key(r"\\foreign\share\folder"))
        self.assertNotEqual(name,key(r"C:\share\folder"))
        for path in (r"\\.\C:\share\folder",r"\\?\UNC\host",r"\\?\UNC\host\share\..\share\folder"):
            with self.assertRaises(ValueError):
                key(path)

    def test_effective_host_arguments_decide_whether_a_quantity_changed(self):
        schema=dict(properties=dict(path=dict(type="string"),line_count=dict(type="integer",minimum=1)))
        controls={"line_count":"quantity"}
        version = digest("fixture file version")
        def page(key, requested, actual, returned, **kwargs):
            proof = dict(version=version,requested=actual,returned=returned,
                         outcome="output_limit" if returned < actual else "page_limit")
            return self.pair(key,args=dict(path="sample",line_count=requested),
                             effectiveReadControls={"line_count":actual},readPageEvidence={**proof,**kwargs})
        first = page("a",500,200,64)
        for requested,actual,expected in ((300,200,None),(50,50,[1,0,200,50]),(100,120,None),
                                          (65,65,None),(64,64,[1,0,200,64])):
            second = page("b",requested,actual,actual)
            self.assertEqual(lesson_engine._correction(*self.extract(first+second),schema,controls),expected)
        for n, version_fields in ((50,dict(version=digest("different version"))),(3,{})):
            second = page("b",50,50,n,**version_fields)
            self.assertIsNone(lesson_engine._correction(*self.extract(first+second),schema,controls))
        second = page("b",50,50,50)
        self.save(effectiveReadControls={}, readPageEvidence=None)
        self.assertIsNone(lesson_engine._correction(*self.extract(first+second),schema,controls))
        for bad in ({},{"line_count":True},{"line_count":0},{"line_count":49},["not a control"]):
            self.save(effectiveReadControls=bad)
            self.assertEqual(len(self.extract(first+second)),1)
        for bad in (dict(version="bad"),dict(requested=True),dict(returned=0),dict(returned=51),
                    dict(outcome="output_limit"),dict(untrusted=True)):
            self.save(readPageEvidence={**self.record["readPageEvidence"],**bad})
            self.assertEqual(len(self.extract(first+second)),1)
        self.save(status="failed")
        self.assertEqual(len(self.extract(first+second)),1)

    def test_contract_not_error_words_controls_unknown_fields_and_candidates(self):
        backend = "host_preview"
        contract = {backend: {"samples": "quantity", "pack": "presentation", "style": "presentation"}}
        schema = dict(type="object", required=["path"], properties={
            "path":{"type":"string"}, "samples":{"type":"integer","minimum":2,"maximum":30,"multipleOf":2},
            "style":{"type":"string","enum":["private-label","other-private-label"]},
            "pack":{"type":"boolean"}, "position":{"type":"integer","minimum":1,"maximum":99}})
        context = dict(session_id="session",agent_id="session",project_id="p",agent_role="component_lead",
                       workspace_roots=["/work"],task_id="one",learnableReadControls=contract)
        functions = [("",dict(type="function",name=backend,parameters=schema))]
        def send(history, binding=context, stage="project"):
            req = {"model":"fixture", "input":list(history)}
            trace = engine.apply(req,history,"p","session","thread",self.turn,"profile","origin",stage,
                                 binding,functions,lambda **kw:None)
            return trace, req["input"][-1]["content"] if "lessonApplied" in trace else ""
        for i,(field,a,b,ok) in enumerate([
                ("samples",24,12,True), ("style","private-label","other-private-label",False),
                ("pack",False,True,False), ("samples",90,12,False), ("samples",24,11,False),
                ("position",10,5,False), ("style","private-label","out-of-schema",False),
                ("samples",False,4,False), ("pack",1,False,False)]):
            with self.subTest(field=field,b=b):
                folder = self.root / str(i)
                folder.mkdir()
                native = MemoryPeer()
                engine = lesson_engine.Engine(folder,memory=native.bridge)
                self.turn = "first"
                args = {"path":"private.txt",field:a}
                def observe_pair():
                    def observed(key, n, returned, outcome):
                        proof = {}
                        if type(n) is int and n>0:
                            proof = dict(effectiveReadControls={field:n},readPageEvidence=dict(
                                version=digest("file snapshot"),requested=n,returned=returned,outcome=outcome))
                        return self.pair(key,name=backend,args={**args,field:n},output="visible page",
                                         cwd="/work",**proof)
                    first = observed("a",a,12,"output_limit")
                    self.assertFalse(send(first)[0].get("lessonDiagnosis"))
                    second = observed("b",b,b,"page_limit")
                    return send(first+second)[0]
                result = observe_pair()
                self.assertEqual(bool(result.get("lessonCandidate")),ok)
                self.assertFalse(result.get("lessonVerified"))
                self.assertFalse(send([])[1])
                if ok:
                    self.turn = "second"
                    self.assertTrue(observe_pair()["lessonVerified"])
                    self.assertFalse(send([])[1])
                    self.turn = "first"
                    self.assertFalse(send([])[1])
                    self.turn = "third"
                    message = send([])[1]
                    self.assertIn(field,message)
                    self.assertFalse((folder/"verified-lessons.json").exists())
                    stored = json.dumps(native.frames)
                    self.assertNotIn("private",message+stored)
                    self.assertNotIn(field,stored)
                    self.assertFalse(send([],dict(context,sandbox="read-only"))[1])
                    self.assertFalse(send([],dict(context,agent_role="project_lead"))[1])
                    self.assertFalse(send([],stage="other")[1])
                    self.assertFalse(send([],dict(context,learnableReadControls={}))[1])

    def test_command_and_receipts_with_changed_failure_or_tool_do_not_prove_a_repair(self):
        folder = self.root / "budget"
        folder.mkdir()
        workspace = self.root / "project"
        workspace.mkdir()
        context = dict(project_id="p",agent_id="session",session_id="session",agent_role="component_lead",
                       workspace_roots=[str(workspace)],learnableReadControls={n:{"limit":"quantity"} for n in ("list_directory","search_text")})
        names = ("list_directory","search_text","run_project_command")
        functions = [("",dict(name=name,parameters=dict(
                     properties=dict(limit={"type":"integer"},path={"type":"string"})))) for name in names]
        def observe(items):
            return engine.apply({"input":list(items)},items,"p","session","thread","turn","","origin","project",
                                context,functions,lambda **fields:None)
        for kind in ("command","different-tool","changed-failure","before-diagnosis"):
            with self.subTest(kind=kind):
                native = MemoryPeer()
                engine = lesson_engine.Engine(folder,memory=native.bridge)
                name = names[2] if kind == "command" else names[0]
                args = dict(path="p",limit=20)
                first = self.pair("f",name=name,ok=False,args=args,output="no results",cwd=str(workspace))
                self.assertIn("lessonDiagnosis",observe(first))
                if kind == "changed-failure":
                    self.save(output="replaced")
                    first[1]["output"] = "replaced"
                other = names[1] if kind == "different-tool" else name
                last = self.pair("s",name=other,args=dict(args,limit=10),output="ok",cwd=str(workspace))
                if kind == "before-diagnosis":
                    self.save(startedMs=1)
                self.assertFalse(observe(first+last))
                self.assertFalse(observe([]).get("lessonApplied"))
                self.assertFalse([f for f in native.frames if f["op"]=="observe"])


if __name__ == "__main__":
    unittest.main()
