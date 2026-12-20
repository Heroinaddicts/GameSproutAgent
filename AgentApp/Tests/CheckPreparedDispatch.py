"""A failed preflight must release only the dispatch reservations it still owns."""
import json
import os
from pathlib import Path
import shutil
import sys
import time
import uuid

from CheckQueuedDispatchRecovery import drive, events, jobs, read, seed, server, submitted_event, write
from NativeToolsFixture import actor_for
from TestPluginFixture import temporary_plugins


def serve(root, label):
    waiting = None
    deadline = time.monotonic()+30

    def interleave(req, send):
        nonlocal waiting
        if not label.endswith("-blocked"):
            return req
        if req.get("method")=="thread/start" and actor_for(root/"profile",req["params"])=="worker2":
            assert waiting is None
            waiting = req
        elif req["id"]!="wait-for-save":
            return req
        if (root/(label+"-storage-failed")).exists():
            assert waiting and (root/(label+"-injected")).exists()
            (root/"second-resumed").touch()
            request, waiting = waiting, None
            return request
        assert time.monotonic()<deadline, "Dispatch failure was never observed"
        # Drain earlier protocol traffic, including the first worker's start.
        time.sleep(.01)
        send(dict(id="wait-for-save",method="fixture/barrier",params={}))
        return None

    server(root,interleave=interleave)


def check(agent, host, plugins, root, label):
    seed(root)
    profile = root/"profile"
    component = root/"project/component"
    component.mkdir()
    sessions = read(profile/"sessions.json")
    worker, = [row for row in sessions["sessions"] if row["id"]=="worker1"]
    worker["relativeDirectories"]=["component"]
    write(profile/"sessions.json",sessions)
    if label.startswith("publish"):
        projects = read(profile/"projects.json")
        projects["projects"][0]["outputDirectory"]=component.as_posix()
        write(profile/"projects.json",projects)
        path = profile/"collaborations/1.json"
        ticket = read(path)
        ticket.update(title="生成清单报告",acceptance="仅在项目内的默认输出目录生成并交付非空报告。")
        write(path,ticket)
    print(f"{label} fixture {root}",flush=True)
    try:
        drive(agent,host,root,label,"injected","done",script=__file__,plugins=plugins)
    finally:
        print("Dispatch barriers", sorted(p.name for p in root.glob(label+"-*")),flush=True)
    records = events(root)
    opened = [t for method,t in records if method=="thread/start"]
    assert len(opened)==2 and sorted(t.split("-")[0] for t in opened)==["worker1","worker2"],records
    turns = [t for method,t in records if method=="turn/start"]
    if label.endswith("-blocked"):
        assert not turns and (root/"second-resumed").exists() and (root/(label+"-pending")).exists(), records
        assert (profile/"collaboration-dispatch.json").read_bytes()==(root/"before.json").read_bytes()
        assert not read(profile/"project-execution.json")["submitted"]
        print("Unsent workers released, pending request preserved, independent admission exactly once",flush=True)
    else:
        second, = turns
        assert second.startswith("worker2-")
        state = jobs(root)
        assert state[1]["awaitingAdmission"] and state[1]["phase"]=="blocked" and not state[1]["turn"]
        if label=="publish":
            assert state[1]["blockerCode"]=="delivery_scope_unavailable"
        turn, item = submitted_event(root,second)
        assert state[2]["phase"]=="running" and state[2]["turn"]==turn
        assert json.loads(item["output"])["number"]==2


if __name__=="__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        serve(Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"]),os.environ["AGENT_QUEUE_FIXTURE_PASS"])
    else:
        agent,host,driver,scratch = (Path(p).resolve() for p in sys.argv[1:5])
        folder = scratch/uuid.uuid4().hex[:12]
        plugins = temporary_plugins(folder)
        shutil.copytree(agent.parent/"Logic/Module",plugins/"Logic/Module",ignore=shutil.ignore_patterns("*.pdb","*.lib"))
        (plugins/"Logic/View").mkdir()
        shutil.copy2(driver,plugins/"Logic/View")
        for case in ("ordinary","publish","ordinary-blocked","publish-blocked"):
            check(agent,host,plugins,folder/case,case)
