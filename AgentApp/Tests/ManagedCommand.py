"""Drive the real native Qt command path with an offline app-server fixture."""
import hashlib
import json
import os
from pathlib import Path
import shlex
import time

import ExecutionStages
from TicketSandboxFixture import filesystem_path
from NativeToolsFixture import host_state


def scratch_root(root):
    return root / "p/Output/.agentapp-scratch"


def receipts(root):
    history = filesystem_path(root / "profile/project-tool-runs")
    return {row["id"]: row for path in history.glob("*/*.json")
            if (row := json.loads(path.read_bytes()))["name"] == "run_project_command"}


def cancel_running(root, thread, turn, tool):
    call = "managed-cancelled"
    # Spawn the descendant before the first stdout byte. A host-side lease
    # alone is also present during workspace preparation, before the shell runs.
    command = "touch /tmp/cancelled; /bin/sh -c 'sleep 45 & printf ready; wait' & wait"
    log = root / "host.log"
    offset = log.stat().st_size

    def cancel(resolve):
        events = []
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            events = list(ExecutionStages.read(log, offset))
            if any(r.op == "command" and r.phase == "command_run" and r.event == "output" for r in events):
                break
            time.sleep(.05)
        else:
            raise AssertionError(("No output from the running command", events))
        # These RPCs are sequential. Exclude every earlier call using the
        # pre-send file position, then bind the remaining events to one key.
        key, = {r.key for r in events if r.op == "command" and r.phase == "command_run"}
        row = receipts(root)[call]
        assert row["thread"] == thread and row["turn"] == turn and row["status"] == "running"
        lease, = scratch_root(root).glob("*.lease")
        assert lease.with_suffix("").is_dir()
        resolve()
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            events = [r for r in ExecutionStages.read(log, offset) if r.key == key]
            if any(r.phase == "cleanup" and r.event == "end" for r in events):
                if receipts(root)[call]["status"] == "cancelled" and not list(scratch_root(root).iterdir()):
                    assert [r.event for r in events if r.phase == "command_run"] == ["begin", "output", "cancelled"], events
                    assert [r.event for r in events if r.phase == "process_stop"] == ["begin", "end"], events
                    return
            time.sleep(.05)
        raise AssertionError(("Cancelled command did not release its scratch lease", events))
    tool(thread,turn,call,"run_project_command",{"command":command},cancel=cancel)


def exercise(root, thread, turn, label, tools, tool):
    registry = host_state(root / "profile", "budget/sessions.json")
    owner, = [a for a in registry["agents"].values() if a.get("thread") == thread]
    facts = owner["pinnedContext"]
    if label == "managedTester":
        from VerificationOnly import exercise as verify_only
        assert "delegate_tasks" not in tools
        verify_only(root, thread, turn, tools, tool, build=True, child=True)
        return
    enabled = label in ("managedCommand", "managedChat")
    assert facts.get("project_commands", False) is enabled and not facts.get("native_commands"), facts
    assert ("run_project_command" in tools) == enabled, (label, list(tools))

    forbidden = ["exec_command","write_stdin","shell_command","run_isolated_command","ticket_build"]
    if not enabled:
        forbidden.append("run_project_command")
    for name in forbidden:
        assert name not in tools and not tool(thread,turn,"deny-"+name,name,{"command":"pwd"})["success"]
    if label == "managedReader":
        assert tool(thread,turn,"reader-proof","read_file",{"path":"proof.txt"})["success"]
    if not enabled:
        return
    schema = tools["run_project_command"]["inputSchema"]
    assert schema["required"] == ["command"] and not schema["additionalProperties"], schema
    assert (facts["execution_os"], facts["shell"]) == ("Linux", "/bin/sh"), facts
    if label == "managedChat":
        return
    invalid = [("cwd","../q"),("cwd","@output/"),("root","../q"),("path","unexpected.txt")]
    for index, (key, value) in enumerate(invalid):
        reply = tool(thread,turn,f"invalid-{index}","run_project_command",
                     {"command":"printf wrong",key:value})
        assert not reply["success"], reply

    def execute(call, command, expected=0):
        result = tool(thread,turn,call,"run_project_command",{"cwd":"Service","command":command})
        text = result["contentItems"][0]["text"]
        assert result["success"] == (expected == 0) and text.startswith(f"exit_code={expected}\n"), result
        assert not list(scratch_root(root).glob("*")), "Command returned before scratch cleanup"
        return text

    # Run a child under the shell and a grandchild from Python. Absolute
    # sibling paths model a program that ignores the supplied temp location.
    external = (root / "ExportedFBX_animtest").resolve()
    host = external.as_posix()
    if os.name == "nt":
        host = "/mnt/" + external.drive[0].lower() + host[2:]
    script = """import os, pathlib, subprocess, sys, tempfile
P = pathlib.Path
assert P.cwd() == P('/workspace/Service')
assert P('proof.txt').read_text() == 'proof from fixture p'
assert all(os.environ[k] == '/tmp' for k in ('TEMP','TMP','TMPDIR','AGENTAPP_SCRATCH'))
assert tempfile.gettempdir() == '/tmp'
subprocess.run(['/bin/sh', '-ec', 'mkdir "$TMPDIR/model_test"; echo ok > "$TEMP/model_test/probe"'], check=True)
assert P('/tmp/model_test/probe').read_text().strip() == 'ok'
P('model_test').mkdir()
P('/workspace/ExportedFBX_model_test').mkdir()
P('proof.txt').write_text("disposable test change")
try:
    P(sys.argv[1]).mkdir()
except OSError:
    pass
else:
    raise AssertionError("Unexpected external write")
print('MANAGED_CHILD_OK')
"""
    text = execute("managed-ok","python3 -I - " + shlex.quote(host) + " <<'PY'\n" + script + "PY")
    assert "MANAGED_CHILD_OK" in text
    execute("managed-failed","""test ! -e /tmp/model_test && test ! -e model_test &&
test ! -e ../ExportedFBX_model_test && grep -q 'proof from fixture p' proof.txt || exit 3
touch /tmp/failed && exit 17""",17)
    cancel_running(root,thread,turn,tool)
    tasks = [{"kind":role,"title":title,"goal":title,"scope":".","input":"proof.txt","acceptance":"Check scratch"}
             for role,title in (("test","tester"),("read","reader"))]
    result = tool(thread,turn,"managed-children","delegate_tasks",{"tasks":tasks})
    assert result["success"], result
    tester, reader = json.loads(result["contentItems"][0]["text"])
    assert tester["status"] == reader["status"] == "completed", (tester,reader)
    evidence, = [row for row in tester["evidence"] if row["tool"] == "ticket_build"]
    assert evidence["exit_code"] == 0 and evidence["call_id"] == "verify-go", evidence
    assert evidence["source_read_only"] is True, evidence
    assert not any(row["tool"] == "run_project_command" for row in tester["evidence"])
    execute("managed-again","test ! -e /tmp/failed && test ! -e /tmp/cancelled && "
            "test ! -e /tmp/model_test && test ! -e /tmp/test-child")


