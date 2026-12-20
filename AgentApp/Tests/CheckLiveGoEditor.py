"""Run a serial, two-session Go editing and verification exercise on local Qwen."""
import base64
from collections import Counter
import hashlib
import json
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import uuid

from CheckLiveModel import model_environment, wait_for_model
from TicketSandboxFixture import verification_workspace, guest_command


BASELINE = b"package core\n\ntype Directory struct{}\n\nfunc (Directory) Lookup(key string) *string {\n\treturn nil\n}\n"


def read(path):
    return json.loads(path.read_bytes())


def save(path, data):
    path.write_text(json.dumps(data, indent=2, ensure_ascii=False), encoding="utf-8")


def git(project, *args):
    return subprocess.check_output(["git", "-C", str(project), *args], text=True)


def seed(project, profile):
    (project / "Core").mkdir(parents=True)
    (project / "Checks").mkdir()
    (project / "Core/lookup.go").write_bytes(BASELINE)
    (project / "go.mod").write_bytes(b"module godesk\n\ngo 1.22\n")
    (project / "Checks/lookup_test.go").write_bytes(b"package checks_test\n")
    (project / "Checks/lookup.go.baseline").write_bytes(BASELINE)
    shutil.copyfile(Path(__file__).with_name("GoEditorRedGreen.py"), project / "Checks/verify.py")
    git(project, "init", "-q")
    git(project, "config", "core.autocrlf", "false")
    git(project, "add", ".")
    git(project, "-c", "user.name=Go fixture", "-c", "user.email=fixture@localhost", "-c",
        "commit.gpgSign=false", "commit", "-qm", "Seed failing implementation")
    profile.mkdir()
    codex = profile / "codex"
    codex.mkdir()
    (codex / "config.toml").write_text("[projects." + json.dumps(str(project.resolve()))
                                       + "]\ntrust_level = \"trusted\"\n", encoding="utf-8")


def run_desktop(agent, plugins, root, env, phase):
    print(f"Starting {phase} desktop in {root}", flush=True)
    with (root / f"{phase}.log").open("wb") as log:
        proc = subprocess.run([str(agent), "--plugin-dir=" + str(plugins)], env=dict(env, AGENT_GO_PHASE=phase),
                              cwd=root, stdout=log, stderr=subprocess.STDOUT, timeout=900)
    if proc.returncode:
        raise RuntimeError(f"{phase} desktop exited with {proc.returncode}. See {root / (phase + '.log')}")


def queued_before_restart(profile, waiting):
    jobs = read(profile / "collaboration-dispatch.json")["jobs"]
    qa, = [j for j in jobs if j["number"] == waiting["testTicket"] and j["owner"] == waiting["tester"]]
    assert qa["kind"] == "execute" and qa["phase"] == "starting" and qa["awaitingAdmission"] and not qa["turn"]
    assert waiting["provisionalThread"]
    submitted = read(profile / "project-execution.json")["submitted"]
    assert all(s["actor"] != waiting["tester"] for s in submitted)
    return {"job": qa, "submitted": submitted}


def verify_delivery(profile, workspace, ticket_number, path):
    ticket, = [read(p) for p in (profile / "collaborations").glob("*.json") if read(p)["number"] == ticket_number]
    events = ticket["events"]
    for action in ("create", "accept", "deliver", "sign"):
        assert sum(e["action"] == action for e in events) == 1, (ticket_number, action, events)
    assert events[1]["operation"].startswith("scheduler:accept:") and events[-1]["action"] == "sign"
    assert events[-1]["operation"].startswith("dynamic:")
    delivery, = [e for e in events if e["action"] == "deliver"]
    assert delivery["operation"].startswith("dynamic:") and delivery["paths"] == [path], delivery
    snapshot, = list((profile / "change-sets").rglob(delivery["snapshot"] + ".json"))
    entry, = read(snapshot)["files"]
    assert entry["path"] == path and hashlib.sha256(snapshot.read_bytes()).hexdigest() == delivery["snapshot"]
    (workspace / path).write_bytes(base64.b64decode(entry["data"], validate=True))
    return {"ticket": ticket_number, "actions": [e["action"] for e in events], "snapshot": delivery["snapshot"]}


