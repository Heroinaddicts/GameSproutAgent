"""Deterministic offline App Server peer. All command items below are inert data."""
import hashlib
import json
import os
from pathlib import Path
import sys
import time
import traceback

from DesktopFixture import handle_project, project_id

ROOT = Path(os.environ["AGENT_FIXTURE_ROOT"])
PROJECT = ROOT / "work"
PLAN = json.loads((ROOT / "plan.json").read_bytes())
MAIN = "t0"
LIVE = "live"
COUNTS = {}
EVENTS = {}
RESUMED = []
START = time.monotonic()


def emit(**message):
    if "method" in message:
        name = message["method"]
        EVENTS[name] = EVENTS.get(name, 0) + 1
    sys.stdout.buffer.write(json.dumps(message, ensure_ascii=False, separators=(",", ":")).encode() + b"\n")
    sys.stdout.buffer.flush()


def checkpoint(name, **extra):
    with (ROOT / "peer.jsonl").open("a", encoding="utf-8") as out:
        print(json.dumps(dict(stage=name, time=time.monotonic()-START, calls=COUNTS, events=EVENTS,
                              visits=len(RESUMED), **extra)), file=out)


def notice(method, owner, **fields):
    emit(method=method, params=dict(threadId=owner, **fields))


def turn(key, status="completed"):
    return dict(id=key, status=status, items=[], itemsView="notLoaded", error=None)


def thread(key, provider):
    return dict(id=key, name="会话 " + key, cwd=str(PROJECT), source="vscode", ephemeral=False,
                projectId=project_id(ROOT, PROJECT), modelProvider=provider, parentThreadId=None,
                forkedFromId=None, canAcceptDirectInput=True, turns=[],
                status=dict(type="idle" if key in RESUMED else "notLoaded"))


def page(rows, params):
    start = int(params.get("cursor") or 0)
    end = start + params["limit"]
    assert 0 <= start <= len(rows) and end > start
    return dict(data=rows[start:end], nextCursor=str(end) if end < len(rows) else None)


def history(owner, cursor):
    if owner != MAIN:
        assert not cursor
        return dict(data=[turn(owner + "-only")], nextCursor=None)
    assert cursor in (None, "older")
    return dict(data=[turn("older" if cursor else "recent")], nextCursor=None if cursor else "older")