def verify(root, owner, trace):
    turns = [r for r in trace if r["method"] == "turn/start"]
    assert len(turns) == 5 and sum(row["thread"] == owner["threadId"] for row in turns) == 3
    records = receipts(root)
    for key, status in (("ok","completed"),("failed","failed"),("cancelled","cancelled"),("again","completed")):
        row = records["managed-"+key]
        assert row["status"] == status and row["session"] == owner["id"] and "ticketNumber" not in row
    profile = filesystem_path(root / "profile")
    receipt, = [row for path in (profile / "project-tool-runs").glob("*/*.json")
                if (row := json.loads(path.read_bytes()))["id"] == "verify-go"]
    assert receipt["status"] == "completed" and receipt["name"] == "ticket_build" and receipt["verificationOnly"]
    assert not {"ticketNumber","ticketRevision","ticketDirectory","outputDirectory"}.intersection(receipt)
    task, = [t for path in (profile / "agent-tasks").glob("*.json")
             if (t := json.loads(path.read_bytes()))["kind"] == "test"]
    run, = [r for path in (profile / "agent-runs").glob("*.json")
            if (r := json.loads(path.read_bytes()))["task"] == task["id"]]
    assert task["verificationOnly"] and run["status"] == "completed"
    assert receipt["session"] == task["session"] == run["session"] == owner["id"]
    assert receipt["thread"] == run["thread"] != task["parentThread"] and receipt["turn"] == run["turn"]
    key = [receipt[k] for k in ("session","thread","turn","id")]
    execution = hashlib.sha256(json.dumps(key,separators=(",",":")).encode()).hexdigest()
    binding = receipt["childTest"]
    assert binding["taskId"] == task["id"] and binding["runId"] == run["id"]
    assert binding["parentThread"] == task["parentThread"] and binding["parentTurn"] == task["parentTurn"]
    assert binding["_host_execution"] == execution and binding["scope"] == owner["relativeDirectories"]
    assert receipt["input_files"] and all(len(value)==64 for value in receipt["input_files"].values())
    assert not list(scratch_root(root).glob("*"))
    assert not (root / "ExportedFBX_animtest").exists()
    assert not (root / "p/ExportedFBX_model_test").exists() and not (root / "p/Service/model_test").exists()
    for path in ("p/proof.txt","p/Service/proof.txt"):
        assert (root / path).read_bytes() == b"proof from fixture p"
    print("Verified managed command, child/grandchild scratch, error, cancellation and same-thread revocation.")
