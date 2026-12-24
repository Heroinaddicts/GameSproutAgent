"""Real desktop performance replay. CTest uses the short functional test.

For a paired Windows run use --build OLD --candidate NEW --scratch DIR
--report NEW_DIR --case standard --repeat 3. Build paths contain bin/Release.
Both hosts use the same peer and plans. No existing application is contacted.
"""
import argparse
import hashlib
import json
import math
from pathlib import Path
from statistics import median
import sys
import tempfile
import time

from DesktopFixture import run, test_host


def workload(case):
    plan = dict(messages=96, threads=12, switches=2, parallel=10, steps=32,
                text=32768, tool=32768, intervalMs=10, timeout=85)
    if case == "standard":
        plan.update(messages=300, threads=100, switches=6, steps=128, text=131072, tool=131072, timeout=180)
    elif case == "messages":
        plan.update(messages=10000, switches=0, timeout=300)
    elif case == "switches":
        plan.update(threads=100, switches=500, timeout=480)
    elif case.startswith("threads"):
        plan.update(threads=int(case[7:]), timeout=240)
    elif case.startswith("background"):
        plan.update(threads=100, parallel=int(case[10:]), steps=120, timeout=240)
    elif case.startswith(("text", "tool")):
        plan.update(parallel=0, steps=16, switches=0, timeout=300)
        plan[case[:4]] = int(case[4:])*1024*1024
    elif case in ("stream30", "soak120"):
        seconds = 1800 if case == "stream30" else 7200
        plan.update(steps=seconds+1, text=128*(seconds+1), tool=128*(seconds+1),
                    intervalMs=1000, timeout=seconds+240)
    else:
        assert case == "quick"
    return plan


