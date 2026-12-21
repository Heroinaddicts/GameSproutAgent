"""Offscreen AgentApp + packaged Codex + loopback Responses + native PowerShell or zsh commands."""
import argparse
import base64
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import threading
import time
import uuid

from SessionTaskFixture import temporary_directory
from BudgetRelayTests import read_facts
from CheckNativeMemoryIsolation import LARGE, assert_private_home, encode, prepare_driver
from CheckNativeOutputBatch import Peer, answer, call


CHECK_ENV = r"""
$ErrorActionPreference='Stop'
$data=Get-Content -Raw -LiteralPath .\sample.txt
$s=$env:AGENTAPP_SCRATCH
if (!$s -or !(Test-Path -LiteralPath $s -PathType Container)) { throw 'no scratch' }
foreach ($k in 'TEMP','TMP','TMPDIR','HOME','USERPROFILE','DOTNET_CLI_HOME') {
    if ([Environment]::GetEnvironmentVariable($k) -ne $s) { throw "wrong $k" }
}
if ($env:AGENT_TEST_AMBIENT -or $env:CODEX_HOME -or $env:CODEX_POWERSHELL_PATH) { throw 'ambient environment' }
if ([Diagnostics.Process]::GetCurrentProcess().MainModule.FileName -ne (Join-Path $PSHOME 'powershell.exe')) {
    throw 'not Windows PowerShell'
}
[IO.File]::WriteAllText((Join-Path $s 'probe.tmp'),$data)
[IO.File]::WriteAllText((Join-Path $PWD.Path 'scratch.txt'),$s)
"""


ZSH_ENV = r"""
set -eu
[[ -n "$ZSH_VERSION" && "${SHELL-}" = /bin/zsh && "${ZDOTDIR-}" = /var/empty ]]
[[ ! -o login && ! -o interactive && ! -t 0 && ! -t 1 ]]
[[ -z "${AGENT_TEST_AMBIENT-}" ]]
[[ -s sample.txt ]]
"""


def sample_command(stage):
    if sys.platform == "darwin":
        gate = """
for i in {1..600}; do [[ -f poll.go ]] && break; /bin/sleep 0.02; done
[[ -f poll.go ]]
""" if stage == "again" else ""
        return ZSH_ENV + """
tmp=$(/usr/bin/mktemp -d "$PWD/.命令 临时.XXXXXXXX")
trap '/bin/rm -f "$tmp/probe" && /bin/rmdir "$tmp"' EXIT
print -rn -- "$tmp" > scratch.txt
print -rn -- "$(<sample.txt)" > "$tmp/probe"
""" + gate + f"""
print -r -- "$(<"$tmp/probe") ZSH=$ZSH_VERSION"
print -rn -- '{stage};' >> seen.txt
""" + ("print -rn -- done > tail.done; exit 17" if gate else "")
    wait = r"""
$watch=[Diagnostics.Stopwatch]::StartNew()
while (!(Test-Path -LiteralPath .\poll.go)) {
    if ($watch.Elapsed.TotalSeconds -ge 12) { throw 'no live command receipt' }
    Start-Sleep -Milliseconds 20
}
""" if stage == "again" else ""
    script = CHECK_ENV + wait + r"""
$dotnet=Get-Command dotnet.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
if ($dotnet) {
    & $dotnet.Source --list-runtimes | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'dotnet failed' }
}
Write-Output ($data+' PS='+$PSVersionTable.PSVersion+' CLR='+[Environment]::Version+' NET='+[bool]$dotnet)
""" + f"[IO.File]::AppendAllText((Join-Path $PWD.Path 'seen.txt'),'{stage};')"
    if wait:
        script += r"""
[Console]::Out.Flush()
[IO.File]::WriteAllText((Join-Path $PWD.Path 'tail.done'),'done')
exit 17
"""
    return script


def receipt_text(body, key):
    receipt, = [i for i in body["input"] if i.get("type") == "function_call_output" and i.get("call_id") == key]
    return str(receipt["output"])


