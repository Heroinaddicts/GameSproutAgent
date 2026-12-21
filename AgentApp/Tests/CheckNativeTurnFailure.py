"""Replay failed turns with the packaged kernel, real desktop relay and a loopback provider only."""
import argparse
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import threading

from SessionTaskFixture import temporary_directory
from CheckNativeMemoryIsolation import LARGE, Responses, assert_private_home, encode, prepare_driver
from CheckNativeOutputBatch import answer, records
from OutputBatchTests import call, frames, packets


PROMPTS = ("Describe these samples.", "What was the previous result?", "What is the next step?")
COUNT, GENERATE = "/v1/responses/input_tokens", "/v1/responses"


def rollout_shape(path):
    """Extract booleans only. Never replay the user's messages, tools, paths or identifiers."""
    groups, receipts, outputs = [], {}, []
    failed = None
    with path.open("rb") as source:
        for line in source:
            row = json.loads(line)
            data = row["payload"]
            kind = data.get("type")
            if row["type"] == "event_msg":
                if kind == "task_started":
                    groups, receipts, outputs = [], {}, []
                elif kind == "item_completed" and data["item"]["type"] == "DynamicToolCall":
                    item = data["item"]
                    assert item["id"] not in receipts and type(item["success"]) is bool
                    assert item["status"] == ("completed" if item["success"] else "failed")
                    receipts[item["id"]] = item["success"]
                elif kind == "task_complete":
                    if failed is not None and data.get("last_agent_message") and not data.get("error"):
                        return failed
                    if data.get("error") and not data.get("last_agent_message") and receipts:
                        calls = [key for batch in groups for key in batch]
                        assert calls == outputs and len(set(calls)) == len(calls) and set(calls) == receipts.keys()
                        # Native completion order can differ from request order.
                        failed = [[receipts[key] for key in batch] for batch in groups]
            elif row["type"] == "response_item":
                if kind == "reasoning":
                    groups.append([])
                elif kind == "function_call":
                    if not groups:
                        groups.append([])
                    groups[-1].append(data["call_id"])
                elif kind == "function_call_output":
                    outputs.append(data["call_id"])
    raise ValueError("Expected a failed tool-bearing turn without an answer followed by a successful turn")


class Peer(Responses):
    def do_POST(self):
        peer = self.server
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        peer.calls.append((self.path, body))
        if self.path == COUNT:
            # The count request includes the complete last tool batch. Arm the
            # failure before replying, so no inference request can race it.
            if peer.fail_next:
                peer.fail_next = False
                peer.marker.touch()
            return self.reply(encode({"input_tokens": 400}))
        if self.path != GENERATE or not peer.plan or not body.get("stream"):
            return self.send_error(400, "Unexpected generation")
        items = peer.plan.pop(0)
        if items[0]["type"] == "function_call" and not any(
                group[0]["type"] == "function_call" for group in peer.plan):
            peer.fail_next = True
        events = frames(*items)
        for event in (events[0], events[-1]):
            event["response"]["id"] = "resp_" + str(len(peer.calls))
        self.reply(packets(*events), "text/event-stream")


def transport_hook(root, port, recover):
    hook = root / "transport.py"
    hook.write_text(f'''
import http.client
from pathlib import Path
import ssl

root = Path(__file__).parent
class FixtureConnection(http.client.HTTPConnection):
    def connect(self):
        if (self.host,self.port)!=("127.0.0.1",{port}):
            raise ConnectionRefusedError("Non-fixture origin")
        marker = root / "pending"
        attempts = root / "attempts"
        if marker.exists():
            with attempts.open("ab") as log:
                log.write(b"x")
            if attempts.stat().st_size == {1 if recover else 2}:
                marker.unlink()
            raise ssl.SSLEOFError(8,"private-canary")
        super().connect()
        if {recover!r} and attempts.exists():
            with attempts.open("ab") as log:
                log.write(b"+")
http.client.HTTPConnection = FixtureConnection
''', encoding="utf-8")
    return str(hook)


def context_values(request, key):
    for item in request["input"]:
        if item.get("role") != "developer":
            continue
        parts = item["content"]
        for part in ([parts] if isinstance(parts,str) else (v["text"] for v in parts)):
            for value in re.findall(f"<{key}>(.*?)</{key}>", part, re.S):
                yield json.loads(value)


