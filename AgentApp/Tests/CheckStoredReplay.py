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
parser.add_argument("--ticket", type=int, default=2)
args = parser.parse_args()
args.scratch.mkdir(parents=True, exist_ok=True)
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
    rows = []
    def emit(kind, **payload):
        stamp = dt.datetime.fromtimestamp(len(rows)+1, dt.timezone.utc).isoformat()
        rows.append(dict(timestamp=stamp, type=kind, payload=payload))
    emit("session_meta", id=thread)
    emit("event_msg", type="task_started", turn_id=turn)
    emit("response_item", type="function_call_output", name="gamesprout_collaboration_event",
         internal_chat_message_metadata_passthrough={"turn_id": turn},
         output=json.dumps(dict(number=args.ticket, kind="execute", responder=sid, revision=2)))
    for number, name, action, failed in [(1,"collaboration_inbox","",False),(2,"collaboration_request","deliver",True),
                                         (3,"collaboration_request","deliver",False)]:
        cid = str(number)
        target = args.ticket + 1 if name == "collaboration_inbox" else args.ticket
        emit("response_item", type="function_call", call_id=cid, name=name,
             arguments=json.dumps(dict(number=target, action=action)))
        emit("event_msg", type="item_completed", turn_id=turn, item=dict(type="McpToolCall", id=cid,
             status="failed" if failed else "completed",result=dict(isError=failed)))
        output = "invalid field" if failed else json.dumps(dict(number=target, status="delivered", delivery_version=1))
        emit("response_item", type="function_call_output", call_id=cid, output=output)
    emit("response_item", type="message", role="assistant", content=[dict(type="output_text",text="交付完成")])
    emit("event_msg", type="task_complete", turn_id=turn)
    source = run / f"rollout-fixture-{thread}.jsonl"
    source.write_text("\n".join(map(json.dumps, rows)),encoding="utf-8")
    order = dict(version=1, number=args.ticket, project=pid, requester=main, responder=sid,title="修复编译",acceptance="交付可核对的回执",
                 events=[dict(action=a, actor=who, operation="op-"+a, note=a, paths=[], snapshot="",received=True,
                              createdMs=ms) for a,who,ms in [("create",main,1000),("accept",sid,2000),
                                                           ("deliver",sid,11000),("sign",main,20000)]])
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
shutil.copyfile(journal,dest/journal.name)
plugins=run/"plugins"/"Logic"
shutil.copytree(args.agent.parent/"Logic",plugins,ignore=shutil.ignore_patterns("*.pdb","CodexAdapterModule.*"))
shutil.copy2(args.adapter,plugins/"Module")
shutil.copy2(args.driver,plugins/"View")
env=dict(os.environ,AGENTAPP_DATA_DIR=str(profile),REPLAY_PROJECT=project,REPLAY_SESSION=sid,REPLAY_THREAD=thread,
         REPLAY_TURN=turn,REPLAY_TICKET=str(args.ticket),REPLAY_EVIDENCE=str(run),
         REPLAY_REFERENCE="" if args.source else str(args.ticket+1))
print(run,flush=True)
for attempt in range(2):
    result=subprocess.run([str(args.agent),"--plugin-dir="+str(plugins.parent)],env=env,capture_output=True,timeout=65)
    print((result.stdout+result.stderr).decode("utf-8",errors="replace"),flush=True)
    if result.returncode or b"Verified native replay" not in result.stdout:
        raise SystemExit(1)
