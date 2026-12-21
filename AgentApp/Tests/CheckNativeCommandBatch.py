"""One packaged native turn. Hold two commands across a rejected batch, then drain both."""
import argparse
from contextlib import nullcontext
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import subprocess
import threading
import time

from CheckNativeOutputBatch import Peer, answer, call, check_usage
from CheckNativeWindowsCommand import (assert_private_home, cleaned, encode, inspect_menu,
                                       prepare_driver, receipt_text, scratch_path, setup)
from SessionTaskFixture import temporary_directory


class BatchPeer(Peer):
    def do_POST(self):
        print(f"batch +{time.monotonic()-self.server.started:.3f}s "
              f"#{len(self.server.calls)+1} {self.path}", flush=True)
        super().do_POST()


def launch(label, wait=False):
    script = r"""
$ErrorActionPreference='Stop'
$s=$env:AGENTAPP_SCRATCH
if (!$s -or $env:TEMP -ne $s -or $env:TMP -ne $s -or $env:TMPDIR -ne $s) { throw 'scratch' }
[IO.File]::AppendAllText((Join-Path $PWD.Path 'started-KEY'),'1')
[IO.File]::WriteAllText((Join-Path $s 'owned'),'KEY')
[IO.File]::WriteAllText((Join-Path $PWD.Path 'path-KEY.new'),$s)
[IO.File]::Move((Join-Path $PWD.Path 'path-KEY.new'),(Join-Path $PWD.Path 'path-KEY'))
"""
    if wait:
        script += r"""
while (!(Test-Path -LiteralPath .\finish)) {
    Start-Sleep -Milliseconds 20
}
"""
    script += r"""
if ([IO.File]::ReadAllText((Join-Path $s 'owned')) -ne 'KEY') { throw 'scratch conflict' }
Write-Output 'tail-KEY'
"""
    return call("exec_command", label, cmd=script.replace("KEY", label) + ("exit 17" if label=="a" else "exit 0"),
                yield_time_ms=100 if wait else 10000)


def running(request, label):
    output = receipt_text(request, "call_" + label)
    match = re.search(r"Process running with session ID (\d+)", output)
    assert match, output
    return int(match[1])


