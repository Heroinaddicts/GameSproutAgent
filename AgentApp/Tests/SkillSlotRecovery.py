"""An invalid queued skill must not replace the current direct assignment."""
import json
import os
from pathlib import Path
import subprocess

import SessionTaskFixture as tasks


def read(path):
    return json.loads(path.read_bytes())


def actor(index):
    owner, = [s for s in index["sessions"] if s["projectId"]=="p"]
    return owner


def before_start(root, params, submission):
    """Called by the local protocol peer before acknowledging a native start."""
    phase=os.environ["AGENT_ACCEPTANCE_PHASE"]
    assert phase in ("seed","resume","retry"), phase
    profile=root/"profile"
    snapshot=(profile/"sessions.json").read_bytes()
    session=actor(json.loads(snapshot))
    assert set(session["pendingTasks"])==set(session["pendingWork"])=={submission}
    prepared=session["pendingWork"][submission]
    assert prepared["submission"]==submission and prepared["workflow"]["verificationOnly"]
    assert prepared["actor"]==session["id"] and prepared["thread"]==params["threadId"]
    if phase=="retry":
        slot,=(profile/"session-work").glob("*.json")
        assert not list((slot.parent/"history").glob("*.json"))
        (root/"prior-work.json").write_bytes(slot.read_bytes())
        selected=os.environ["AGENT_REMOVE_GUIDE"]=="literal"
        text,*skills=params["input"]
        assert text["text"]=="只运行本项目的单元测试，详见 README.md $guide "
        assert len(skills)==int(selected),skills
        if selected:
            assert skills[0]["name"]=="guide" and Path(skills[0]["path"])==root/"p/old/SKILL.md"
        draft,=session["drafts"]
        assert draft["submissionId"]==submission and len(draft["skills"])==int(selected)
        assert draft["skillSpans"]==([dict(start=text["text"].index("$"),text="$guide")] if selected else [])
    (root/(phase+"-pending.json")).write_bytes(snapshot)


def check(agent, plugins, root, env, diagnostic):
    profile=root/"profile"
    index=profile/"sessions.json"
    work_dir=profile/"session-work"

    def launch(phase, count):
        settings=dict(env,AGENT_ACCEPTANCE_PHASE=phase)
        if phase=="refuse":
            settings["AGENT_SKILL_MUTATION"]="disable"
        run=subprocess.run([agent,"--plugin-dir="+str(plugins)],cwd=root,env=settings,
                           stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        assert run.returncode==0 and b"Verified managed skill slot" in run.stdout, (
            phase,run.returncode,run.stdout[-2200:].decode(errors="replace"),diagnostic())
        wire=[json.loads(line) for line in (root/"peer-queue.jsonl").read_bytes().splitlines()]
        started=[e["id"] for e in wire if e["method"]=="thread/queue/start"]
        assert len(started)==len(set(started))==count,(phase,wire)
        slot,=work_dir.glob("*.json")
        active=read(slot)
        history=read(root/(active["thread"]+".json"))
        assert started==[row["clientTurnId"] for row in history]
        assert read(root/"peer-queue.json")=={}
        owner=actor(read(index))
        assert not owner.get("pendingTasks") and not owner.get("pendingWork")
        assert not (profile/"budget/provider-usage.jsonl").exists()
        return owner,active,history

    owner,first,history=launch("seed",1)
    initial=tasks.bindings(profile,owner)
    assert first["turnId"]==history[0]["id"] and set(initial)=={first["turnId"]}
    owner,after,_=launch("refuse",1)
    assert after==first and tasks.bindings(profile,owner)==initial
    assert not list((work_dir/"history").glob("*.json"))
    draft,=owner["drafts"]
    assert draft["submissionId"]=="" and draft["text"].count("$guide")==2
    assert draft["skillSpans"]==[dict(start=draft["text"].rindex("$"),text="$guide")]
    trace=[json.loads(line) for line in (root/"peer-queue.jsonl").read_bytes().splitlines()]
    added=[r["id"] for r in trace if r["method"]=="thread/queue/add"]
    removed=[r["id"] for r in trace if r["method"]=="thread/queue/delete"]
    assert len(added)==2 and removed==added[1:] and added[0]!=added[1]
    owner,resumed,history=launch("resume",2)
    assert owner["drafts"]==[draft] and resumed["continuationTurns"]==[history[-1]["id"]]
    assert {k:first[k] for k in ("id","number","thread","turnId","userRequest")}=={
        k:resumed[k] for k in ("id","number","thread","turnId","userRequest")}
    assert resumed["workflow"]["specRevision"]==first["workflow"]["specRevision"]
    claims=tasks.bindings(profile,owner)
    assert len(claims)==2 and set(claims.values())==set(initial.values())
    owner,retried,history=launch("retry",3)
    turn=history[-1]["id"]
    assert retried["turnId"]==turn and retried["number"]!=first["number"] and not owner.get("drafts")
    task=tasks.bindings(profile,owner)[turn]
    pending=root/"retry-pending.json"
    snapshot=actor(read(pending))
    assert snapshot["drafts"][0]["id"]==draft["id"]
    assert snapshot["pendingTasks"]=={history[-1]["clientTurnId"]:task}
    # Restore the persisted pre-ack claim with a committed native turn. Keep
    # the work file already bound to that turn to exercise idempotent recovery.
    index.write_bytes(pending.read_bytes())
    path=tasks.directory(profile,owner)/(tasks.key(turn)+".json")
    path.unlink()
    path.mkdir()
    (root/"blocked-claim").write_text(str(path),encoding="utf-8")
    owner,confirmed,restored=launch("reconcile",3)
    assert not owner.get("drafts") and restored==history and confirmed==retried
    assert tasks.bindings(profile,owner)=={**claims,turn:task}
    archived,=(work_dir/"history").glob("*.json")
    assert read(archived)==resumed==read(root/"prior-work.json")
    # One step earlier the persisted queue entry belongs to B, but A is still
    # current. Fail saving the root after the immutable task claim has landed.
    # Reopen in-process and once more cold, without any new start.
    index.write_bytes(pending.read_bytes())
    path.unlink()
    archived.unlink()
    slot,=work_dir.glob("*.json")
    slot.write_bytes((root/"prior-work.json").read_bytes())
    owner,bound,restored=launch("reconcile-index",3)
    assert not owner.get("drafts") and restored==history
    assert not (root/"sessions.held").exists() and (root/"blocked-index").is_file()
    assert tasks.bindings(profile,owner)=={**claims,turn:task}
    assert bound["completed"] is False and bound["turnId"]==turn
    assert all(bound[key]==retried[key] for key in ("number","actor","thread","userRequest","project","id"))
    assert bound["workflow"]==snapshot["pendingWork"][history[-1]["clientTurnId"]]["workflow"]
    assert read(archived)==resumed and list((work_dir/"history").glob("*.json"))==[archived]
    owner,cold,restored=launch("recheck",3)
    assert not owner.get("drafts") and restored==history and cold==bound
    assert tasks.bindings(profile,owner)=={**claims,turn:task} and read(archived)==resumed
    print("Recovered managed slot, unchanged prior task, selected span and one retry",turn,flush=True)
