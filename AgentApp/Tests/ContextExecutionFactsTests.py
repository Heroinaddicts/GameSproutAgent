"""Replay GA21 regressions through production receipt projection and process admission."""
import http.client
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from BudgetRelayTests import Backend, request
from CoordinatorOutputTests import CheckedServer, Upstream, running
from RecoveredReadTests import RecoveredReadFixture, digest
from TicketWorkStateTests import fixture_path, publish_build_inputs, relay_process, save

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"Modules/ContextBudgetModule"))
import budget_guard as relay

ticket = relay.ticket_module
TEST = dict(system="cmake",mode="test",cwd="src")


class ExecutionFacts(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.f = f = RecoveredReadFixture(Path(tmp.name),None)
        self.file = fixture_path(f.workspace/f.path)
        self.directory = f.manifest.path.parent
        self.original = self.file.read_bytes()

    def state(self,turn="next",**kwargs):
        f = self.f
        self.progress, self.evidence = ticket.tool_progress(ticket.io_path(f.root),f.project,f.actor,
            f.thread,1,f.revision,["src"],[],active_turn=turn,**kwargs)
        return self.progress

    def build(self,key,status="completed",target=TEST,code=None,turn="prior",**extra):
        f = self.f
        inputs = {f.path:digest(self.file.read_bytes())}
        ignore = fixture_path(f.workspace/".gitignore")
        if ignore.is_file():
            inputs[".gitignore"] = digest(ignore.read_bytes())
        version = digest(json.dumps(sorted(inputs.items()),separators=(",",":")).encode())
        if status=="completed":
            actual = publish_build_inputs(self.directory,f.workspace,"inventory-workspace",2,f.actor,
                                          f.thread,turn,key,target)
            self.assertEqual(actual,version)
        body = dict(target,kind="build",candidate_version=version,ok=status=="completed",
                    exit_code=0 if status=="completed" else 1,source_read_only=target["mode"]=="test",
                    reused=False,evidence_kind="executed",original_call_id=key)
        if code:
            body.update(code=code,exit_code=124)
        if code=="TIMEOUT_NO_RESULT":
            body = dict(ok=False,code="TIMEOUT")
        if status in ("running","unknown","cancelled"):
            body = dict(ok=False,code=code)
        f.record(key,turn,"ticket_build",target,body,status=status,
                 processAction=digest(key.encode()),processCandidate=version,**extra)
        return version

    def test_timeout_after_same_target_recovery(self):
        for form in ("TIMEOUT_NO_RESULT","TIMEOUT"):
            with self.subTest(form=form):
                self.build("red"+form,"failed")
                self.build("green"+form)
                self.assertIsNone(self.state()["last_failure"])
                version = self.build(form,"failed",code=form)
                state = self.state()
                attempt = state["last_build_attempt"]
                self.assertEqual((attempt["call_id"],attempt["code"],attempt["candidate_version"]),(form,"TIMEOUT",version))
                self.assertEqual({k:attempt[k] for k in TEST},TEST)
                self.assertEqual(state["last_failure"]["call_id"],form)
                self.assertEqual(state["unresolved_build_count"],1)
                self.assertEqual(state["unresolved_build_failures"][-1]["call_id"],form)
                self.assertFalse(state["last_build"]["current"])
                self.assertIsNone(state["current_build"])
                self.build("compile"+form,target=dict(TEST,mode="default"))
                self.assertEqual(self.state()["last_failure"]["call_id"],form)
                self.assertEqual(self.progress["current_build"]["mode"],"default")
                self.build("verified"+form)
                self.assertIsNone(self.state()["last_failure"])

    def test_observed_external_change_then_restore(self):
        f = self.f
        f.record("edit","prior","ticket_apply_patch",dict(path=f.path),
                 dict(ok=True,path=f.path,status="modified",version=f.version))
        self.build("green")
        self.assertTrue(self.state()["last_build"]["current"])
        self.file.write_bytes(b"new\n")
        f.read("other-bytes","next",1,1)
        stale = self.state()
        self.assertFalse(stale["edits"][0]["current"])
        self.assertFalse(stale["last_build"]["current"])
        self.file.write_bytes(self.original)
        restored = self.state()
        self.assertTrue(restored["edits"][0]["current"])
        self.assertTrue(restored["last_build"]["current"])
        self.file.unlink()
        missing = self.state()
        self.assertTrue(missing["edits"][0]["current_unknown"])
        self.assertFalse(missing["last_build"]["current"])
        # The read cannot be confirmed. A complete source listing can still
        # establish deletion of a previously declared build input.
        self.assertNotIn("current_unknown",missing["last_build"])

    def test_unchanged_command_and_external_report(self):
        f = self.f
        self.build("failed-a","failed")
        self.file.write_bytes(b"new\n")
        version = self.build("passed-b")
        f.record("probe","next","run_isolated_command",dict(command="pwd"),dict(workspaceChanged=True),
                 workspaceChanged=False,processCandidate=version)
        ctx = dict(isolated_executor=True,workspace_mode="project",ticket_output_directory="@output",
                   output_directory=str(f.root/"external"))
        path = "@output/report.md"
        body = dict(ok=True,path=path,status="added",version=digest(b"report"),
                    output_path=ctx["output_directory"]+"/report.md")
        f.record("publish","next","ticket_create_file",dict(path=path),body,summary=json.dumps(body),
                 publicationId=digest(b"publication"),outputDirectory=ctx["output_directory"],outputDriveIdentity="")
        state = self.state(output_context=ctx)
        self.assertEqual(state["edits"][-1]["call_id"],"publish")
        self.assertTrue(state["last_build"]["current"])
        self.assertEqual(state["current_build"]["call_id"],"passed-b")
        self.assertIsNone(state["last_failure"])
        self.assertEqual(state.get("unresolved_build_count",0),0)
        self.assertEqual(state["build_failure_history"][-1]["call_id"],"failed-a")
        self.file.write_bytes(self.original)
        self.assertEqual(self.state(output_context=ctx)["unresolved_build_count"],1)

    def test_manifest_is_bound_to_executor(self):
        self.build("green")
        manifest = fixture_path(self.directory/"build-inputs-2.json")
        valid = json.loads(manifest.read_bytes())
        for field, value in (("root","/unbound"),("callId","other"),("workspaceId","foreign"),
                             ("revision",3),("execution","0"*64),("source_read_only",False),
                             ("files",{"../foreign":"0"*64})):
            with self.subTest(field=field):
                save(manifest,dict(valid,**{field:value}))
                build = self.state()["last_build"]
                self.assertFalse(build["current"])
                self.assertTrue(build["current_unknown"])
        manifest.unlink()
        self.assertTrue(self.state()["last_build"]["current_unknown"])

    def check_external_addition(self):
        created = self.file.with_name("external.cpp")
        created.write_bytes(b"new input")
        state = self.state()
        self.assertFalse(state["last_build"]["current"])
        self.assertNotIn("current_unknown",state["last_build"])
        self.assertEqual(state["unresolved_build_count"],1)
        self.assertEqual(state["last_failure"]["call_id"],"red")
        created.unlink()
        self.assertTrue(self.state()["last_build"]["current"])
        self.assertIsNone(self.progress["last_failure"])

    def test_fixed_exclusions_do_not_invalidate_a_live_result(self):
        self.build("red","failed")
        self.build("green")
        for path in ("node_modules/pkg/x.cpp",".env",".ENV.local","src/private.pem",".agentapp-scratch/artifact",
                     "@output/report.md"):
            excluded = fixture_path(self.f.workspace/path)
            excluded.parent.mkdir(exist_ok=True,parents=True)
            excluded.write_bytes(b"excluded")
            self.assertFalse(relay.correction_path(path,query=True))
        self.assertTrue(relay.correction_path(".gitignore",query=True))
        self.assertFalse(relay.correction_path(".gitignore"))
        self.assertTrue(self.state()["last_build"]["current"])
        self.assertEqual(self.progress.get("unresolved_build_count",0),0)
        self.check_external_addition()

    @unittest.skipUnless(sys.platform=="darwin","macOS controlled Git")
    def test_git_ignored_and_untracked_inputs(self):
        # Use the existing index read-only. Only the fixture supplies working
        # files. No git init, index update, checkout or writes to the source tree.
        root = self.f.workspace
        (root/".gitignore").write_text("output/\n*.generated\n")
        self.build("red","failed")
        self.build("green")
        (root/"output").mkdir()
        (root/"output/report.cpp").write_bytes(b"ignored")
        (root/"src/ignored.generated").write_bytes(b"ignored")
        (root/".env").write_bytes(b"excluded")
        checkout = Path(__file__).resolve().parents[2]
        invoke = subprocess.run
        def readonly_listing(args,**options):
            self.assertEqual(args,["/usr/bin/git","-C",str(root),*ticket.source_rules.git_args])
            self.assertIn("--no-optional-locks",args)
            self.assertIn("--exclude-standard",args)
            self.assertEqual(options["env"],{"GIT_TERMINAL_PROMPT":"0"})
            return invoke([*args[:3],"--git-dir="+str(checkout/".git"),"--work-tree="+str(root),
                           *args[3:]],**options)
        with patch.object(ticket.source_rules,"repository",return_value=root), \
             patch.object(subprocess,"run",side_effect=readonly_listing) as called:
            state = self.state()
            self.assertTrue(state["last_build"]["current"],state)
            self.assertIsNone(state["last_failure"])
            self.assertEqual(state.get("unresolved_build_count",0),0)
            self.check_external_addition()
            self.assertEqual(called.call_count,3)

    def test_incomplete_verification_is_not_an_unresolved_failure(self):
        self.build("red","failed")
        version = self.build("green")
        warning = subprocess.CompletedProcess([],0,b"src/ledger.cpp\0",b"enumeration incomplete")
        with patch.object(ticket.source_rules,"repository",return_value=self.f.workspace), \
             patch.object(subprocess,"run",return_value=warning):
            state = self.state()
        self.assertIsNone(state["current_build"])
        self.assertTrue(state["last_build"]["current_unknown"])
        self.assertEqual(state.get("unresolved_build_count",0),0)
        self.assertEqual(state["unverified_build_count"],1)
        self.assertEqual(state["unverified_build_targets"],[dict(TEST,candidate_version=version)])
        self.assertIsNone(state["last_failure"])
        self.assertEqual(state["build_failure_history"][0]["call_id"],"red")
        self.assertTrue(self.state()["last_build"]["current"])
        fixture_path(self.directory/"build-inputs-2.json").unlink()
        self.assertEqual(self.state()["unverified_build_count"],1)
        self.assertEqual(self.progress.get("unresolved_build_count",0),0)

    def test_second_target_and_preflight_do_not_change_proof(self):
        self.build("red","failed")
        self.build("green")
        self.f.record("blocked","next","ticket_build",TEST,dict(ok=False,code="START_TIMEOUT"),
                      status="failed",started=False)
        state = self.state()
        self.assertFalse(state["last_build_attempt"]["started"])
        self.assertEqual(state["last_failure"]["call_id"],"blocked")
        self.assertEqual(state["last_build"]["call_id"],"green")
        self.assertTrue(state["last_build"]["current"])
        self.assertEqual(state.get("unresolved_build_count",0),0)

    def policy(self,turn="next"):
        state = self.state(turn)
        ctx = dict(work_state=state,relative_directories=["src"])
        p = relay.BatchPolicy("execute",dict(tools=[]),ticket_context=ctx)
        p.evidence = self.evidence
        return p

    def test_unknown_requires_settlement_on_the_original(self):
        self.build("lost","unknown")
        self.build("other-green",turn="other")
        for target in [TEST,dict(TEST,cwd="src/other")]:
            with self.assertRaises(relay.BatchError):
                self.policy().check_process("ticket_build",target)
        self.build("lost","cancelled",code="PROCESS_INTERRUPTED",processSettled=True)
        with self.assertRaises(relay.BatchError):
            self.policy("prior").check_process("ticket_build",TEST)
        for target in [TEST,dict(TEST,cwd="src/other")]:
            policy = self.policy()
            self.assertIn("lost",policy.used_ids())
            policy.check_process("ticket_build",target)
            self.assertEqual(self.progress["blocking_pending_count"],0)
            self.assertEqual(self.progress["pending"][0]["outcome"],"recheck")
        self.build("new-test",turn="next")
        self.assertFalse(self.state()["pending"])
        self.assertTrue(self.progress["last_build"]["current"])

    def test_settled_target_can_be_verified_on_a_new_candidate(self):
        previous = self.build("lost","cancelled",code="PROCESS_INTERRUPTED",processSettled=True)
        self.file.write_bytes(b"new candidate")
        self.build("other-target",target=dict(TEST,cwd="src/other"),turn="next")
        self.build("compile",target=dict(TEST,mode="default"),turn="next")
        self.assertEqual(self.state()["pending_count"],1)
        self.assertEqual(self.progress["pending"][0]["candidate_version"],previous)
        self.assertTrue(self.progress["pending"][0]["process_settled"])
        self.policy().check_process("ticket_build",TEST)
        current = self.build("fresh",turn="next")
        self.assertNotEqual(previous,current)
        state = self.state()
        self.assertEqual(state["pending_count"],0)
        self.assertEqual(state["current_build"]["candidate_version"],current)
        self.assertIn("lost",self.policy("third").used_ids())

    def test_unconfirmed_second_writer_still_blocks(self):
        self.build("first","cancelled",code="PROCESS_INTERRUPTED",processSettled=True)
        self.build("second","unknown",code="PROCESS_INTERRUPTED")
        self.build("fake","completed",turn="next")
        p = self.policy("third")
        self.assertEqual(self.progress["blocking_pending_count"],1)
        with self.assertRaises(relay.BatchError):
            p.check_process("ticket_build",TEST)

    def test_recovery_marker_requires_executor_identity_and_original(self):
        for key,fields in (("unknown",dict(processSettled=True)),("cancelled",dict(processSettled="yes"))):
            with self.subTest(status=key):
                self.build("lost",key,code="PROCESS_INTERRUPTED",**fields)
                with self.assertRaises(relay.BatchError):
                    self.policy().check_process("ticket_build",TEST)
        self.build("lost","cancelled",code="PROCESS_INTERRUPTED")
        with self.assertRaises(relay.BatchError):
            self.policy().check_process("ticket_build",TEST)
        self.build("lost","cancelled",code="PROCESS_INTERRUPTED",processSettled=True)
        self.policy().check_process("ticket_build",TEST)

    def test_untagged_compaction_restores_only_whole_authenticated_pairs(self):
        f = self.f
        def pair(key,turn):
            path = "src/"+key+".txt"
            args = dict(path=path,content="content-"+key)
            body = dict(ok=True,path=path,status="added",version=digest(args["content"].encode()))
            call,output = f.record(key,turn,"ticket_create_file",args,body)
            return call,dict(output,output=json.dumps(body))
        prior = pair("old","yesterday")
        call,output = pair("current","morning")
        other = pair("another","morning")
        user = dict(role="user",content="unattributed user")
        prompt = dict(role="user",content="request summary")
        backend = CheckedServer(("127.0.0.1",0),Backend)
        backend.counted,backend.forwarded = [],[]
        backend.output = [dict(type="message",role="assistant",content=[dict(type="output_text",text="Summary.")])]
        with running(backend), relay_process(Path(relay.__file__),f.root,backend) as endpoint:
            def sent(items,expected,kind="compaction"):
                payload = f.payload("morning",[*prior,user,*items,prompt])
                payload["client_metadata"]["x-codex-turn-metadata"] = json.dumps(
                    dict(thread_id=f.thread,turn_id="morning",request_kind=kind))
                before = len(backend.forwarded)
                status,reply = request(endpoint,payload,f.thread)
                self.assertEqual(status,200,reply)
                self.assertEqual(len(backend.forwarded),before+1)
                for stage in (backend.counted,backend.forwarded):
                    visible = stage[-1]["input"]
                    self.assertNotIn("content-old",str(visible))
                    self.assertNotIn("unattributed user",str(visible))
                    self.assertNotIn("compaction_pairs",str(visible))
                    self.assertEqual([i for i in visible if i.get("call_id")],expected)
            sent([*prior,call,other[0],other[1],output],[call,other[0],other[1],output])
            sent([call,output,user],[])
            sent([call,output],[],kind="turn")
            for damaged in ([call], [output], [output,call], [call,call,output], [call,output,output],
                            [dict(call,name="ticket_read_file"),output], [dict(call,arguments="{}"),output],
                            [call,dict(output,output="substituted")], [dict(call,namespace="other"),output]):
                with self.subTest(items=damaged):
                    sent([*damaged,*other],list(other))
            for turn in ("other",None):
                payload = f.payload(turn,[*prior,user,call,output,prompt])
                metadata = dict(thread_id=f.thread,request_kind="compaction")
                if turn:
                    metadata["turn_id"] = turn
                payload["client_metadata"]["x-codex-turn-metadata"] = json.dumps(metadata)
                before = len(backend.counted),len(backend.forwarded)
                status,_ = request(endpoint,payload,f.thread)
                self.assertEqual(status,400)
                self.assertEqual((len(backend.counted),len(backend.forwarded)),before)

    def test_unexpected_http_exception_reaches_main_thread(self):
        class Broken(Upstream):
            def do_POST(self):
                raise ConnectionResetError("unexpected reset")
        server = CheckedServer(("127.0.0.1",0),Broken)
        with self.assertRaises(ExceptionGroup) as caught:
            with running(server):
                client = http.client.HTTPConnection("127.0.0.1",server.server_port,timeout=3)
                try:
                    client.request("POST","/",b"")
                    with self.assertRaises(http.client.RemoteDisconnected):
                        client.getresponse()
                finally:
                    client.close()
        self.assertIsInstance(caught.exception.exceptions[0],ConnectionResetError)


if __name__=="__main__":
    unittest.main()