def run(agent, driver, root, peer, output):
    program, env = prepare_driver(agent,driver,agent.parent/"codex-runtime/codex.exe",root)
    project, profile, actor = setup(root,peer,retry_limit=1)
    projects = profile/"projects.json"
    registry = json.loads(projects.read_bytes())
    registry["projects"][0]["outputDirectory"] = output.as_posix()
    projects.write_bytes(encode(registry))
    output.mkdir()
    (output/"keep.txt").write_bytes(b"user")
    prompt = "请告诉我这个项目的运行环境和可用工具。"
    ids = {}
    seen = []

    def poll(label, key):
        return call("write_stdin",key,session_id=ids[label],chars="",yield_time_ms=100)

    def start_second(request):
        ids["a"] = running(request,"a")
        return [launch("b",True)]

    def rejected(request):
        ids["b"] = running(request,"b")
        assert ids["a"] != ids["b"]
        seen.extend(i for i in request["input"] if i.get("call_id"))
        return [launch("rejected"),poll("a","unreleased")]

    def corrected(request):
        assert [i for i in request["input"] if i.get("call_id")] == seen
        assert request["parallel_tool_calls"] is False
        assert not (project/"started-rejected").exists()
        # The one-use correction admits only one action. Keep both processes
        # behind the barrier until the kernel returns this poll's receipt.
        return [poll("a","pending")]

    def drain(request):
        assert running(request,"pending") == ids["a"]
        assert not (project/"started-rejected").exists()
        # A running native ID can precede the first instruction in PowerShell.
        deadline = time.monotonic()+5
        while not all((project/("path-"+k)).exists() for k in ids):
            assert time.monotonic() < deadline, "Both commands must reach the barrier"
            time.sleep(.01)
        active = {k:scratch_path(project,output,"path-"+k) for k in ids}
        assert len(set(active.values())) == 2
        for k,path in active.items():
            assert (path/"owned").read_text() == k and path.with_suffix(".lease").is_file()
        print(f"batch +{time.monotonic()-peer.started:.3f}s release both commands", flush=True)
        (project/"finish").touch(exist_ok=False)
        return [poll("a","tail_a"),poll("b","tail_b")]

    peer.stage, peer.calls, peer.forwarded_correction = "batch", [], False
    peer.plan = [[launch("one")],[launch("two")],[launch("a",True)],start_second,
                 rejected,corrected,drain,answer("done",prompt)]
    peer.started = time.monotonic()
    try:
        result = subprocess.run(program,cwd=root,env=dict(env,AGENT_BATCH_PROMPT=prompt,AGENT_BATCH_WATCH_COMMANDS="1"),
                                capture_output=True,timeout=40)
    except subprocess.TimeoutExpired as exc:
        print("host timeout", (exc.stderr or b"")[-1600:],flush=True)
        raise
    finally:
        # The host owns the process tree. Also release the fixture barrier if
        # the host itself exited abnormally before the drain step.
        if not (project/"finish").exists():
            (project/"finish").touch()
        for path in (profile/"project-commands").glob("*.json"):
            row = json.loads(path.read_bytes())
            print("receipt",row.get("call"),row.get("status"),row.get("exitCode"),
                  str(row.get("output",""))[-220:],flush=True)
    assert_private_home(env)
    log = result.stdout+result.stderr
    paths = [path for path,_ in peer.calls]
    assert result.returncode == 0 and b"Memory isolation turns finished" in log, (paths,log[-1600:])
    assert paths == ["/v1/responses/input_tokens","/v1/responses"]*8, paths
    assert not peer.plan and not peer.forwarded_correction
    check_usage(profile,[False]*5+[True,False,False])
    for _,body in peer.calls:
        assert Path(inspect_menu(body,True)["output_directory"]) == output
        assert all(key not in str(body) for key in ("call_rejected","call_unreleased","started-rejected"))
    before, retry, pending, final = [body for _,body in peer.calls[1::2]][-4:]
    assert before["tools"] == retry["tools"]
    assert any(i.get("role")=="developer" and i not in before["input"] for i in retry["input"])
    expected = ["call_"+k for k in ("one","two","a","b","pending","tail_a","tail_b")]
    for kind in ("function_call","function_call_output"):
        assert [i["call_id"] for i in pending["input"] if i.get("type")==kind] == expected[:-2]
        assert [i["call_id"] for i in final["input"] if i.get("type")==kind] == expected
    polls = [json.loads(i["arguments"]) for i in final["input"]
             if i.get("type")=="function_call" and i.get("name")=="write_stdin"]
    assert [(p["session_id"],p["chars"]) for p in polls] == [(ids[k],"") for k in ("a","a","b")]
    for k,key in (("one","one"),("two","two"),("a","tail_a"),("b","tail_b")):
        text = receipt_text(final,"call_"+key)
        assert "tail-"+k in text and f"Process exited with code {17 if k=='a' else 0}" in text, text
        assert (project/("started-"+k)).read_bytes() == b"1", "A completed command ran again"
        cleaned(scratch_path(project,output,"path-"+k))
    rows = [json.loads(p.read_bytes()) for p in (profile/"project-commands").glob("*.json")]
    assert len(rows)==4 and {r["call"] for r in rows} == {"call_one","call_two","call_a","call_b"}, rows
    assert all(r["session"]==actor and r["thread"] and r["turn"] and r["nativeFinal"] for r in rows)
    assert len({(r["thread"],r["turn"]) for r in rows})==1
    assert all((r["exitCode"],r["status"])==((17,"failed") if r["call"]=="call_a" else (0,"completed")) for r in rows)
    assert not (project/"started-rejected").exists() and not (project/"Output").exists()
    assert (output/"keep.txt").read_bytes()==b"user" and not list((output/".agentapp-scratch").iterdir())
    print("Verified two live processes, one correction, ordered native polls, exit 17, no replay or lost scratch.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent",type=Path)
    parser.add_argument("driver",type=Path)
    parser.add_argument("--scratch",required=True,type=Path)
    parser.add_argument("--mapped-parent",type=Path)
    args = parser.parse_args()
    assert os.name == "nt"
    args.scratch.mkdir(parents=True,exist_ok=True)
    with temporary_directory(prefix="pair-",dir=args.scratch.resolve()) as root:
        target = nullcontext((root,None))
        if args.mapped_parent:
            from CheckMappedRoot import workspace
            target = workspace(args.mapped_parent)
        with target as (parent,_), ThreadingHTTPServer(("127.0.0.1",0),BatchPeer) as server:
            worker = threading.Thread(target=server.serve_forever,daemon=True)
            worker.start()
            try:
                run(args.agent.resolve(),args.driver.resolve(),root,server,parent/"临时 输出 & 外部")
            finally:
                server.shutdown()
                worker.join()