def poll_completed_command(project, request, directory):
    # Only use the actual ID from the kernel. Gate the final output on the
    # first provider receipt, then let the command exit before asking for it.
    output = receipt_text(request, "call_again")
    match = re.search(r"Process running with session ID (\d+)", output)
    assert match and " PS=" not in output and " ZSH=" not in output, output
    assert not (project / "tail.done").exists()
    (project / "poll.go").touch(exist_ok=False)
    deadline = time.monotonic() + 12
    while not (project / "tail.done").exists() or scratch_path(project, directory).exists():
        if time.monotonic() >= deadline:
            raise AssertionError("Command did not publish its tail and release its scratch")
        time.sleep(.02)
    assert (project / "tail.done").read_bytes() == b"done"
    return [call("write_stdin", "tail", session_id=int(match[1]), chars="", yield_time_ms=1000)]


def cancel_command():
    if sys.platform == "darwin":
        return ZSH_ENV + r"""
/bin/sh -c 'echo $$ > child.pid; printf "*" > child.lock; printf ready > child.ready; exec /bin/sleep 60' &
wait
"""
    # The descendant keeps an exclusive handle. A surviving process would
    # prevent reading the marker, even if the shell itself has been killed.
    child = r"""
if (!$env:AGENTAPP_SCRATCH -or [IO.Path]::GetTempPath().TrimEnd('\') -ne $env:AGENTAPP_SCRATCH.TrimEnd('\')) { exit 9 }
[IO.File]::WriteAllText((Join-Path $env:AGENTAPP_SCRATCH 'grandchild.tmp'),'child')
$f=[IO.File]::Open((Join-Path $PWD.Path 'child.lock'),'CreateNew','Write','None')
try {
    $f.WriteByte(42)
    $f.Flush()
    [IO.File]::WriteAllText((Join-Path $PWD.Path 'child.ready'),'ready')
    [Threading.Thread]::Sleep(30000)
    $f.WriteByte(99)
} finally { $f.Dispose() }
"""
    payload = base64.b64encode(child.encode("utf-16le")).decode("ascii")
    return CHECK_ENV + "& (Join-Path $PSHOME 'powershell.exe') -NoProfile -NonInteractive -EncodedCommand " + payload


def scratch_path(project, output=None, marker="scratch.txt"):
    path = Path((project / marker).read_text(encoding="utf-8-sig"))
    if sys.platform == "darwin":
        assert path.parent == project and re.fullmatch(r"\.命令 临时\.[a-zA-Z0-9]{8}",path.name), path
        return path
    assert path.is_absolute() and path.parent == (output or project / "Output") / ".agentapp-scratch", path
    assert re.fullmatch("[0-9a-f]{32}", path.name)
    return path


def cleaned(path):
    assert not path.exists() and not path.with_suffix(".lease").exists(), "Native command scratch was retained"


def setup(root, peer, *, retry_limit=None):
    project, profile = root / "a", root / "profile"
    project.mkdir()
    (project / "sample.txt").write_text(uuid.uuid4().hex, encoding="ascii")
    home = profile / "codex"
    home.mkdir()
    (home / "config.toml").write_text(
        'check_for_update_on_startup=false\n[analytics]\nenabled=false\n[features]\nplugins=false\n'
        f'[projects.{json.dumps(str(project), ensure_ascii=False)}]\ntrust_level="trusted"\n', encoding="utf-8")
    service = dict(id="provider-a", name="Fixture", model="fixture-a", contextWindow=LARGE,
                   baseUrl=f"http://127.0.0.1:{peer.server_port}/v1")
    if retry_limit is not None:
        service["retryLimit"] = retry_limit
    (profile / "model-services.json").write_bytes(encode(dict(version=2, defaultId=service["id"], profiles=[service])))
    (profile / "projects.json").write_bytes(encode(dict(version=1, activeProject="a", executionMode="serial",
        projects=[dict(id="a", name="Fixture", path=project.as_posix())])))
    actor = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), "a"))
    session = dict(id=actor, name="Lead", projectId="a", parentSessionId="", threadId="", provisional=False,
                   approvalMode="full-access", responsibility="Lead", relativeDirectories=["."], relativeDirectory=".")
    (profile / "sessions.json").write_bytes(encode(dict(version=1, selected={"a":actor}, sessions=[session])))
    return project, profile, actor


