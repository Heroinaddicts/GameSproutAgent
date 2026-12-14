"""Drive the real Qt MCP command path with an offline app-server fixture."""
import http.client
import json
import os
from pathlib import Path
import shlex
import time
from urllib.parse import urlsplit

from TicketSandboxFixture import filesystem_path


def scratch_root(root):
    suffix = "" if os.name == "nt" else "-" + str(os.geteuid())
    return root / "command-temp" / ("GameSprout-AgentApp-command-scratch" + suffix)


def receipts(root):
    history = filesystem_path(root / "profile/project-tool-runs")
    return {row["id"]: row for path in history.glob("*/*.json")
            if (row := json.loads(path.read_bytes()))["name"] == "run_project_command"}


def cancel_running(root, route, meta):
    # Cancel a real MCP request by JSON-RPC id, independently of the call's
    # HTTP connection. The pending reply must wait for the subprocess tree.
    endpoint = urlsplit(route["url"])
    headers = {**route["http_headers"], "Content-Type":"application/json"}
    command = "touch /tmp/cancelled; /bin/sh -c 'sleep 45' & wait"
    params = {"name":"run_project_command", "arguments":{"command":command}, "_meta":meta}
    pending = http.client.HTTPConnection(endpoint.hostname, endpoint.port, timeout=18)
    cancel = http.client.HTTPConnection(endpoint.hostname, endpoint.port, timeout=5)
    try:
        pending.request("POST", endpoint.path, json.dumps({"jsonrpc":"2.0","id":"stop",
                        "method":"tools/call","params":params}), headers)
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            row = receipts(root).get(meta["callId"])
            if row and row["status"] == "running" and any(scratch_root(root).glob("*.lease")):
                break
            time.sleep(.05)
        else:
            raise AssertionError("Managed command never acquired a private scratch lease")
        cancel.request("POST", endpoint.path, json.dumps({"jsonrpc":"2.0","method":"notifications/cancelled",
                       "params":{"requestId":"stop"}}), headers)
        assert cancel.getresponse().status == 202
        result = json.load(pending.getresponse())["result"]
        assert result["isError"] and receipts(root)[meta["callId"]]["status"] == "cancelled", result
    finally:
        cancel.close()
        pending.close()


def exercise(root, thread, turn, label, route, rpc, tool):
    tools = {item["name"]: item for item in rpc(route,"tools/list",{})["tools"]}
    registry = json.loads((root / "profile/budget/sessions.json").read_bytes())
    owner, = [a for a in registry["agents"].values() if a.get("thread") == thread]
    facts = owner["pinnedContext"]
    enabled = label in ("managedCommand", "managedTester")
    assert facts.get("project_commands", False) is enabled and not facts.get("native_commands"), facts
    assert ("run_project_command" in tools) == enabled, (label, list(tools))

    def meta(name):
        return {"threadId":thread,"callId":name,"x-codex-turn-metadata":{"turn_id":turn}}

    forbidden = ["exec_command","shell_command","run_isolated_command","ticket_build"]
    if not enabled:
        forbidden.append("run_project_command")
    for name in forbidden:
        err = rpc(route,"tools/call",{"name":name,"arguments":{"command":"pwd"},"_meta":meta("deny-"+name)},
                  expected_error=True)
        assert err["code"] == -32602 and "unavailable" in err["message"], err
    if label == "managedReader":
        assert not tool(thread,turn,"reader-proof","read_file",{"path":"proof.txt"})["isError"]
    if not enabled:
        return
    schema = tools["run_project_command"]["inputSchema"]
    assert schema["required"] == ["command"] and not schema["additionalProperties"], schema
    if label == "managedTester":
        assert not {"create_file","edit_file","delegate_tasks","export_command"}.intersection(tools)
        result = tool(thread,turn,"tester-proof","run_project_command",
                      {"command":"touch /tmp/test-child && echo CHILD_SCRATCH_OK"})
        assert not result["isError"] and "CHILD_SCRATCH_OK" in result["content"][0]["text"], result
        return
    invalid = [("cwd","../q"),("cwd","@output/"),("root","../q"),("path","unexpected.txt")]
    for index, (key, value) in enumerate(invalid):
        reply = tool(thread,turn,f"invalid-{index}","run_project_command",
                     {"command":"printf wrong",key:value})
        assert reply["isError"], reply

    def execute(call, command, expected=0):
        result = tool(thread,turn,call,"run_project_command",{"cwd":"Service","command":command})
        text = result["content"][0]["text"]
        assert result["isError"] == (expected != 0) and text.startswith(f"exit_code={expected}\n"), result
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
    cancel_running(root,route,meta("managed-cancelled"))
    tasks = [{"kind":role,"title":title,"goal":title,"scope":".","input":"proof.txt","acceptance":"Check scratch"}
             for role,title in (("test","tester"),("read","reader"))]
    result = tool(thread,turn,"managed-children","delegate_tasks",{"tasks":tasks})
    assert not result["isError"], result
    tester, reader = json.loads(result["content"][0]["text"])
    assert tester["status"] == reader["status"] == "completed", (tester,reader)
    evidence, = tester["evidence"]
    assert evidence["tool"] == "run_project_command" and evidence["exit_code"] == 0
    assert "CHILD_SCRATCH_OK" in evidence["excerpt"]
    execute("managed-again","test ! -e /tmp/failed && test ! -e /tmp/cancelled && "
            "test ! -e /tmp/model_test && test ! -e /tmp/test-child")


def verify(root, owner, trace):
    turns = [r for r in trace if r["method"] == "turn/start"]
    assert len(turns) == 5 and sum(row["thread"] == owner["threadId"] for row in turns) == 3
    records = receipts(root)
    for key, status in (("ok","completed"),("failed","failed"),("cancelled","cancelled"),("again","completed")):
        row = records["managed-"+key]
        assert row["status"] == status and row["session"] == owner["id"] and "ticketNumber" not in row
    assert not list(scratch_root(root).glob("*"))
    assert not (root / "ExportedFBX_animtest").exists()
    assert not (root / "p/ExportedFBX_model_test").exists() and not (root / "p/Service/model_test").exists()
    for path in ("p/proof.txt","p/Service/proof.txt"):
        assert (root / path).read_bytes() == b"proof from fixture p"
    print("Verified managed command, child/grandchild scratch, error, cancellation and same-thread revocation.")
