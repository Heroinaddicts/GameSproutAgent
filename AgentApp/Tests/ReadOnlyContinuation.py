"""Continue one read-only assignment in place, after transport loss and after a cold launch."""
import hashlib
import json
import os
import subprocess
import time


PROMPT = "只读（分析项目），请核对 Service/parcel.go。"


def exercise(root, thread, row, visible, policy, call, send):
    turn = row["id"]
    assert policy["type"] == "readOnly" and not policy.get("writableRoots"), policy
    assert "ticket_read_file" in visible
    assert not {"ticket_create_file", "ticket_stage_text", "ticket_apply_patch", "create_file",
                "edit_file", "export_command", "run_project_command", "delegate_tasks",
                "collaboration_request"}.intersection(visible), sorted(visible)
    path = "Service/parcel.go"
    original = call(thread, turn, "scan-"+turn, "ticket_read_file", dict(path=path))
    assert original["version"] == hashlib.sha256((root/"p"/path).read_bytes()).hexdigest()
    for name, args in (("ticket_apply_patch", dict(path=path, expected_version=original["version"],
                                                  start_line=3, end_line=3, new_text="forbidden")),
                       ("ticket_create_file", dict(path="Service/unauthorized.go",content="forbidden")),
                       ("create_file", dict(path="@output/report.md",content="forbidden"))):
        assert call(thread, turn, name+"-"+turn, name, args, expect_error=True), name
    history = root/(thread+".json")
    turns = json.loads(history.read_bytes()) if history.exists() else []
    assert turn == "explore-"+str(len(turns)+1) and len(turns)<4
    row.update(status="completed" if len(turns)==3 else "interrupted",
               completedAtMs=time.time_ns()//1_000_000)
    history.write_text(json.dumps([*turns,row]),encoding="utf-8")
    if turn=="explore-2":
        # Simulate the native peer disappearing after saving its terminal turn
        # but before it can deliver the completion notification.
        (root/"offline-disconnect").touch()
        os._exit(19)
    send(dict(method="turn/completed",params=dict(threadId=thread,turn=dict(row,items=[]))))


def check(agent, plugins, root, env, diagnostic):
    def digests():
        project = root/"p"
        return {p.relative_to(project):hashlib.sha256(p.read_bytes()).hexdigest()
                for p in project.rglob("*") if p.is_file()}

    profile, original = root/"profile", digests()
    prior = None
    for phase, count in (("warm",3),("cold",4)):
        host = subprocess.run([str(agent),f"--plugin-dir={plugins}"],cwd=root,
                              env=dict(env,AGENT_READ_ONLY_PHASE=phase),timeout=80,
                              stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        assert host.returncode==0 and b"Verified read-only continuation" in host.stdout, (
            phase,host.stdout[-2400:].decode(errors="replace"),diagnostic())
        assert digests()==original
        work_path, = (profile/"session-work").glob("*.json")
        work = json.loads(work_path.read_bytes())
        assert work["workflow"]["mode"]=="explore" and work["completed"]==(count==4), work
        assert work["userRequest"]==PROMPT and work["turnId"]=="explore-1",work
        assert work["continuationTurns"]==["explore-"+str(i) for i in range(2,count+1)],work
        session, = [s for s in json.loads((profile/"sessions.json").read_bytes())["sessions"]
                    if s["id"]==work["actor"]]
        thread = session["threadId"]
        assert thread==work["thread"]
        turns = json.loads((root/(thread+".json")).read_bytes())
        assert len(turns)==count
        assert [t["items"][0]["content"][0]["text"] for t in turns]==[PROMPT]+["继续"]*(count-1)
        ids = [t["clientTurnId"] for t in turns]
        assert all(ids) and len(set(ids))==count
        starts = [r for r in map(json.loads,(root/"peer-queue.jsonl").read_bytes().splitlines())
                  if r["method"]=="thread/queue/start"]
        assert [r["id"] for r in starts]==ids
        assert (root/"restored-explore-2").exists()
        assert set(session["turnTasks"])=={t["id"] for t in turns}
        assert len(set(session["turnTasks"].values()))==1
        if prior:
            assert (thread,work["number"],turns[:3])==prior and (root/"restored-explore-3").exists()
        prior = thread,work["number"],turns
        print(f"Read-only {phase}: {count} authorized reads, {3*count} rejected writes, unchanged digests",flush=True)


def check_intent(root, thread, turn, label, visible, call):
    from NativeToolsFixture import host_state

    registry = host_state(root/"profile", "budget/sessions.json")
    facts, = [a["pinnedContext"] for a in registry["agents"].values() if a.get("thread")==thread]
    names = set(visible)
    if label=="1":
        assert facts.get("session_work") and "ticket_apply_patch" in names, sorted(names)
        original = call(thread,turn,"read-edit","ticket_read_file",dict(path="main.cpp"))
        result = call(thread,turn,"perform-edit","ticket_apply_patch",dict(path="main.cpp",start_line=1,
                      end_line=1,new_text="int answer = 2;\n",expected_version=original["version"]))
        assert result["ok"] and (root/"p/main.cpp").read_bytes()==b"int answer = 2;\n",result
        return
    assert not names.intersection({"ticket_apply_patch","ticket_stage_text","ticket_create_file","edit_file",
                                   "run_project_command","delegate_tasks"}), (label,sorted(names))
    source = (root/"p/main.cpp").read_bytes()
    call(thread,turn,"deny-patch-"+label,"ticket_apply_patch",dict(path="main.cpp",start_line=1,end_line=1,
         expected_version=hashlib.sha256(source).hexdigest(),new_text="int answer = 3;\n"),expect_error=True)
    assert (root/"p/main.cpp").read_bytes()==source
    if label in ("5","6","7"):
        filename = {"5":"result.md","6":"second.md","7":"third.md"}[label]
        path = "@output/"+filename
        assert facts.get("output_filename")==filename and facts["output_writable"] and "create_file" in names, (label,sorted(names))
        call(thread,turn,"deny-export-"+label,"create_file",dict(path="@output/wrong.md",content="wrong"),expect_error=True)
        published = call(thread,turn,"write-export-"+label,"create_file",dict(path=path,content="Verified\n"))
        assert published["ok"] and published["path"]==path,published
        return
    assert not names.intersection({"create_file","export_command"}) and not facts.get("output_writable"), (label,sorted(names))
    assert facts["sandbox"]=="read-only"
    call(thread,turn,"deny-write-"+label,"create_file",dict(path="forbidden.txt",content="denied"),expect_error=True)
    call(thread,turn,"deny-publish-"+label,"create_file",dict(path="@output/wrong.md",content="denied"),expect_error=True)
    if label=="2":
        reader = "ticket_read_file" if facts.get("session_work") else "read_file"
        assert reader in names and "ticket_build" not in names, sorted(names)
        entry = call(thread,turn,"check-log",reader,dict(path="diagnostic.txt"))
        assert entry["lines"][0]["text"]=="reason: expected two",entry
    elif label=="3":
        assert not facts.get("session_work") and "ticket_build" not in names
    else:
        assert label=="4" and facts["verificationOnly"] and "ticket_build" in names, sorted(names)