def expected(plan, complete):
    # Build the expected source as independent byte streams, including the
    # terminal correction of two non-tail rows. No peer-produced hash is trusted.
    def summary(*parts):
        h = hashlib.sha256()
        for part in parts:
            h.update(part.encode())
        return h

    answer = summary()
    for line in range(plan["text"]//128):
        answer.update(("A%09d " % line).encode() + b"a"*116 + b"\n")
    answer.update(b"END-OF-STREAM")
    status = "completed" if complete else "inProgress"
    hashes = [summary("commandExecution · ", status, "\nprint fixture ", str(i)) for i in (0, 1)]
    counts = [0, 0]
    lines = plan["tool"]//128
    for line in range(lines):
        index = (((line+1)*plan["steps"]-1)//lines)%2
        if complete and not counts[index]:
            hashes[index].update(b"\n")
        hashes[index].update(("B%09d " % line).encode() + b"b"*116 + b"\n")
        counts[index] += 1
    if complete:
        for i in (0, 1):
            hashes[i].update(f"verified-{i}".encode())
    return [h.hexdigest() for h in (summary("开始测试"), *hashes, answer)]


def quantiles(values):
    values = sorted(values)
    assert values
    return dict(n=len(values), p50=round(median(values), 1),
                p95=values[math.ceil(.95*len(values))-1], p99=values[math.ceil(.99*len(values))-1], max=values[-1])


def validate(root, plan):
    def records(name):
        return [json.loads(line) for line in (root/name).read_bytes().splitlines()]
    events = records("metrics.jsonl")
    peer = records("peer.jsonl")
    stages = {e["event"]: e for e in events}
    single = [e["event"] for e in events if e["event"] not in ("switch","sample","key")]
    assert single == ["launch","open","loaded","more","history","send","preview",
                      "preview-verified","completed","verified","done"], single
    assert [e["stage"] for e in peer] == ["stream","deltas","complete"]
    state = peer[-1]
    calls = state["calls"]
    assert calls["thread/queue/add"] == 1 and "turn/start" not in calls
    assert state["sequence"] == ["t"+str(i%2) for i in range(plan["switches"]+1)]
    assert calls["thread/turns/list"] >= 1 and calls["thread/items/list"] >= math.ceil(plan["messages"]/100)
    assert state["events"]["item/started"] == 3 and state["events"]["item/completed"] == 4
    assert state["events"]["turn/completed"] == state["events"]["turn/started"] == plan["parallel"]+1
    assert state["events"]["item/agentMessage/delta"] == plan["steps"]*(1+plan["parallel"])+1
    assert state["events"]["item/commandExecution/outputDelta"] == plan["steps"]
    for final, stage in enumerate(("preview-verified", "verified")):
        actual = stages[stage]["rowHashes"]
        assert actual == expected(plan, bool(final)), (stage, actual, expected(plan, bool(final)))
    assert stages["preview-verified"]["selection"] == stages["verified"]["selection"]
    assert state["textDigest"] == stages["verified"]["rowHashes"][-1]
    assert stages["preview-verified"]["plainHash"] != stages["verified"]["plainHash"]
    assert stages["done"]["paints"] > 0
    def span(start, end):
        return round((stages[end]["atUs"]-stages[start]["atUs"])/1000, 2)
    # Exclude any key spanning a verification/forced-grab interval. This is
    # event-loop delivery and key dispatch, not FPS or IME composition latency.
    samples = [e for e in events if e["event"]=="key" and any(
        stages[start]["atUs"] <= e["atUs"] <= e["atUs"]+e["lagUs"]+e["dispatchUs"] <= stages[end]["atUs"]
        for start,end in (("open","preview"),("preview-verified","completed")))]
    switches = [e for e in events if e["event"]=="switch"]
    assert len(switches)==plan["switches"] and all(e["owner"]=="t"+str((i+1)%2) for i,e in enumerate(switches))
    assert stages["completed"]["width"]==1506 and stages["completed"]["height"]==952
    return dict(font=stages["launch"]["font"], qt=stages["launch"]["qt"],
                preview=stages["preview-verified"]["plainHash"], final=stages["verified"]["plainHash"],
                calls=calls, notifications=stages["completed"]["notifications"], wire=state["events"],
                loopUs=quantiles([e["lagUs"] for e in samples]),
                dispatchUs=quantiles([e["dispatchUs"] for e in samples]),
                switchUs=quantiles([e["elapsedUs"] for e in switches]) if switches else None,
                loadMs=span("open","loaded"), pageMs=span("more","history"),
                streamMs=span("send","preview"), finalMs=span("preview-verified","completed"),
                uiMs=span("open","completed")-span("preview","preview-verified"),
                paints=stages["completed"]["paints"], changes=stages["completed"]["changes"],
                grabUs=stages["verified"]["grabUs"],
                peakWorkingSetBytes=stages["completed"].get("peakWorkingSet"))


def replay(args, plan, output):
    output.mkdir()
    with tempfile.TemporaryDirectory(dir=args.scratch, prefix="qt-") as tmp:
        root = Path(tmp).resolve()
        (root/"work").mkdir()
        (root/"plan.json").write_text(json.dumps(plan, sort_keys=True), encoding="utf-8")
        start = time.monotonic()
        try:
            run(args, root, Path(__file__).with_name("PerformanceServer.py"), timeout=plan["timeout"])
            result = validate(root, plan)
        finally:
            for name in ("plan.json","metrics.jsonl","peer.jsonl","peer-error.txt"):
                if (root/name).is_file():
                    data = (root/name).read_bytes()
                    (output/name).write_bytes(data)
                    if name == "peer-error.txt":
                        print(data.decode(),file=sys.stderr)
        result["wallSeconds"] = round(time.monotonic()-start, 3)
        (output/"summary.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
        return result


def host(build):
    return argparse.Namespace(agent=test_host(build/"bin/Release/AgentAppTestHost.exe"),
                              driver=build/"Tests/plugins/Release/PerformanceView/ZPerformanceView.dll",
                              peer=build/"Tests/Release/AgentExecutionProtocolHost.exe")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("agent","driver","peer","build","candidate","report","scratch"):
        parser.add_argument("--"+arg, type=Path, required=arg=="scratch")
    cases = ["quick","standard","messages","switches","stream30","soak120"]
    cases += [k+str(n) for k,levels in (("text",[1,10,50]),("tool",[1,10,50]),
              ("threads",[100,500,1000]),("background",[10,30,50])) for n in levels]
    parser.add_argument("--case", choices=cases, default="quick")
    parser.add_argument("--repeat", type=int, default=1)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    if args.repeat<1 or args.candidate and not args.build:
        parser.error("Specify a positive repeat count and a baseline for paired runs")
    hosts = {"base":host(args.build) if args.build else args}
    if args.candidate:
        hosts["candidate"] = host(args.candidate)
    plan = workload(args.case)
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp:
        report = args.report or Path(tmp)/"report"
        report.mkdir()
        results = {key: [] for key in hosts}
        reference = None
        for index in range(0 if args.repeat>1 else 1, args.repeat+1):
            order = list(hosts) if index%2 else list(reversed(hosts))
            for key in order:
                fixture = hosts[key]
                fixture.scratch = args.scratch
                result = replay(fixture, plan, report/f"{key}-{index}")
                print(args.case,key,index,json.dumps(result,sort_keys=True),flush=True)
                identity = {k:result[k] for k in ("font","qt","preview","final","wire")}
                if reference is None:
                    reference = identity
                assert reference == identity, (reference,identity)
                if index:
                    results[key].append(result)
        summary = {}
        for key,runs in results.items():
            summary[key] = {k:median(r[k] for r in runs) for k in
                            ("loadMs","pageMs","streamMs","finalMs","uiMs","paints","changes",
                             "grabUs","peakWorkingSetBytes") if runs[0][k] is not None}
            for metric in ("loopUs","dispatchUs","switchUs"):
                if runs[0][metric]:
                    summary[key][metric] = {n:median(r[metric][n] for r in runs) for n in ("p50","p95","p99","max")}
        (report/"medians.json").write_text(json.dumps(summary,indent=2),encoding="utf-8")


if __name__=="__main__":
    main()