def inspect_menu(request, allowed):
    facts, = [read_facts(i) for i in request["input"] if i.get("role") == "user"
              and "<agent_runtime_context>" in str(i.get("content"))]
    names = [t.get("name") for t in request["tools"] if t.get("type") == "function"]
    assert names.count("exec_command") == int(allowed), ("exec_command grant", allowed, names)
    assert not {"shell_command", "local_shell", "apply_patch"}.intersection(names)
    assert all(t["type"] != "local_shell" for t in request["tools"])
    if not allowed:
        assert "write_stdin" not in names
    assert facts.get("native_commands", False) is allowed, facts
    if allowed:
        if sys.platform=="darwin":
            assert (facts["host_kernel"],facts["shell"],facts["execution_os"]) == ("darwin","zsh","macOS"),facts
        else:
            assert (facts["host_kernel"], facts["shell"]) == ("winnt", "powershell"), facts
        assert facts["sandbox"] == "danger-full-access" and facts["approval_policy"] == "never"
        parameters, = [t["parameters"] for t in request["tools"] if t.get("name") == "exec_command"]
        assert parameters["required"] == ["cmd"] and parameters["additionalProperties"] is False
        assert not {"login", "shell", "tty", "sandbox_permissions"}.intersection(parameters["properties"])
    return facts