def check_role(profile, owner, ticket_number, tool):
    session, = [s for s in read(profile / "sessions.json")["sessions"] if s["id"] == owner]
    rollout, = list((profile / "codex/sessions").rglob("*" + session["threadId"] + ".jsonl"))
    turns = []
    items = []
    for journal in (profile / "codex/sessions").rglob("*.jsonl"):
        rows = [json.loads(line) for line in journal.read_bytes().splitlines()]
        if journal == rollout:
            items = [r["payload"] for r in rows if r["type"] == "response_item"]
        for row in rows:
            payload = row["payload"]
            if row["type"] == "response_item" and payload.get("type") == "function_call_output" and (
                    payload.get("name") == "gamesprout_collaboration_event" and not payload.get("call_id")):
                event = json.loads(payload["output"])
                if event["number"] == ticket_number and event["kind"] == "execute":
                    turns.append(journal)
    assert turns == [rollout], (owner, ticket_number, turns)
    trace = [i for i in items if i.get("type") in ("function_call", "custom_tool_call")]
    names = [i["name"].split("__")[-1] for i in trace]
    calls = [i["call_id"] for i, name in zip(trace, names) if name == tool]
    receipts = profile / "project-tool-runs" / hashlib.sha256(owner.encode()).hexdigest()
    edits = [read(file) for file in receipts.glob("*.json")]
    assert any(r["id"] in calls and r["name"] == tool and r["status"] == "completed" for r in edits), (owner,calls)
    assert set(names) <= {"ticket_list_directory", "ticket_find_files", "ticket_search_text", "ticket_read_file",
                          "ticket_create_file", "ticket_apply_patch", "ticket_stage_text", "ticket_get_changes", "ticket_build", "run_isolated_command",
                          "collaboration_inbox", "collaboration_request", "ticket_checkpoint", "ticket_read_draft"}, names
    commands = {i["call_id"] for i, name in zip(trace, names) if name == "run_isolated_command"}
    results = [i for i in items if i.get("call_id") in commands and i["type"] in ("custom_tool_call_output", "function_call_output")]
    verification_calls = [i["call_id"] for i in results if "red: exit=1" in str(i.get("output"))
                          and "green: exit=0" in str(i.get("output"))]
    return {"thread": session["threadId"], "executeTurns": len(turns), "editCalls": calls,
            "verificationCalls": verification_calls, "callCounts": dict(Counter(names))}


def main(agent, driver, scratch):
    from TestPluginFixture import temporary_plugins

    root = scratch / ("go-" + uuid.uuid4().hex[:10])
    project, profile = root / "GoDesk", root / "profile"
    seed(project, profile)
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent / "Logic", plugins / "Logic",
                    ignore=shutil.ignore_patterns("*.pdb", "*.lib", "*.exp"))
    shutil.copy2(driver, plugins / "Logic/View")
    label = "parcel-" + secrets.token_hex(3)
    edit = "ticket_apply_patch"
    save(root / "specification.json", {"expectedLabel": label, "editTool": edit})
    env = dict(model_environment(profile), AGENTAPP_DATA_DIR=str(profile), AGENT_GO_LAB=str(root), AGENT_GO_LABEL=label,
               QT_QPA_PLATFORM="offscreen")
    print("Go editor lab:", root, flush=True)
    wait_for_model(env)
    run_desktop(agent, plugins, root, env, "fresh")
    waiting = read(root / "waiting.json")
    checkpoint = queued_before_restart(profile, waiting)
    save(root / "queued-at-shutdown.json", checkpoint)
    run_desktop(agent, plugins, root, env, "resume")
    check_completed(root, label, edit)


def check_completed(root, label, edit):
    project, profile = root / "GoDesk", root / "profile"
    waiting = read(root / "waiting.json")
    finished = read(root / "finished.json")
    assert finished == {k: v for k, v in waiting.items() if k != "provisionalThread"}
    paths = ("Core/lookup.go", "Checks/lookup_test.go")
    assert set(git(project, "diff", "--name-only", "HEAD").splitlines()) == set(paths)
    assert not git(project, "ls-files", "--others", "--exclude-standard").strip()
    workspace = verification_workspace(root / "verification-profile", "godesk-verification",project)
    for file in ("go.mod", "Checks/verify.py", "Checks/lookup.go.baseline", *paths):
        dst = workspace / file
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(project / file, dst)
    roles, deliveries = {}, []
    for path, actor, key in zip(paths, ("developer", "tester"), ("developmentTicket", "testTicket")):
        deliveries.append(verify_delivery(profile, workspace, finished[key], path))
        assert (workspace / path).read_bytes() == (project / path).read_bytes()
        roles[actor] = check_role(profile, finished[actor], finished[key], edit)
    assert roles["tester"]["verificationCalls"], "Missing actual QA-agent red and green command output"
    run = guest_command(workspace, "python3 -B Checks/verify.py --controls " + label,agent.parent/"AgentIsolationHost")
    assert run.returncode == 0, (run.stdout + run.stderr).decode("utf-8", "replace")[-2500:]
    proof = json.loads(run.stdout.splitlines()[-1])
    assert set(proof["runs"]) == {"red","green","wrong-label","unexpected-known"}
    budgets = read(profile / "budget/sessions.json")["agents"]
    for key in ("coordinator", "developer", "tester"):
        b = budgets[finished[key]]
        assert b["target"] == 32768 and b["usage"]["requests"] and not b["usage"]["rejected"], (key, b)
    proof.update(identities=finished, roles=roles, deliveries=deliveries,
                 originalSha256=hashlib.sha256(BASELINE).hexdigest(), expectedLabel=label)
    save(root / "verified.json", proof)
    print("Verified isolated red/green, two candidate snapshots and exactly one queued QA execution and delivery.", flush=True)


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:4]))
