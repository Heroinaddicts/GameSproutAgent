"""Replay closed pairs as history. Reissue only validated directory queries on a synthetic tree."""
import argparse
import hashlib
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import subprocess
import threading
from types import SimpleNamespace
from urllib.parse import urlsplit

from SessionTaskFixture import temporary_directory
from CheckDispatchDelivery import result
from CheckNativeContextOverflow import AGENT, LARGE, MODEL, encode, native
from CheckNativeMemoryIsolation import assert_private_home, prepare_driver
from CheckNativeOutputBatch import Peer, answer, call, records
from OutputBatchTests import frames, packets


def history(path, ordinal, failed):
    """Retain original names, arguments, correlations and outputs, never prompts or routing metadata."""
    selected, calls, outputs, completed = [], [], [], set()
    index, prompts = 0, []
    with path.open("rb") as source:
        for line in source:
            row = json.loads(line)
            item = row["payload"]
            kind = item.get("type")
            if row["type"] == "event_msg" and kind == "task_started":
                index += 1
                turn = item["turn_id"]
            if index != ordinal:
                continue
            if row["type"] == "response_item":
                if kind == "function_call":
                    assert item["status"] == "completed" and isinstance(json.loads(item["arguments"]), dict)
                    calls.append(item["call_id"])
                    selected.append({k:item[k] for k in ("type","name","arguments","call_id","status")})
                elif kind == "function_call_output":
                    assert isinstance(item["output"], str) and item["output"]
                    outputs.append(item["call_id"])
                    selected.append({k:item[k] for k in ("type","output","call_id")})
            elif row["type"] == "event_msg" and kind == "item_completed":
                event = item["item"]
                if event["type"] == "UserMessage":
                    text, = event["content"]
                    assert text["type"] == "text" and text["text"]
                    prompts.append(text["text"])
                if event["type"] in ("DynamicToolCall", "CommandExecution"):
                    assert event["id"] not in completed and event["status"] == "completed"
                    completed.add(event["id"])
            elif row["type"] == "event_msg" and kind == "task_complete":
                assert item["turn_id"] == turn and bool(item.get("error")) == failed
                assert bool(item.get("last_agent_message")) != failed
                assert calls and calls == outputs and set(calls) == completed and len(calls) == len(completed)
                prompt, = prompts
                return SimpleNamespace(items=selected, prompt=prompt, answer=item.get("last_agent_message"),
                                       error=json.loads(item["error"]["message"]) if failed else None)
    raise ValueError("Incomplete source turn")


def verify_history(items, prior):
    ids = {item["call_id"] for item in prior}
    seen = [item for item in items if item.get("call_id") in ids]
    assert len(seen) == len(prior), ("history size", len(seen), len(prior))
    for original, actual in zip(prior, seen, strict=True):
        assert (original["type"],original["call_id"]) == (actual["type"],actual["call_id"])
        if original["type"] == "function_call":
            assert original["name"] == actual["name"]
            assert json.loads(original["arguments"]) == json.loads(actual["arguments"])
        else:
            assert original["output"] == actual["output"], ("receipt size",len(original["output"]),len(actual["output"]))