def exercise(agent, driver, root, peer):
    kernel = agent.parent / "codex-runtime" / ("codex.exe" if os.name=="nt" else "codex")
    command, env = prepare_driver(agent, driver, kernel, root)
    project, profile, actor = setup(root, peer)
    marker = (project / "sample.txt").read_text(encoding="ascii")
    env["AGENT_TEST_AMBIENT"] = "fixture-only"
    thread = None
    directory = project / "Output"
    replacement = None

    def run(stage, prompt, plan, grants, **options):
        nonlocal thread
        peer.stage, peer.calls, peer.forwarded_correction = stage, [], False
        peer.plan = list(plan)
        result = subprocess.run(command, cwd=root, env=dict(env, AGENT_BATCH_PROMPT=prompt, **options),
                                capture_output=True, timeout=40)
        assert_private_home(env)
        log = result.stdout + result.stderr
        (root / (stage + ".log")).write_bytes(log)
        paths = [p for p, _ in peer.calls]
        print(stage, "exit", result.returncode, "requests", paths, flush=True)
        requests = [body for path, body in peer.calls if path == "/v1/responses"]
        for body, expected in zip(requests, grants):
            facts = inspect_menu(body, expected)
            if expected:
                assert Path(facts["output_directory"]) == directory
        assert result.returncode == 0 and b"Memory isolation turns finished" in log, log[-2000:]
        assert len(plan) == len(grants) and not peer.plan and not peer.forwarded_correction
        assert paths == ["/v1/responses/input_tokens", "/v1/responses"] * len(plan), paths
        for (_, body), grant in zip(peer.calls[::2], grants):
            inspect_menu(body, grant)
        session, = json.loads((profile / "sessions.json").read_bytes())["sessions"]
        assert session["id"] == actor and session["threadId"] and session["approvalMode"] == (
            "full-access" if grants[-1] else "ask")
        assert thread is None or thread == session["threadId"]
        thread = session["threadId"]
        if sys.platform == "darwin":
            assert not list(project.glob(".命令 临时.*"))
            assert not directory.exists() or not any(directory.iterdir())
        else:
            assert {p.name for p in (project / "Output").iterdir()} == {".agentapp-scratch"}
        if replacement:
            assert (replacement / "keep").read_bytes() == b"user"
            assert set(replacement.parent.iterdir()) == {replacement}
            assert (directory / "keep").read_bytes() == b"user"
            assert not list((directory / ".agentapp-scratch").iterdir())
        assert not list((profile / "tmp").glob("GameSprout-AgentApp-command-scratch*"))
        assert not list((profile / "project-tool-runs").glob("*/*.json")), "A managed tool ran instead"
        return requests

    def commands():
        rows = [json.loads(p.read_bytes()) for p in (profile / "project-commands").glob("*.json")]
        assert len({r["turn"] for r in rows}) == len(rows)
        assert all(r["thread"] == thread and r["session"] == actor and r["turn"] and r["call"]
                   and r["kind"] == "command" and Path(r["cwd"]) == project for r in rows)
        return {r["call"]: r for r in rows}

    previous = {}
    scratch = set()
    for stage, prompt in (("first", "这里有什么？"), ("again", "继续")):
        background = stage == "again"
        tool = call("exec_command", stage, cmd=sample_command(stage), yield_time_ms=100 if background else 10000)
        plan = [[tool]]
        if background:
            plan.append(lambda body: poll_completed_command(project, body, directory))
        plan.append(answer(stage, prompt))
        requests = run(stage, prompt, plan, [True] * len(plan))
        output = receipt_text(requests[-1], "call_tail" if background else tool["call_id"])
        code = 17 if background else 0
        assert f"Process exited with code {code}" in output, output
        if sys.platform == "darwin":
            assert marker+" ZSH=" in output, output
        else:
            assert marker+" PS=" in output and " CLR=" in output, output
        if os.name=="nt" and any((Path(env[k]) / "dotnet/dotnet.exe").is_file()
               for k in ("PROGRAMFILES", "PROGRAMFILES(X86)", "PROGRAMW6432") if k in env):
            assert " NET=True" in output, "Installed dotnet was not discovered"
        assert (project / "seen.txt").read_text() == ("first;" if not previous else "first;again;")
        rows = commands()
        assert rows.keys() == previous.keys() | {tool["call_id"]} and previous.items() <= rows.items()
        row = rows[tool["call_id"]]
        assert row["status"] == ("failed" if background else "completed") and row["nativeFinal"] and row["exitCode"] == code
        assert marker in row["output"] and not row["approvals"]
        previous = rows
        path = scratch_path(project, directory)
        assert path not in scratch
        scratch.add(path)
        cleaned(path)
        if not background and os.name=="nt":
            # The next host resumes the very same native thread. Its new output
            # must take effect even if a user has reused the old directory name.
            replacement = path
            replacement.mkdir()
            (replacement / "keep").write_bytes(b"user")
            directory = root / "项目外 输出 & second"
            directory.mkdir()
            (directory / "keep").write_bytes(b"user")
            registry = profile / "projects.json"
            data = json.loads(registry.read_bytes())
            data["projects"][0]["outputDirectory"] = directory.as_posix()
            registry.write_bytes(encode(data))

    cancel = call("exec_command", "cancel", cmd=cancel_command(), yield_time_ms=10000)
    ready = project / "child.ready"
    next_prompt = "还有呢？"
    run("interrupt", "请接着说。", [[cancel], answer("ask", next_prompt)], [True, False],
        AGENT_BATCH_INTERRUPT_AT=str(ready), AGENT_BATCH_AFTER_INTERRUPT=next_prompt)
    assert (project / "child.lock").read_bytes() == b"*", "Descendant survived interruption or failed to start"
    if sys.platform == "darwin":
        child = int((project / "child.pid").read_text())
        assert child > 1
        deadline = time.monotonic()+5
        while True:
            try:
                os.kill(child, 0)
            except ProcessLookupError:
                break
            assert time.monotonic()<deadline, ("Descendant survived native interrupt",child)
            time.sleep(.05)
    else:
        abandoned = scratch_path(project, directory)
        assert abandoned not in scratch
        cleaned(abandoned)
    rows = commands()
    assert rows.keys() == previous.keys() | {cancel["call_id"]} and previous.items() <= rows.items()
    assert rows[cancel["call_id"]]["status"] in ("cancelled", "unknown")
    run("restored", "再看看。", [answer("ask_again", "再看看。")], [False])
    if os.name=="nt":
        cleaned(abandoned)
    assert commands().keys() == rows.keys() and (project / "seen.txt").read_text() == "first;again;"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent", type=Path)
    parser.add_argument("driver", type=Path)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    assert os.name == "nt" or sys.platform == "darwin"
    args.scratch.mkdir(parents=True, exist_ok=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            with temporary_directory(prefix="native-cmd-", dir=args.scratch.resolve()) as directory:
                exercise(args.agent.resolve(), args.driver.resolve(), Path(directory), server)
        finally:
            server.shutdown()
            worker.join()
