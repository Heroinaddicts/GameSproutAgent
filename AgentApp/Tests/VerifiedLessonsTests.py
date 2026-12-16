"""Offline RPC and policy checks. The real relay uses its private stdin channel."""
from concurrent.futures import ThreadPoolExecutor
import http.client
import json
import os
from pathlib import Path
import queue
import socket
import subprocess
import sys
import threading
import unittest
from urllib.parse import urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import budget_guard as guard
import lesson_engine as engine
from NativeCorrectionTests import AGENT, ANSWER, MODEL, THREAD, RelayFixture, encode, request


SCHEMA = dict(required=["path"],properties={"path":{"type":"string"},
              "line_count":{"type":"integer","minimum":1,"maximum":200}})
TOOL = dict(name="read_file",type="function",parameters=SCHEMA)
CONTROLS = {"read_file":{"line_count":"quantity"}}


def evidence(old=80,new=10,verified=True):
    recipe = [1,0,old,new]
    return dict(tool=engine._hash("read_file"),pattern=engine._hash(*recipe[:2]),
                fingerprint=engine._hash(*recipe),recipe=recipe,verified=verified)


class VerifiedLessonsTests(unittest.TestCase):
    def setUp(self):
        self.frames = []
        self.summary = json.dumps([evidence()])
        self.root = Path(__file__).resolve().parent
        self.ctx = dict(agent_role="component_lead",agent_id="a",project_id="p",session_id="a",
                        workspace_roots=["/fixture"],learnableReadControls=CONTROLS)
        self.memory = engine.NativeMemory(self.respond)

    def respond(self, **frame):
        self.assertEqual(frame["op"], "read")
        self.frames.append(frame)
        self.memory.accept({"requestId":frame["requestId"],"result":{"summary":self.summary}})

    def apply(self, *, context=None, tool=TOOL, model="model", origin="service-a", profile="profile",
              stage="project", turn="turn", thread="thread", native=True):
        agent = engine.Engine(self.root,memory=self.memory if native else None)
        req = {"model":model,"input":[]}
        trace = agent.apply(req,[],"p","a",thread,turn,profile,origin,stage,
                            context or self.ctx,[("",tool)],lambda **kw:None,route="host-id")
        if trace:
            self.assertEqual(trace,{"lessonApplied":True})
            self.assertEqual(len(req["input"]),1)
        else:
            self.assertEqual(req["input"],[])
        return str(req["input"]) if trace else ""

    def test_verified_advice_is_numeric_only_and_current_menu_bound(self):
        note=self.apply()
        self.assertIn("read_file",note)
        self.assertIn("line_count=10",note)
        self.assertNotIn("host-id",note)
        self.assertNotIn("evidence",str(self.frames))
        self.assertEqual(self.frames[0]["modelRoute"],"host-id")
        self.assertFalse(self.apply(tool=dict(TOOL,parameters=dict(SCHEMA,required=["path","line_count"]))))
        self.assertFalse(self.apply(tool=dict(TOOL,parameters={"properties":{"other":dict(type="integer")}})))

    def test_scope_is_stable_per_grant_not_per_task(self):
        self.apply()
        first=self.frames[-1]["scope"]
        self.apply(turn="new",context=dict(self.ctx,task_id="next"))
        self.assertEqual(first,self.frames[-1]["scope"])
        for changed in (dict(profile="alternate"),dict(origin="another-service"),dict(model="other"),
                        dict(thread="other"),dict(stage="act"),dict(context=dict(self.ctx,verificationOnly=True)),
                        dict(context=dict(self.ctx,workspace_roots=["/other"])),
                        dict(context=dict(self.ctx,sandbox="read-only")),
                        dict(tool=dict(TOOL,parameters=dict(SCHEMA,title="changed")))):
            self.apply(**changed)
            self.assertNotEqual(first,self.frames[-1]["scope"],changed)

    def test_denied_or_foreign_principal_never_calls_memory(self):
        for changed in (dict(agent_id="other"),dict(session_id="a2"),dict(project_id="other"),
                        dict(learnableReadControls={}),dict(work_state={"terminal_receipt":{"action":"done"}}),
                        dict(agent_role="guardian"),dict(agent_role="read"),dict(agent_role="test")):
            self.assertFalse(self.apply(context=dict(self.ctx,**changed)))
        self.assertFalse(self.apply(turn=""))
        self.assertFalse(self.frames)

    def test_no_file_fallback_after_native_disconnect(self):
        self.assertTrue(self.apply())
        self.assertFalse(self.apply(native=False))
        self.memory.close()
        self.assertFalse(self.apply())
        self.assertEqual(len(self.frames),1)

    def test_unverified_and_wrong_types_never_recalled(self):
        for verified in (False,0,1,"true",None,[]):
            self.summary=json.dumps([evidence(verified=verified)])
            self.assertFalse(self.apply())

    def test_bad_recipe_and_schema_mismatch(self):
        for recipe in ([1,0,80,201],[1,0,80,0],[1,0,1,1],[True,0,80,10],
                       [1,0,80,-1],[1,-1,80,1],[2,0,80,10],[1,0,80,"secret"],[1,0,80],None):
            row=dict(evidence(),recipe=recipe)
            if recipe:
                row.update(pattern=engine._hash(*recipe[:2]),fingerprint=engine._hash(*recipe))
            self.summary=json.dumps([row])
            self.assertFalse(self.apply(),recipe)

    def test_invalid_digest_or_untrusted_content_is_not_an_instruction(self):
        for change in (dict(tool=engine._hash("write")),dict(pattern="a"*64),
                       dict(fingerprint="b"*64),dict(note="untrusted")):
            self.summary=json.dumps([dict(evidence(),**change)])
            self.assertFalse(self.apply())

    def test_duplicate_keys_and_conflicting_patterns_fail_closed(self):
        for summary in (self.summary.replace('"verified": true','"verified": false, "verified": true'),
                        json.dumps([evidence(),evidence(new=20)]),json.dumps([evidence(),None])):
            self.summary=summary
            self.assertFalse(self.apply())

    def test_large_and_corrupt_summary_is_not_repaired_by_the_relay(self):
        for value in (None,{},'{"broken":',"[",json.dumps([evidence()]*129),self.summary+" "*(96*1024)):
            self.summary=value
            self.assertFalse(self.apply())
        self.assertEqual(len(self.frames),6)
        self.assertTrue(all(row["op"]=="read" for row in self.frames))

    def test_revocation_takes_effect_on_the_very_next_request(self):
        self.assertTrue(self.apply())
        self.summary=None
        self.assertFalse(self.apply(turn="other"))
        self.assertEqual(len(self.frames),2)

    def test_unpublished_tools_do_not_trigger_a_read(self):
        for name in ("write_file","create_file","ticket_build","shell","run_isolated_command","unknown"):
            self.assertFalse(self.apply(tool=dict(TOOL,name=name)))
        self.assertFalse(self.frames)