def item_page(params):
    owner, key = params["threadId"], params["turnId"]
    assert params["sortDirection"] == "asc"
    count = PLAN["messages"]
    if owner == MAIN:
        assert key in ("older", "recent")
        start, stop = (0, count//2) if key == "older" else (count//2, count)
    else:
        assert key == owner + "-only"
        start, stop = 0, 1
    result = page(range(start, stop), params)
    def row(i):
        text = f"历史 {owner} record {i:05d} / stable text"
        item = dict(type="userMessage", id="m"+str(i), content=[dict(type="text", text=text)])
        return dict(turnId=key, item=item, completedAtMs=i+1, outputDeferred=False)
    result["data"] = [row(i) for i in result["data"]]
    return result


def chunks(size, steps, letter):
    # Exact ASCII byte count. Each fixed-width line identifies its source and offset.
    assert size % 128 == 0
    lines = size//128
    for step in range(steps):
        yield "".join(f"{letter}{i:09d} " + (letter.lower()*116) + "\n"
                      for i in range(step*lines//steps, (step+1)*lines//steps))


def streaming(rpc, params):
    assert params["threadId"] == MAIN and COUNTS["thread/queue/add"] == 1
    assert params["input"][0]["text"] == "开始测试" and len(params["input"]) == 1
    uid = params["clientUserMessageId"]
    entry = dict(id="queued", input=params["input"], clientUserMessageId=uid)
    emit(id=rpc, result=dict(queuedSubmission=entry))
    notice("turn/started", MAIN, turn=dict(turn(LIVE, "inProgress"), clientTurnId=entry["id"]))

    def item(event, **data):
        notice("item/"+event, MAIN, turnId=LIVE, item=data)

    def command(index, status, body):
        return dict(type="commandExecution", id="tool"+str(index), command="print fixture "+str(index),
                    status=status, aggregatedOutput=body)

    item("completed", id="prompt", type="userMessage", content=params["input"], clientId=uid)
    for n in (0, 1):
        item("started", **command(n, "inProgress", ""))
    item("started", id="answer", type="agentMessage", text="")
    owners = ["t"+str(i) for i in range(1, PLAN["parallel"]+1)]
    for owner in owners:
        notice("turn/started", owner, turn=turn(LIVE+"-"+owner, "inProgress"))
    checkpoint("stream")
    steps = PLAN["steps"]
    answer, tools = [], [[], []]
    started = time.monotonic()
    for n, (part, output) in enumerate(zip(chunks(PLAN["text"], steps, "A"),
                                          chunks(PLAN["tool"], steps, "B"), strict=True)):
        delay = started + n*PLAN["intervalMs"]/1000 - time.monotonic()
        if delay > 0:
            time.sleep(delay)
        index = n % 2
        if output:
            tools[index].append(output)
            notice("item/commandExecution/outputDelta", MAIN, turnId=LIVE, itemId="tool"+str(index),
                   delta=output)
        for owner in owners:
            notice("item/agentMessage/delta", owner, turnId=LIVE+"-"+owner, itemId="bg", delta=f"{n} ")
        if part:
            answer.append(part)
            notice("item/agentMessage/delta", MAIN, turnId=LIVE, itemId="answer", delta=part)
    tail = "END-OF-STREAM"
    answer.append(tail)
    notice("item/agentMessage/delta", MAIN, turnId=LIVE, itemId="answer", delta=tail)
    checkpoint("deltas")
    deadline = time.monotonic()+PLAN["timeout"]
    while not (ROOT/"stream-checked").is_file():
        if time.monotonic() > deadline:
            raise AssertionError("No rendered stream checkpoint")
        time.sleep(.01)
    for owner in owners:
        notice("turn/completed", owner, turn=turn(LIVE+"-"+owner))
    # The terminal result corrects the earlier row while the final row stays visible.
    for n in (1, 0):
        item("completed", **command(n, "completed", "".join(tools[n])+f"verified-{n}"))
    item("completed", type="agentMessage", id="answer", text="".join(answer))
    notice("turn/completed", MAIN, turn=turn(LIVE))
    checkpoint("complete", sequence=RESUMED, textDigest=hashlib.sha256("".join(answer).encode()).hexdigest(),
               toolDigests=[hashlib.sha256("".join(body).encode()).hexdigest() for body in tools])


def main():
    provider = None
    for raw in sys.stdin.buffer:
        req = json.loads(raw)
        kind, params = req["method"], req.get("params", {})
        COUNTS[kind] = COUNTS.get(kind, 0) + 1
        if handle_project(ROOT, req, emit) or kind == "initialized":
            continue
        rpc, owner = req["id"], params.get("threadId")
        if kind == "initialize":
            result = dict(userAgent="offline-replay")
        elif kind == "skills/list":
            result = dict(data=[dict(cwd=str(PROJECT), skills=[])])
        elif kind == "thread/list":
            if "ancestorThreadId" in params or params.get("projectId") is None:
                result = dict(data=[], nextCursor=None)
            else:
                assert params["projectId"] == project_id(ROOT, PROJECT)
                if not provider:
                    catalog = json.loads((ROOT/"peer-providers.json").read_bytes())
                    provider, = [p["id"] for p in catalog["data"] if p["canEdit"]]
                result = page(range(PLAN["threads"]), params)
                result["data"] = [thread("t"+str(i), provider) for i in result["data"]]
        elif kind == "thread/read":
            result = dict(thread=thread(owner, provider))
        elif kind == "thread/resume":
            assert params["modelProvider"] == provider and params["approvalPolicy"] == "on-request"
            assert params["sandbox"] in ("workspace-write", "read-only")
            RESUMED.append(owner)
            sandbox = dict(type="readOnly", networkAccess=False)
            if params["sandbox"] == "workspace-write":
                sandbox.update(type="workspaceWrite", writableRoots=[], excludeTmpdirEnvVar=False,
                               excludeSlashTmp=False)
            result = dict(thread=thread(owner, provider), model=params["model"], modelProvider=provider,
                          approvalsReviewer="user", approvalPolicy=params["approvalPolicy"],
                          sandbox=sandbox, cwd=str(PROJECT))
            if "initialTurnsPage" in params:
                assert params["excludeTurns"] and params["initialTurnsPage"]["itemsView"] == "notLoaded"
                result["initialTurnsPage"] = history(owner, None)
        elif kind == "thread/turns/list":
            result = history(owner, params.get("cursor"))
        elif kind == "thread/items/list":
            result = item_page(params)
        elif kind == "thread/queue/add":
            streaming(rpc, params)
            continue
        else:
            raise AssertionError(kind)
        emit(id=rpc, result=result)


if __name__ == "__main__":
    try:
        main()
    except Exception:
        (ROOT / "peer-error.txt").write_text(traceback.format_exc(), encoding="utf-8")
        raise
