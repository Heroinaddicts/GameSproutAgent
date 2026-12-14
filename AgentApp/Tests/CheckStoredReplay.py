"""Run the Qt Agent page twice on an isolated, read-only copy of an archived delivery."""
import argparse
import datetime as dt
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import uuid

parser = argparse.ArgumentParser()
for arg in ("agent", "driver", "adapter", "scratch"):
    parser.add_argument(arg, type=Path)
parser.add_argument("--source", type=Path)
parser.add_argument("--turn")
parser.add_argument("--payment", action="store_true")
parser.add_argument("--rea-preview", choices=("Offline","Runtime"))
parser.add_argument("--ticket", type=int, default=2)
args = parser.parse_args()
args.scratch.mkdir(parents=True, exist_ok=True)
if args.rea_preview:
    preview_fixture = tempfile.TemporaryDirectory(prefix="replay-", dir=args.scratch)
    run = Path(preview_fixture.name)
else:
    run = Path(tempfile.mkdtemp(prefix="replay-", dir=args.scratch))
profile = run / "profile"
def write(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, ensure_ascii=False), encoding="utf-8")
def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))
def load_archive():
    match = [j for p in (args.source / "agent-history").glob("*.json")
             if (j := read(p))["turn"] == args.turn]
    assert len(match) == 1
    old = match[0]
    path, = (args.source / "codex/sessions").rglob(f"*{old['thread']}.jsonl")
    order = read(args.source / "collaborations" / f"{args.ticket}.json")
    assert order["responder"] == old["session"]
    # Only replay through this delivery's first sign-off. Importing later open
    # work into a desktop test could legitimately wake the automatic dispatcher.
    signed = next(i for i, event in enumerate(order["events"]) if event["action"] == "sign")
    order["events"] = order["events"][:signed+1]
    order.pop("repairTurns", None)
    return old, path, order

