"""Run the Qt Agent page twice on an isolated, read-only copy of an archived delivery."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import uuid
from TestPluginFixture import temporary_plugins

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
run = Path(tempfile.mkdtemp(prefix="replay-", dir=args.scratch))
print("Replay evidence:", run, flush=True)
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
    order = read(args.source / "collaborations" / f"{args.ticket}.json")
    assert order["responder"] == old["session"]
    # Only replay through this delivery's first sign-off. Importing later open
    # work into a desktop test could legitimately wake the automatic dispatcher.
    signed = next(i for i, event in enumerate(order["events"]) if event["action"] == "sign")
    order["events"] = order["events"][:signed+1]
    order.pop("repairTurns", None)
    return old, order

def example():
    pid, sid, thread, turn = (str(uuid.uuid4()) for _ in range(4))
    main = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), pid))
    events = []
    def observe(kind, item, text, ticket=0, action="", outcome="", **extra):
        seq = len(events)+1
        events.append(dict(seq=seq, ms=1000*seq, actor="", kind=kind, item=item, text=text,
                           ticket=ticket, action=action, outcome=outcome, **extra))
    old = dict(version=1, session=sid, thread=thread, turn=turn, revision=1, events=events)
    observe("state","running","running",args.ticket)
    if args.payment:
        observe("work-note","build-note","准备构建")
        observe("state","failed","unexpected status 402 Payment Required: Insufficient Balance, url: http://127.0.0.1:1/private-route/v1/responses")

    # The desktop opens an already observed timeline. TicketHistory separately
    # replays the real native items through the application and checks attribution.
    def tool(cid, name, fields, body, *, failed=False, deferred=False):
        target, action = fields.get("number",0), fields.get("action","")
        observe("tool-start",cid,name,target,action,toolTarget=fields)
        output = body if isinstance(body,str) else json.dumps(body,separators=(",",":"))
        def finish():
            observe("tool-result",cid,name+(" ×\n" if failed else " ✓\n")+output,target,action,
                    "error" if failed else "delivered" if action=="deliver" else "ok")
        if deferred:
            return finish
        finish()
    if not args.payment:
        tool("1","collaboration_inbox",dict(number=args.ticket+1),dict(number=args.ticket+1))
        fields = dict(number=args.ticket,action="deliver")
        tool("2","collaboration_request",fields,"invalid field",failed=True)
        tool("3","collaboration_request",fields,dict(number=args.ticket,status="delivered",delivery_version=1,
                                                     requester=main,responder=sid,revision=3))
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
    if not args.payment:
        # Keep the directory scan pending when the file result arrives.
        read_done = tool("read","ticket_read_file",dict(path="src/one.go"),read_result,deferred=True)
        list_done = tool("list","ticket_list_directory",dict(path="tests/Bin"),directory,deferred=True)
        read_done()
        list_done()
        tool("find","ticket_find_files",dict(path="src"),dict(matches=["src/a.go","tests/a.go"],truncated=True))
        tool("search","ticket_search_text",dict(path="src"),dict(
            matches=[dict(path="src/a.go",line=37,text="    set(value)")],skipped=2,truncated=False))
        tool("partial","ticket_read_file",dict(path="src"),json.dumps(read_result,separators=(",",":"))[:931])
        observe("answer","answer","交付完成")
        observe("state","completed","completed")
    order = dict(version=1, number=args.ticket, project=pid, requester=main, responder=sid,title="修复编译",acceptance="交付可核对的回执",
                 workflow=dict(mode="standard", stage="work", specRevision=0, verificationOnly=False),
                 events=[dict(action=a, actor=who, operation="op-"+a, note=a, paths=[], snapshot="",received=True,
                              createdMs=ms) for a,who,ms in [("create",main,1000),("accept",sid,2000),
                                                           ("deliver",sid,11000),("sign",main,60000)]])
    return old,order

old, order = load_archive() if args.source else example()
sid, thread, turn = (old[k] for k in ("session","thread","turn"))
project = order["project"]
workspace = run / "project"
workspace.mkdir()
write(profile/"projects.json", dict(version=1,activeProject=project,projects=[dict(id=project,name="GoEngine-Services" if args.source else "ReplayLab",path=workspace.as_posix())]))
write(profile/"sessions.json", dict(version=1,selected={},sessions=[dict(id=sid,projectId=project,name="GFoundation",threadId="",
      parentSessionId=order["requester"],responsibility="开发 GFoundation",relativeDirectory=".",relativeDirectories=["."])]))
write(profile/"collaborations"/f"{args.ticket}.json",order)
write(run/"trace-input.json", dict(old, source="offline"))
plugins = temporary_plugins(run) / "Logic"
shutil.copytree(args.agent.parent/"Logic",plugins,ignore=shutil.ignore_patterns("*.pdb","CodexAdapterModule.*"))
shutil.copy2(args.adapter,plugins/"Module")
shutil.copy2(args.driver,plugins/"View")
env=dict(os.environ,AGENTAPP_DATA_DIR=str(profile),REPLAY_PROJECT=project,REPLAY_SESSION=sid,REPLAY_THREAD=thread,
         REPLAY_TURN=turn,REPLAY_TICKET=str(args.ticket),REPLAY_EVIDENCE=str(run),
         REPLAY_PAYMENT=str(int(args.payment)),
         REPLAY_REFERENCE="" if args.source else str(args.ticket+1))
if args.rea_preview:
    from ReaInspection import configure_runtime, sample
    configure_runtime(run, env, args.rea_preview == "Runtime")
    if args.rea_preview == "Runtime" and os.name == "nt" and not env.get("QT_QPA_FONTDIR") and env.get("SYSTEMROOT"):
        env["QT_QPA_FONTDIR"] = str(Path(env["SYSTEMROOT"]) / "Fonts")
    env["AGENT_REA_PREVIEW"] = args.rea_preview
    env["AGENTAPP_TOOL_TRACE"] = "1"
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
    # Stream the preview and worker stages to CTest even if the host times out.
    log = run / f"host-{attempt}.log"
    errors = run / f"host-{attempt}.err"
    with log.open("wb") as output, errors.open("wb") as diagnostics:
        try:
            result=subprocess.run([str(args.agent),"--plugin-dir="+str(plugins.parent)],env=env,stdout=output,
                                  stderr=diagnostics,timeout=65)
        finally:
            captured = log.read_bytes()
            print(captured.decode("utf-8",errors="replace"),errors.read_text(encoding="utf-8",errors="replace"),flush=True)
    marker = b"Verified local REA preview" if args.rea_preview else b"Verified native replay"
    if result.returncode or marker not in captured:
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
        assert not list((profile/"agent-history").glob("*"))
        assert [event["action"] for event in read(profile/"collaborations"/f"{args.ticket}.json")["events"]] == [
            event["action"] for event in order["events"]]
        assert (workspace / "sample data.bin").read_bytes() == sample()
        if args.rea_preview == "Runtime":
            assert (workspace / "Calculator.dll").read_bytes() == managed_sample()
            assert (workspace / "CalculatorV2.dll").read_bytes() == managed_sample().replace(b"LongAnswer", b"NextAnswer")
        continue
    if not args.source and not args.payment:
        assert not list((profile/"agent-history").glob("*"))
        history = read(run/"trace-input.json")
        ledger = read(profile/"collaborations"/f"{args.ticket}.json")
        delivered, = [e for e in ledger["events"] if e["action"] == "deliver"]
        assert history["session"] == delivered["actor"]
        assert [(e["item"], e["ticket"], e["outcome"]) for e in history["events"] if e["action"] == "deliver"] == [
            ("2", ledger["number"], ""), ("2", ledger["number"], "error"),
            ("3", ledger["number"], ""), ("3", ledger["number"], "delivered")]