class RelayMemoryTests(RelayFixture):
    def setUp(self):
        super().setUp()
        policy = json.loads(self.relay.policy.read_bytes())
        policy["agents"][AGENT]["pinnedContext"]["learnableReadControls"] = CONTROLS
        self.relay.policy.write_bytes(encode(policy))

    def test_disconnect_during_memory_wait_never_sends_count_or_generation(self):
        frames = queue.Queue()
        memory = self.relay.native_memory = engine.NativeMemory(lambda **frame: frames.put(frame))
        client=http.client.HTTPConnection("127.0.0.1",self.relay.server_port,timeout=5)
        self.addCleanup(client.close)
        client.request("POST","/guard/responses",encode(request(tools=[TOOL])),{"thread-id":THREAD})
        frame = frames.get(timeout=3)
        self.assertEqual((frame["op"],frame["agent"],frame["thread"]),("read",AGENT,THREAD))
        client.sock.shutdown(socket.SHUT_WR)
        memory.accept(dict(requestId=frame["requestId"],result={"summary":json.dumps([evidence()])}))
        self.assertEqual(client.sock.recv(1),b"")
        self.assertFalse(self.peer.paths)
        self.assertFalse(memory.waiting)
        self.assertFalse((self.relay.policy.parent/"provider-usage.jsonl").exists())

    def test_managed_relay_stdin_routes_and_memory_are_separate(self):
        root=self.relay.policy.parent
        env={k:v for k,v in os.environ.items() if not k.startswith(("AGENTAPP_","PYTHON"))}
        env.update(AGENTAPP_QWEN_BASE_URL=f"http://127.0.0.1:{self.peer.server_port}/v1",
                   AGENTAPP_RELAY_NATIVE_MEMORY="1", AGENTAPP_RELAY_MODEL=MODEL)
        self.peer.item=ANSWER
        self.peer.media="application/json"
        self.peer.wire=encode(dict(status="completed",output=[ANSWER],usage=dict(input_tokens=20,output_tokens=5)))
        policy=json.loads(self.relay.policy.read_bytes())
        row=policy["agents"][AGENT]
        del row["modelRoute"],row["modelProfileId"]
        self.relay.policy.write_bytes(encode(policy))
        result=queue.Queue()
        def read(frame):
            for line in frame:
                result.put(json.loads(line))
        with subprocess.Popen([sys.executable,"-B","-u",str(Path(guard.__file__).resolve()),str(self.relay.policy),
                               "--parent-stdin"],cwd=root.parent,env=env,stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE,stderr=subprocess.PIPE) as process:
            reader=threading.Thread(target=read,args=(process.stdout,),daemon=True)
            reader.start()
            def write(frame):
                process.stdin.write(encode(frame)+b"\n")
                process.stdin.flush()
            try:
                write(dict(auth_mode="profile",api_key=""))
                endpoint=urlsplit(result.get(timeout=6)["endpoint"])
                self.assertEqual(endpoint.hostname,"127.0.0.1")
                def generate():
                    client=http.client.HTTPConnection(endpoint.hostname,endpoint.port,timeout=8)
                    try:
                        client.request("POST",endpoint.path+"/responses",encode(request(stream=False,tools=[TOOL])),
                                       {"thread-id":THREAD})
                        with client.getresponse() as response:
                            return response.status,response.read()
                    finally:
                        client.close()
                with ThreadPoolExecutor(1) as pool:
                    pending=pool.submit(generate)
                    frame=result.get(timeout=4)
                    self.assertEqual(frame["kind"],"native_memory")
                    self.assertEqual(frame["op"],"read")
                    self.assertEqual(frame["turn"],"turn-1")
                    self.assertFalse(self.peer.paths)
                    write(dict(op="routes",routes={}))
                    write(dict(op="memory",requestId=frame["requestId"],result={"summary":json.dumps([evidence()])}))
                    status,body=pending.result(timeout=6)
                    self.assertEqual(status,200,body)
                self.assertEqual(self.peer.paths,["/v1/responses/input_tokens","/v1/responses"])
                for wire in self.peer.requests:
                    self.assertIn(b"line_count=10",wire)
                    self.assertNotIn(frame["requestId"].encode(),wire)
                    self.assertNotIn(frame["scope"].encode(),wire)
                self.assertFalse((root/"verified-lessons.json").exists())
            finally:
                process.stdin.close()
                try:
                    process.wait(timeout=5)
                finally:
                    if process.poll() is None:
                        process.kill()
                        process.wait()
                    reader.join(timeout=2)
            self.assertFalse(reader.is_alive())
            self.assertEqual(process.returncode,0,process.stderr.read())


if __name__ == "__main__":
    unittest.main()