def example():
    pid, sid, thread, turn = (str(uuid.uuid4()) for _ in range(4))
    main = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), pid))
    old = dict(version=1, session=sid, thread=thread, turn=turn, events=[
        dict(seq=1, ms=100000, actor="", kind="answer", item="old", text="交付完成")])
    if args.payment:
        old["events"] = [
            dict(seq=1, ms=1000, actor="", kind="state", item="running", text="running", ticket=args.ticket),
            dict(seq=2, ms=2000, actor="", kind="work-note", item="build-note", text="准备构建"),
            dict(seq=3, ms=3000, actor="", kind="state", item="failed",
                 text="unexpected status 402 Payment Required: Insufficient Balance, url: http://127.0.0.1:1/private-route/v1/responses")]
    rows = []
    def emit(kind, **payload):
        stamp = dt.datetime.fromtimestamp(len(rows)+1, dt.timezone.utc).isoformat()
        rows.append(dict(timestamp=stamp, type=kind, payload=payload))
    emit("session_meta", id=thread)
    emit("event_msg", type="task_started", turn_id=turn)
    emit("response_item", type="function_call_output", name="gamesprout_collaboration_event",
         internal_chat_message_metadata_passthrough={"turn_id": turn},
         output=json.dumps(dict(number=args.ticket, kind="execute", requester=main, responder=sid, revision=2)))
    for number, name, action, failed in [(1,"collaboration_inbox","",False),(2,"collaboration_request","deliver",True),
                                         (3,"collaboration_request","deliver",False)]:
        cid = str(number)
        target = args.ticket + 1 if name == "collaboration_inbox" else args.ticket
        # The rejected delivery specifies its target. The retry relies on the turn's assignment.
        fields = dict(number=target) if not action else dict(action=action)
        if failed:
            fields.update(number=target, revision=2)
        emit("response_item", type="function_call", call_id=cid, name=name, arguments=json.dumps(fields))
        emit("event_msg", type="item_completed", turn_id=turn, item=dict(type="McpToolCall", id=cid,
             status="failed" if failed else "completed",result=dict(isError=failed)))
        output = "invalid field" if failed else json.dumps(dict(number=target, status="delivered", delivery_version=1,
                                                                requester=main, responder=sid, revision=3))
        emit("response_item", type="function_call_output", call_id=cid, output=output)
    for cid, name, path in [("read", "ticket_read_file", "src/one.go"), ("list", "ticket_list_directory", "tests/Bin")]:
        emit("response_item", type="function_call", call_id=cid, name=name, arguments=json.dumps({"path":path}))
    hostile = '<a href="ticket:98765">fixture</a> & value'
    snippet = {18:"func renderNotice(w io.Writer, value string) error {",
               19:"    const markup = `"+hostile+"`", 20:'    if value == "" {',
               21:"        return nil", 22:"    }", 23:"    _, err := fmt.Fprint(w, markup, value)",
               24:"    return err", 25:"}", 26:""}
    lines = [dict(number=n, text=snippet.get(n,"    // line "+str(n)+" verify the notice value"*4),
                  truncated=n == 34) for n in range(18, 140)]
    read_result = dict(lines=lines, path="src/one.go", next_line=140, version="abcd", ok=True)
    directory = dict(entries=[dict(path="tests/Bin/lib", type="directory"), dict(path="tests/Bin/main.go", type="file")],
                     next_offset=2, ok=True)
    def result(cid, body):
        emit("event_msg", type="item_completed", turn_id=turn, item=dict(type="McpToolCall", id=cid, status="completed"))
        emit("response_item", type="function_call_output", call_id=cid,
             output=body if isinstance(body,str) else json.dumps(body, separators=(",", ":")))
    result("read", read_result)
    result("list", directory)
    for cid, name, body in [
        ("find", "ticket_find_files", dict(matches=["src/a.go","tests/a.go"],truncated=True)),
        ("search", "ticket_search_text", dict(matches=[dict(path="src/a.go",line=37,text="    set(value)")],skipped=2,truncated=False)),
        ("partial", "ticket_read_file", "ticket_read_file ✓\n"+json.dumps(read_result, separators=(",", ":"))[:931]),
    ]:
        emit("response_item", type="function_call", call_id=cid, name=name, arguments=json.dumps({"path":"src"}))
        result(cid,body)
    emit("response_item", type="message", role="assistant", content=[dict(type="output_text",text="交付完成")])
    emit("event_msg", type="task_complete", turn_id=turn)
    source = run / f"rollout-fixture-{thread}.jsonl"
    source.write_text("\n".join(map(json.dumps, rows)),encoding="utf-8")
    order = dict(version=1, number=args.ticket, project=pid, requester=main, responder=sid,title="修复编译",acceptance="交付可核对的回执",
                 events=[dict(action=a, actor=who, operation="op-"+a, note=a, paths=[], snapshot="",received=True,
                              createdMs=ms) for a,who,ms in [("create",main,1000),("accept",sid,2000),
                                                           ("deliver",sid,11000),("sign",main,60000)]])
    return old,source,order

old, journal, order = load_archive() if args.source else example()
sid, thread, turn = (old[k] for k in ("session","thread","turn"))
project = order["project"]
workspace = run / "project"
workspace.mkdir()
write(profile/"projects.json", dict(version=1,activeProject=project,projects=[dict(id=project,name="GoEngine-Services" if args.source else "ReplayLab",path=workspace.as_posix())]))
write(profile/"sessions.json", dict(version=1,selected={},sessions=[dict(id=sid,projectId=project,name="GFoundation",threadId="",
      parentSessionId=order["requester"],responsibility="开发 GFoundation",relativeDirectory=".",relativeDirectories=["."])]))
write(profile/"collaborations"/f"{args.ticket}.json",order)
key = hashlib.sha256(json.dumps([sid,thread,turn],separators=(",",":")).encode()).hexdigest()
write(profile/"agent-history"/(key+".json"),old)
dest=profile/"codex/sessions/archive"
dest.mkdir(parents=True)
if not args.payment:
    shutil.copyfile(journal,dest/journal.name)