class ReplayPeer(Peer):
    """The archived terminal is an offline control, not a model-generated continuation."""
    def do_POST(self):
        source = self.server.source
        if source is None:
            return super().do_POST()
        if self.path != "/v1/responses" or self.server.received is not None:
            return self.send_error(400,"Unexpected control request")
        self.server.received = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if source.error:
            data = encode(source.error)
            self.send_response(400)
            self.send_header("Content-Type","application/json")
            self.send_header("Content-Length",str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        final, = answer("original","")
        final["content"][0]["text"] = source.answer
        self.reply(packets(*frames(final)),"text/event-stream")


def replay_terminal(exe, root, peer, source):
    root.mkdir()
    policy = root / "seed.json"
    policy.write_bytes(encode(dict(agents={AGENT:dict(pinnedContext={},budgetPolicy={})})))
    client = SimpleNamespace(policy=policy,endpoint=urlsplit(f"http://127.0.0.1:{peer.server_port}/v1"))
    peer.source, peer.received = source, None
    notices = []
    with native(exe,root,client,LARGE,prior_items=source.items,notifications=notices) as (thread,turn,_):
        final,compacted,errors = turn(source.prompt)
    assert not compacted and not any(errors)
    assert peer.received and source.prompt in str(peer.received["input"])
    rollout, = (root/"codex/sessions").glob("*/*/*/rollout-*-"+thread+".jsonl")
    with rollout.open("rb") as source_file:
        saved = (row["payload"] for row in map(json.loads,source_file) if row["type"]=="response_item")
        verify_history(saved,source.items)
    verify_history(peer.received["input"],source.items)
    assert not any(k=="item/tool/call" or p.get("item",{}).get("type") in ("commandExecution","dynamicToolCall")
                   for k,p in notices)
    assert final["status"] == ("failed" if source.error else "completed")
    if source.error:
        assert final.get("error") and not any(i["type"]=="agentMessage" for i in final["items"])
    else:
        assert [i["text"] for i in final["items"] if i["type"]=="agentMessage"] == [source.answer]
    print("PASS recorded terminal",final["status"],"original pairs",len(source.items)//2,"executions 0",flush=True)
    peer.source, peer.received = None,None


def verify_terminal(home, thread, turn, expected, message):
    path, = home.glob("sessions/*/*/*/rollout-*-" + thread + ".jsonl")
    active, finished, tools = False, False, {}
    with path.open("rb") as stream:
        for line in stream:
            row = json.loads(line)
            if row["type"] != "event_msg":
                continue
            event = row["payload"]
            if event["type"] == "task_started":
                active = event["turn_id"] == turn
            if not active:
                continue
            if event["type"] == "item_completed" and event["item"]["type"] == "DynamicToolCall":
                item = event["item"]
                assert item["id"] not in tools and not finished
                tools[item["id"]] = item["success"]
                assert item["status"] == ("completed" if item["success"] else "failed")
            elif event["type"] == "task_complete":
                assert not finished and not event.get("error") and event["turn_id"] == turn
                assert event["last_agent_message"] == message
                finished = True
    assert finished and tools == expected


def exercise(agent, driver, root, peer, source):
    exe = agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    command, env = prepare_driver(agent, driver, exe, root)
    from ReaInspection import configure_runtime
    configure_runtime(root, env, True, agent)
    profile, project = root / "profile", root / "sample"
    home = profile / "codex"
    home.mkdir()
    project.mkdir()
    example = project / "example.txt"
    example.write_bytes(b"Independent local evidence.\n")
    sha = hashlib.sha256(example.read_bytes()).hexdigest()
    (home / "config.toml").write_text(
        'check_for_update_on_startup=false\n[analytics]\nenabled=false\n[features]\nplugins=false\n'
        f'[projects.{json.dumps(str(project))}]\ntrust_level="trusted"\n', encoding="utf-8")
    (profile / "projects.json").write_bytes(encode(dict(version=1, activeProject="a",
        projects=[dict(id="a", name="Fixture", path=project.as_posix())])))
    service = dict(id="provider-a", name="Offline", model=MODEL, contextWindow=LARGE, retryLimit=1,
                   baseUrl=f"http://127.0.0.1:{peer.server_port}/v1")
    (profile / "model-services.json").write_bytes(encode(dict(version=2, defaultId=service["id"], profiles=[service])))

    def run(prompt, plan):
        peer.stage, peer.calls, peer.plan, peer.forwarded_correction = "arguments", [], list(plan), False
        child = subprocess.run(command, cwd=root, env=dict(env,AGENT_BATCH_PROMPT=prompt),
                               timeout=40, capture_output=True)
        assert_private_home(env)
        assert child.returncode == 0 and b"Memory isolation turns finished" in child.stderr + child.stdout, (
            "host exit",child.returncode,"requests",len(peer.calls),"remaining",len(peer.plan))
        assert not peer.plan and not peer.forwarded_correction
        assert [p for p,_ in peer.calls] == ["/v1/responses/input_tokens","/v1/responses"] * len(plan)
        session, = json.loads((profile / "sessions.json").read_bytes())["sessions"]
        return session["threadId"]

    prompt = source.prompt if source else "sample-details"
    prior, expected, observed = [], {}, {}
    if source:
        assert source.error
        for item in source.items:
            if item["type"] != "function_call":
                continue
            # Never relay an arbitrary recorded operation. The only source-derived
            # inputs are bounded local listing/glob queries against empty fixtures.
            assert item["name"] in ("ticket_list_directory","ticket_find_files")
            args = json.loads(item["arguments"])
            assert args.keys() <= {"path","limit","pattern"}
            path = args["path"]
            parts = [] if path == "." else path.split("/")
            if not all(re.fullmatch("[A-Za-z0-9_-]+", part) for part in parts):
                raise ValueError("Expected simple project-relative query directories")
            target = project.joinpath(*parts)
            assert target.resolve().is_relative_to(project)
            target.mkdir(parents=True,exist_ok=True)
            assert type(args["limit"]) is int and 1 <= args["limit"] <= 200
            if "pattern" in args:
                assert re.fullmatch(r"(?:\*\*/)?[a-zA-Z0-9_.*?-]{1,100}",args["pattern"])
            assert re.fullmatch("[a-zA-Z0-9_-]{1,100}",item["call_id"])
            prior.append(dict(item,id="fc_query_"+str(len(prior))))
        assert len(prior) == 8
        (project/"evidence").mkdir()
        rejected = call("rea_inspect","unpaired",view="overview")
        independent = call("ticket_list_directory","independent",path="evidence")
        corrected = call("rea_inspect","corrected",view="catalog")
    else:
        rejected = call("rea_inspect","unpaired",path=example.name,view="compare")
        independent = call("read_file","independent",path=example.name)
        corrected = call("rea_inspect","corrected",path=example.name,view="overview")

    def require_group(request, group):
        menu = {item.get("name") for item in request["tools"]}
        assert all(i["name"] in menu for i in group)
        for item in group:
            assert item["call_id"] not in expected
            expected[item["call_id"]] = item
        return group

    def receipt(request, key):
        output, = (item["output"] for item in request["input"] if item.get("type") == "function_call_output"
                   and item.get("call_id") == key)
        return output if isinstance(output,str) else "\n".join(p["text"] for p in output)

    def query_batch(offset):
        def send(request):
            if offset:
                for item in prior[offset-4:offset]:
                    assert receipt(request,item["call_id"])
            return require_group(request,prior[offset:offset+4])
        return send

    def initial(request):
        for item in prior:
            assert receipt(request,item["call_id"])
        return require_group(request,[rejected,independent])

    def repair(request):
        failure = result(request,"unpaired")
        assert failure["ok"] is False and failure["code"] == "INVALID_ARGUMENT"
        if source:
            assert result(request,"independent")["ok"] is True
        else:
            assert "Independent local evidence." in receipt(request,independent["call_id"])
        observed["failure"] = failure
        return require_group(request,[corrected])

    def finish(request):
        inspection = result(request,"corrected")
        assert inspection["ok"] and inspection["view"] == json.loads(corrected["arguments"])["view"]
        if not source:
            assert inspection["path"] == example.name and any(sha in item for item in inspection["items"])
        assert result(request,"unpaired") == observed["failure"]
        return answer("final",prompt)

    plan = [query_batch(i) for i in range(0,len(prior),4)] + [initial,repair,finish]
    thread = run(prompt,plan)
    assert thread
    rows = records(profile)
    assert len(rows) == len(expected) and {row["id"] for row in rows} == expected.keys()
    turn, = {row["turn"] for row in rows}
    successful = {key:key!=rejected["call_id"] for key in expected}
    for row in rows:
        proposal = expected[row["id"]]
        assert row["thread"] == thread and row["status"] == ("completed" if successful[row["id"]] else "failed")
        assert (row["name"],row["args"]) == (proposal["name"],json.loads(proposal["arguments"]))
        if not successful[row["id"]]:
            assert json.loads(row["output"]) == observed["failure"]
    verify_terminal(home, thread, turn, successful, "ack-" + prompt)
    assert hashlib.sha256(example.read_bytes()).hexdigest() == sha
    print("PASS reconstructed rejected proposal and continuation", "reissued directory queries",len(prior),
          "new native receipts",len(rows),"same-turn final reply",flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent",type=Path,nargs="?")
    parser.add_argument("driver",type=Path,nargs="?")
    parser.add_argument("--scratch",type=Path)
    parser.add_argument("--success-rollout",type=Path,help="Read only the closed pairs of turn 3.")
    parser.add_argument("--failure-rollout",type=Path,help="Read only the closed pairs of failed turn 1.")
    parser.add_argument("--facts-only",action="store_true")
    args = parser.parse_args()
    if bool(args.success_rollout) != bool(args.failure_rollout):
        parser.error("Supply both recorded turns or neither")
    cases = []
    if args.success_rollout:
        cases = [history(args.success_rollout,3,False),history(args.failure_rollout,1,True)]
        print("Verified original completed pairs",*[len(source.items)//2 for source in cases],
              "Unrecorded rejected call and subsequent model steps will be reconstructed.",flush=True)
    if args.facts_only:
        if not args.success_rollout:
            parser.error("Expected recorded turns")
        return
    if not args.agent or not args.driver or not args.scratch:
        parser.error("Supply AgentAppTestHost, the native memory isolation driver and --scratch")
    scratch = args.scratch.resolve()
    if args.success_rollout and scratch.is_relative_to(Path(__file__).resolve().parents[2]):
        parser.error("Keep real-history scratch outside the repository")
    scratch.mkdir(parents=True,exist_ok=True)
    agent = args.agent.resolve()
    exe = agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    with temporary_directory(dir=scratch) as temp, ThreadingHTTPServer(("127.0.0.1",0),ReplayPeer) as peer:
        peer.source = None
        worker = threading.Thread(target=peer.serve_forever,daemon=True)
        worker.start()
        try:
            for index,source in enumerate(cases):
                replay_terminal(exe,Path(temp)/str(index),peer,source)
            exercise(agent,args.driver.resolve(),Path(temp),peer,cases[-1] if cases else None)
        finally:
            peer.shutdown()
            worker.join()


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Replay requires assertions")
    main()
