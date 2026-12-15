"""Only current, completed project tool pairs backed by host records are evidence."""
import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import tool_evidence
import lesson_engine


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
        return [dict(type="function_call", namespace="mcp__gamesprout_project", name=name,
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
        next_call.update(namespace="functions", name="mcp__gamesprout_project__read_file")
        success["output"] = "Wall time: 1 seconds\r\nOutput:\r\n" + success["output"]
        result = self.extract([first, next_call, success, returned])
        self.assertEqual([(r["id"], r["ok"]) for r in result], [("a", False), ("b", True)])
        self.assertEqual(result[0]["fingerprint"], digest("NEW_BACKEND_FAULT"))
        self.assertEqual(result[1]["fingerprint"], "")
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

    def test_limit_and_normalization(self):
        items = []
        for index in range(17):
            items.extend(self.pair(str(index), ok=False, output=f"Range {index} unavailable"))
        rows = self.extract(items)
        self.assertEqual([row["id"] for row in rows], [str(i) for i in range(5,17)])
        self.assertEqual(len({r["fingerprint"] for r in rows}), 1)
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
        identity = dict(number=8,actorId="session",projectId="p",workspaceId="w",projectRoot="/root")
        self.path = directory / "identity.json"
        self.record = identity
        self.save()
        ticket = dict(number=8,revision=3,latest_revision=3,responder="session",kind="execute",phase="running")
        scope = dict(work_state=dict(ticket=ticket,workspace_id="w"),isolated_work_order=True,isolated_executor=True)
        bind = lambda ctx: lesson_engine._binding(self.root,ctx,"p","session")
        bound = bind(scope)
        pair = self.pair("ticket",name="ticket_read_file",ticketNumber=8,ticketRevision=3,
                         workspaceId="w",ticketDirectory=str(directory),cwd="/root")
        self.assertTrue(self.extract(pair,bound))
        for changes in (dict(ticketRevision=2),dict(ticketDirectory="/other"),dict(workspaceId="wrong"),
                        dict(cwd="/different")):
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

    def test_contract_not_error_words_controls_unknown_fields_and_candidates(self):
        backend = "host_preview"
        contract = {backend: {"samples": "quantity", "pack": "presentation", "style": "presentation"}}
        schema = dict(type="object", required=["path"], properties={
            "path":{"type":"string"}, "samples":{"type":"integer","minimum":2,"maximum":30,"multipleOf":2},
            "style":{"type":"string","enum":["private-label","other-private-label"]},
            "pack":{"type":"boolean"}, "position":{"type":"integer","minimum":1,"maximum":99}})
        context = dict(session_id="session",agent_id="session",project_id="p",agent_role="component_lead",
                       workspace_roots=["/work"],task_id="one",_lesson_read_tools={backend})
        functions = [("mcp__gamesprout_project",dict(type="function",name=backend,parameters=schema))]
        def send(history, binding=context, stage="project"):
            req = {"model":"fixture", "input":list(history)}
            trace = engine.apply(req,history,"p","session","thread",self.turn,"profile","origin",stage,
                                 binding,functions,lambda **kw:None)
            return trace, req["input"][-1]["content"] if "lessonApplied" in trace else ""
        for i,(field,a,b,ok) in enumerate([
                ("samples",2,12,True), ("style","private-label","other-private-label",True),
                ("pack",False,True,True), ("samples",2,90,False), ("samples",2,11,False),
                ("position",10,5,False), ("style","private-label","out-of-schema",False),
                ("samples",False,4,False), ("pack",1,False,False)]):
            with self.subTest(field=field,b=b):
                folder = self.root / str(i)
                folder.mkdir()
                engine = lesson_engine.Engine(folder,controls=contract)
                self.turn = "first"
                args = {"path":"private.txt",field:a}
                failed = self.pair("a",name=backend,args=args,output="new execution failure",ok=False,cwd="/work")
                self.assertTrue(send(failed)[0]["lessonDiagnosis"])
                success = self.pair("b",name=backend,args={**args,field:b},output="reviewed",cwd="/work")
                result = send(failed+success)[0]
                self.assertEqual(bool(result.get("lessonCandidate")),ok)
                self.assertFalse(result.get("lessonVerified"))
                self.assertFalse(send([])[1])
                if ok:
                    self.turn = "second"
                    failed = self.pair("again",name=backend,args=args,output="another message",ok=False,cwd="/work")
                    self.assertTrue(send(failed)[0]["lessonDiagnosis"])
                    success = self.pair("proof",name=backend,args={**args,field:b},output="reviewed",cwd="/work")
                    self.assertTrue(send(failed+success)[0]["lessonVerified"])
                    self.assertFalse(send([])[1])
                    self.turn = "first"
                    self.assertFalse(send([])[1])
                    self.turn = "third"
                    message = send([])[1]
                    self.assertIn(field,message)
                    stored = (folder/"verified-lessons.json").read_text(encoding="utf-8")
                    self.assertNotIn("private",message+stored)
                    self.assertNotIn(field,stored)
                    self.assertFalse(send([],dict(context,sandbox="read-only"))[1])
                    self.assertFalse(send([],dict(context,agent_role="project_lead"))[1])
                    self.assertFalse(send([],stage="other")[1])
                    self.assertFalse(send([],dict(context,_lesson_read_tools=set()))[1])

    def test_command_and_receipts_with_changed_failure_or_tool_do_not_prove_a_repair(self):
        folder = self.root / "budget"
        folder.mkdir()
        context = dict(project_id="p",agent_id="session",session_id="session",agent_role="component_lead",
                       workspace_roots=["/root"],_lesson_read_tools={"list_directory","search_text"})
        names = ("list_directory","search_text","run_project_command")
        functions = [("mcp__gamesprout_project",dict(name=name,parameters=dict(
                     properties=dict(limit={"type":"integer"},path={"type":"string"})))) for name in names]
        def observe(items):
            return engine.apply({"input":list(items)},items,"p","session","thread","turn","","origin","project",
                                context,functions,lambda **fields:None)
        for kind in ("command","different-tool","changed-failure","before-diagnosis"):
            with self.subTest(kind=kind):
                engine = lesson_engine.Engine(folder)
                name = names[2] if kind == "command" else names[0]
                args = dict(path="p",limit=20)
                first = self.pair("f",name=name,ok=False,args=args,output="no results",cwd="/root")
                self.assertIn("lessonDiagnosis",observe(first))
                if kind == "changed-failure":
                    self.save(output="replaced")
                    first[1]["output"] = "replaced"
                other = names[1] if kind == "different-tool" else name
                last = self.pair("s",name=other,args=dict(args,limit=10),output="ok",cwd="/root")
                if kind == "before-diagnosis":
                    self.save(startedMs=1)
                self.assertFalse(observe(first+last))
                self.assertFalse(observe([]).get("lessonApplied"))


if __name__ == "__main__":
    unittest.main()