plugins=run/"plugins"/"Logic"
shutil.copytree(args.agent.parent/"Logic",plugins,ignore=shutil.ignore_patterns("*.pdb","CodexAdapterModule.*"))
shutil.copy2(args.adapter,plugins/"Module")
shutil.copy2(args.driver,plugins/"View")
env=dict(os.environ,AGENTAPP_DATA_DIR=str(profile),REPLAY_PROJECT=project,REPLAY_SESSION=sid,REPLAY_THREAD=thread,
         REPLAY_TURN=turn,REPLAY_TICKET=str(args.ticket),REPLAY_EVIDENCE=str(run),
         REPLAY_PAYMENT=str(int(args.payment)),
         REPLAY_REFERENCE="" if args.source else str(args.ticket+1))
print(run,flush=True)
if args.rea_preview:
    from ReaInspection import configure_runtime, sample
    configure_runtime(run, env, args.rea_preview == "Runtime")
    if args.rea_preview == "Runtime" and os.name == "nt" and not env.get("QT_QPA_FONTDIR") and env.get("SYSTEMROOT"):
        env["QT_QPA_FONTDIR"] = str(Path(env["SYSTEMROOT"]) / "Fonts")
    env["AGENT_REA_PREVIEW"] = args.rea_preview
    (workspace / "sample data.bin").write_bytes(sample())
    if args.rea_preview == "Runtime":
        from ReaInspection import managed_sample
        fixture = workspace / "app-fixture"
        fixture.mkdir()
        (fixture / "App.exe").write_bytes(sample())
        (fixture / "Demo.dll").write_bytes(managed_sample())
        (workspace / "Calculator.dll").write_bytes(managed_sample())
        (workspace / "CalculatorV2.dll").write_bytes(managed_sample().replace(b"LongAnswer", b"NextAnswer"))
    (run / "outside.bin").write_bytes(b"outside the fixture project")
for attempt in range(1 if args.rea_preview else 2):
    result=subprocess.run([str(args.agent),"--plugin-dir="+str(plugins.parent)],env=env,capture_output=True,timeout=65)
    print((result.stdout+result.stderr).decode("utf-8",errors="replace"),flush=True)
    marker = b"Verified local REA preview" if args.rea_preview else b"Verified native replay"
    if result.returncode or marker not in result.stdout:
        raise SystemExit(1)
    if args.rea_preview:
        if args.rea_preview == "Runtime":
            for name in ("preview", "catalog", "inventory", "compare", "compare-narrow", "il-methods",
                         "il-operands", "il-instructions", "official-tools", "official-index",
                         "official-filter", "official-artifact", "official-directory", "official-settings"):
                screenshot = run / f"rea-{name}.png"
                with screenshot.open("rb") as image:
                    assert image.read(8) == b"\x89PNG\r\n\x1a\n", screenshot
                print("REA preview:", screenshot, flush=True)
        # The fake adapter saves every Send. Manual preview must not generate a turn or a tool receipt.
        assert not (profile/"fixture-rollouts.json").exists()
        assert not any((profile/"project-tool-runs").rglob("*.json"))
        assert not any((profile/"session-work").glob("*.json"))
        assert len(list((profile/"agent-history").glob("*.json"))) == 1
        assert [event["action"] for event in read(profile/"collaborations"/f"{args.ticket}.json")["events"]] == [
            event["action"] for event in order["events"]]
        assert (workspace / "sample data.bin").read_bytes() == sample()
        if args.rea_preview == "Runtime":
            assert (workspace / "Calculator.dll").read_bytes() == managed_sample()
            assert (workspace / "CalculatorV2.dll").read_bytes() == managed_sample().replace(b"LongAnswer", b"NextAnswer")
        continue
    if not args.source and not args.payment:
        history = read(profile/"agent-history"/(key+".json"))
        ledger = read(profile/"collaborations"/f"{args.ticket}.json")
        delivered, = [e for e in ledger["events"] if e["action"] == "deliver"]
        assert history["session"] == delivered["actor"]
        assert [(e["item"], e["ticket"], e["outcome"]) for e in history["events"] if e["action"] == "deliver"] == [
            ("2", ledger["number"], ""), ("2", ledger["number"], "error"),
            ("3", ledger["number"], ""), ("3", ledger["number"], "delivered")]

if args.rea_preview:
    preview_fixture.cleanup()
    assert not run.exists()