def exercise(agent, driver, exe, root, peer, groups, warm, recover, via_button):
    command, env = prepare_driver(agent, driver, exe, root)
    shutil.copytree(agent.parent / "Logic/View", root / "plugins/Logic/View", dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
    profile, project = root / "profile", root / "a"
    project.mkdir()
    home = profile / "codex"
    home.mkdir()
    (home / "config.toml").write_text(
        'check_for_update_on_startup=false\n[analytics]\nenabled=false\n[features]\nplugins=false\n'
        f'[projects.{json.dumps(str(project))}]\ntrust_level="trusted"\n', encoding="utf-8")
    (profile / "projects.json").write_bytes(encode(dict(version=1, activeProject="a",
        projects=[dict(id="a", name="Fixture", path=project.as_posix())])))
    service = dict(id="provider-a", name="Loopback", model="fixture-a", contextWindow=LARGE,
                   retryLimit=1, baseUrl=f"http://127.0.0.1:{peer.server_port}/v1")
    (profile / "model-services.json").write_bytes(encode(dict(version=2, defaultId=service["id"], profiles=[service])))
    prompts = (PROMPTS[0], "继续", PROMPTS[2]) if via_button else PROMPTS
    env.update(AGENT_TURN_PROMPTS="|".join(prompts), AGENT_TEST_RELAY_HOOK=transport_hook(root, peer.server_port, recover))
    peer.marker, peer.calls, peer.plan, peer.fail_next = root / "pending", [], [], False
    expected = {}
    for group in groups:
        batch = []
        for success in group:
            key = f"sample_{len(expected)}"
            if success:
                (project / (key+".txt")).write_text("sample "+key, encoding="utf-8")
            item = call("read_file", key, path=key+".txt", line_count=1)
            expected[item["call_id"]] = "completed" if success else "failed"
            batch.append(item)
        assert batch
        peer.plan.append(batch)
    if recover:
        peer.plan.append(answer("recover", PROMPTS[0]))
        stages = ("recover",)
    else:
        peer.plan.extend([answer("follow", prompts[1]), answer("next", prompts[2])])
        stages = ("warm", "next") if warm else ("fail", "follow", "next")
    identity = None
    for stage in stages:
        env["AGENT_TURN_FAILURE_PASS"] = "button" if via_button and stage == "follow" else stage
        result = subprocess.run(command, cwd=root, env=env, capture_output=True, timeout=40)
        assert_private_home(env)
        log = result.stdout+result.stderr
        paths = [p for p,_ in peer.calls]
        print(stage, "exit", result.returncode, "counted", paths.count(COUNT), "generated", paths.count(GENERATE), flush=True)
        assert result.returncode==0 and b"Verified native failure history" in log, log[-1600:]
        session, = json.loads((profile/"sessions.json").read_bytes())["sessions"]
        current = (session["id"], session["threadId"])
        if identity is None:
            identity = current
        assert current==identity and current[1]
        turns = {"recover":0, "fail":0, "follow":1, "warm":1, "next":2}[stage]
        tail = [GENERATE] if recover else [COUNT,GENERATE]*turns
        assert paths == [COUNT,GENERATE]*len(groups) + [COUNT] + tail, paths
        attempts = (root/"attempts").read_bytes()
        assert attempts == (b"x+" if recover else b"xx"), attempts
        saved = records(profile)
        assert len(saved)==len(expected) and {r["id"]:r["status"] for r in saved}==expected
        assert all((r["session"],r["thread"])==identity and r["name"]=="read_file" for r in saved)
        failed_turn, = {r["turn"] for r in saved}
    assert not peer.plan
    before = peer.calls[2*len(groups)][1]
    assert [i["call_id"] for i in before["input"] if i.get("type")=="function_call_output"]==list(expected)
    assert not list(context_values(before,"previous_turn_outcome"))
    assert "private-canary" not in str(peer.calls)
    if recover:
        final = peer.calls[-1][1]
        assert [i["call_id"] for i in final["input"] if i.get("type")=="function_call_output"]==list(expected)
        assert not list(context_values(final,"previous_turn_outcome"))
        print("Verified single reconnect and final inference without replay.", len(expected), "tool receipts")
        return
    follow, next_request = peer.calls[-3][1], peer.calls[-1][1]
    outcome, = context_values(follow,"previous_turn_outcome")
    submission = list(context_values(follow,"gamesprout_session"))[-1]["failure_for_submission"]
    assert submission and outcome["applies_to_client_turn_id"] == submission
    assert outcome["status"]=="failed" and outcome["turn_id"]==failed_turn and outcome["thread_id"]==identity[1]
    assert outcome["tool_receipts"]==len(expected) and outcome["tools_without_receipt"]==0
    assert (outcome["phase"],outcome["delivery"],outcome["code"])==("connect","not_sent","upstream_connect_failed")
    assert prompts[1] in str(follow["input"]) and prompts[2] in str(next_request["input"])
    if via_button:
        users = [i for i in follow["input"] if i.get("role") == "user"]
        assert users[-1]["content"] == [{"type":"input_text","text":prompts[1]}], users[-1]
        assert "fixture-draft" not in str(peer.calls)
    assert all("previous_turn_outcome" not in str(i) for i in follow["input"] if i.get("role")!="developer")
    # Prior developer messages can be in the transcript. Only the latest
    # submission can activate an outcome. Success must clear that binding.
    assert list(context_values(next_request, "gamesprout_session"))[-1]["failure_for_submission"] is None
    assert all(prior == outcome for prior in context_values(next_request,"previous_turn_outcome"))
    print("Verified failure, follow-up and cold restore. Successful reads", list(expected.values()).count("completed"),
          "failed reads", list(expected.values()).count("failed"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent",type=Path)
    parser.add_argument("driver",type=Path)
    parser.add_argument("--scratch",type=Path,required=True)
    parser.add_argument("--rollout",type=Path,help="Read-only source of batch sizes and per-call outcomes")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--warm",action="store_true",help="Ask immediately, restarting only after the answer")
    mode.add_argument("--recover",action="store_true",help="Allow the last inference to connect on its second attempt")
    args = parser.parse_args()
    exe = args.agent.parent / "codex-runtime" / ("codex.exe" if os.name=="nt" else "codex")
    shape = rollout_shape(args.rollout) if args.rollout else [[True,False],[True]]
    args.scratch.mkdir(parents=True,exist_ok=True)
    with temporary_directory(prefix="turn-",dir=args.scratch.resolve()) as temp, \
            ThreadingHTTPServer(("127.0.0.1",0),Peer) as peer:
        worker=threading.Thread(target=peer.serve_forever,daemon=True)
        worker.start()
        try:
            exercise(args.agent.resolve(), args.driver.resolve(), exe.resolve(), Path(temp), peer, shape,
                     args.warm, args.recover, not (args.warm or args.recover or args.rollout))
        finally:
            peer.shutdown()
            worker.join()
