"""Run the real desktop, shared project execution gate, and Qt MCP against a bounded local protocol fixture."""
import hashlib
import json
import os
import platform
from pathlib import Path
import shutil
import subprocess
import sys
import uuid
from TicketSandboxFixture import filesystem_path

agent, driver, mock, scratch = (Path(value).resolve() for value in sys.argv[1:])
root = scratch / uuid.uuid4().hex[:12]
profile = root / "profile"
plugins = root / "plugins"
profile.mkdir(parents=True)
shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module", ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
(plugins / "Logic/View").mkdir()
shutil.copy2(driver, plugins / "Logic/View")
projects = []
for pid in ("p","q"):
    work = root / pid
    work.mkdir()
    (work / "proof.txt").write_text(f"proof from fixture {pid}", encoding="utf-8")
    projects.append({"id":pid,"name":"Project " + pid.upper(),"path":work.as_posix(),"collaborationMode":"serial"})
(root / "p/Common").mkdir()
(root / "p/Service").mkdir()
shutil.copyfile(root / "p/proof.txt", root / "p/Service/proof.txt")
(root / "p/Service/go.mod").write_bytes(b"module fixtures.local/parcel\n\ngo 1.20\n")
(root / "p/Service/parcel.go").write_bytes(b"package parcel\n\nfunc Capacity() int { return unknownCapacity }\n")
for label, source in {
    "extension": "package main\nfunc Capacity() int { return 21 }\n",
    "loader": '''package main
import ("fmt"; "os"; "plugin")
func main() {
    p, err := plugin.Open(os.Args[1]); if err != nil { panic(err) }
    symbol, err := p.Lookup("Capacity"); if err != nil { panic(err) }
    value := symbol.(func() int)(); if value != 21 { panic(value) }
    fmt.Printf("PLUGIN_CAPACITY=%d\\n", value)
}
''',
}.items():
    package = root / "p/Service" / label
    package.mkdir()
    (package / "main.go").write_text(source, encoding="utf-8")
subprocess.run(["git", "-C", str(root / "p"), "init", "-q"], check=True)
(profile / "projects.json").write_text(json.dumps({"version":1,"activeProject":"p","projects":projects}))
sessions = [{"id":actor,"projectId":project,"name":"Session " + actor,"threadId":"thread-b" if actor == "b" else "",
             "approvalMode":"auto-review" if actor == "b" else "ask"}
            for project, actor in (("p","a"),("p","b"),("q","q-worker"))]
(profile / "sessions.json").write_text(json.dumps({"version":1,"selected":{},"sessions":sessions}))
env = {**os.environ,"AGENTAPP_DATA_DIR":str(profile),"AGENTAPP_CODEX_EXE":str(mock),
       "AGENT_PROTOCOL_DIR":str(root),"AGENT_PROTOCOL_PYTHON":sys.executable,
       "AGENT_PROTOCOL_SCRIPT":str(Path(__file__).resolve().with_name("ExecutionProtocolServer.py")),
       "QT_QPA_PLATFORM":"offscreen","AGENTAPP_QWEN_BASE_URL":"http://127.0.0.1:8081/v1",
       "AGENTAPP_QWEN_MODEL":"qwen3.8-flash-next"}
if (sys.platform == "darwin" or sys.platform.startswith("linux")) and env.get("AGENT_PROTOCOL_CASE") != "native-review":
    # Launch as a desktop client with the CLI installed by Codex's Unix installer, outside PATH.
    home = root / "home"
    user_bin = home / ".local/bin"
    user_bin.mkdir(parents=True)
    (user_bin / "codex").symlink_to(mock)
    env.pop("AGENTAPP_CODEX_EXE")
    env.update(HOME=str(home), PATH=str(root / "empty-path"), AGENTAPP_PYTHON=sys.executable)
print("Execution protocol fixture:", root, flush=True)
log = root / "host.log"
with log.open("wb") as output:
    result = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root, env=env,
                            stdout=output, stderr=subprocess.STDOUT, timeout=100)
text = log.read_text(encoding="utf-8", errors="replace")
if result.returncode or "Verified project execution protocol" not in text:
    raise SystemExit(f"Host exit {result.returncode:#x} at {root}\n{text[-4000:]}")

# Validate what the real adapter sent. Keep tool credentials and conversation bodies out of this trace.
rows = [json.loads(line) for line in (root / "instruction-trace.jsonl").read_text(encoding="utf-8").splitlines()]
stored = {s["id"]: s for s in json.loads((profile / "sessions.json").read_bytes())["sessions"]}
projects_by_id = {p["id"]: p for p in projects}
assert stored["a"]["relativeDirectories"] == ["Service", "Common"]
assert stored["a"]["responsibility"] == "Maintain parcel rules"
instructions = {}
child_prompts = []
expected_kernel = "winnt" if os.name == "nt" else platform.system().lower()
prompt_source = Path(__file__).resolve().parents[2] / "codex_source/codex-rs/models-manager/prompt.md"
for row in rows:
    actor = row["thread"].removeprefix("thread-")
    child = actor not in stored
    session = stored["a" if child else actor]  # This fixture always delegates from session a.
    project = projects_by_id[session["projectId"]]
    directories = session["relativeDirectories"]
    roots = [Path(project["path"], path).resolve() for path in directories]
    if row["method"] in ("thread/start", "thread/resume"):
        coordinator = not child and not session["parentSessionId"] and any(s["parentSessionId"] == actor for s in stored.values())
        assert not row["has_base"], f"{actor} overrides Codex's selected base instructions"
        # Project q supplies its own catalog. Delegated agents use the effective Codex configuration.
        if child or project["id"] == "q" or not prompt_source.is_file():
            assert row["catalog"] is None, (actor, row["catalog"])
        else:
            catalog_path = Path(row["catalog"])
            assert catalog_path.parent == profile and catalog_path.is_file()
            model, = json.loads(catalog_path.read_bytes())["models"]
            assert model["slug"] == "qwen3.8-flash-next"
            assert model.get("apply_patch_tool_type") == (None if coordinator else "freeform")
            assert model["base_instructions"] == model["model_messages"]["instructions_template"]
            assert model["base_instructions"].encode("utf-8") == prompt_source.read_bytes()
        assert Path(row["cwd"]) == roots[0], (actor, row["cwd"], roots)
        developer = row["developer"]
        if coordinator:
            assert row["shell"] is False and "dispatch receipt" in developer and "independent tests" in developer
        assert developer and "gamesprout_session" in developer, f"{actor} lost its product rules"
        if project["id"] == "q":
            assert "Fixture policy for " not in developer, f"{actor} received another project's config"
        else:
            policy = f"Fixture policy for {roots[0].name}."
            assert developer.startswith(policy) and developer.count("Fixture policy for ") == 1, (actor, policy)
        assert all(p["name"] not in developer for p in projects), f"{actor} embedded project identity in static rules"
        assert "Maintain parcel rules" not in developer, f"{actor} embedded an assignment in static rules"
        instructions[actor] = developer
        if child:
            child_prompts.append(developer)
        continue
    state = row["context"]
    assert state["host_os"].strip(), (actor, state)
    assert state["host_kernel"] == expected_kernel, (actor, state)
    if os.name == "nt":
        assert "windows" in state["host_os"].lower(), (actor, state["host_os"])
    assert actor in instructions and state["id"] == session["id"], (actor, state)
    assert (state["project_id"], state["project_name"]) == (project["id"], project["name"]), (actor, state)
    assert (state["name"], state["responsibility"]) == (session["name"], session["responsibility"]), (actor, state)
    assert state["relative_directories"] == directories, (actor, state)
    if row["automatic"] and not session.get("parentSessionId"):
        assert state["execution_os"] == "Linux" and state["shell"] == "/bin/sh", (actor, state)
        assert state["workspace_roots"] == [("/workspace/" + d).removesuffix("/.") for d in directories]
    elif row["automatic"]:
        assert state["workspace_mode"] == "project" and list(map(Path, state["workspace_roots"])) == roots, (actor,state)
    else:
        assert not state.get("isolated_work_order")
        assert [Path(path) for path in state["workspace_roots"]] == roots, (actor, state)
    assert state["role"] == ("component" if session.get("parentSessionId") else "project_main"), (actor, state)
    assert "component_assignments" not in state, "A stale dispatch directory was copied into turn history"

assert any(r["method"] == "thread/resume" and r["thread"] == "thread-b" for r in rows)
assert any(r["method"] == "thread/start" and r["thread"] == "thread-a" for r in rows)
assert child_prompts and all(s != instructions["a"] for s in child_prompts), "Child inherited primary-agent policy"
policy = json.loads((profile / "budget/sessions.json").read_bytes())
registry = policy["agents"]
for project_id, members in policy["projectSessions"].items():
    expected = {s["id"]: s for s in stored.values() if s["projectId"] == project_id}
    assert {member["id"] for member in members} == set(expected)
    for member in members:
        s = expected[member["id"]]
        assert (member["name"], member["responsibility"], member["relative_directories"]) == (
            s["name"], s["responsibility"], s["relativeDirectories"])
for actor in instructions:
    row = registry[actor]
    facts = row["pinnedContext"]
    child = actor not in stored
    session = stored["a" if child else actor]
    project = projects_by_id[session["projectId"]]
    task = json.loads((profile / "agent-tasks" / (actor + ".json")).read_bytes()) if child else {}
    roots = [Path(project["path"], directory).resolve() for directory in session["relativeDirectories"]]
    role = task["kind"] if child else ("component_lead" if session["parentSessionId"] else "project_lead")
    assert row["thread"] == "thread-" + actor and row["role"] == role, (actor, row)
    assert (facts["agent_id"], facts["agent_role"], facts["session_id"]) == (actor, role, session["id"])
    assert (facts["project_id"], facts["project_name"]) == (project["id"], project["name"])
    assert (facts["session_name"], facts["relative_directories"]) == (session["name"], session["relativeDirectories"])
    assert Path(facts["cwd"]) == roots[0] and list(map(Path, facts["workspace_roots"])) == roots
    assert facts["responsibility"] == (task["goal"] if child else session["responsibility"])
    if child:
        assert facts["session_responsibility"] == session["responsibility"]
    assert facts["host_os"] and facts["host_kernel"] == expected_kernel and facts["shell"] == "bash", facts
    expected_policy = ("read-only", "never") if role == "read" else ("workspace-write", "on-request")
    assert (facts["sandbox"], facts["approval_policy"]) == expected_policy
guardian = registry["guardian/b"]
assert guardian["parentAgent"] == "b" and guardian["pinnedContext"] == {
    **registry["b"]["pinnedContext"], "agent_id": "guardian/b", "agent_role": "guardian"}
print("Verified primary/child instruction layers, scoped config and per-turn project assignments.")
if os.getenv("AGENT_VERIFY_ISOLATED_EXEC") == "1":
    assert (root / "verified-isolated-writes").is_file()
    receipts = {r["id"]:r for path in filesystem_path(profile / "project-tool-runs").glob("*/*.json")
                if (r := json.loads(path.read_bytes()))}
    empty_imports = hashlib.sha256(b"").hexdigest()
    assert all(receipts[k].get("importsVersion") == empty_imports for k in ("read-source","find-source","build-original"))
    command_changes = {"check-writes":False,"load-go-plugin":False,"shell-temp-only":False}
    assert all(receipts[k].get("workspaceChanged") is v for k,v in command_changes.items())
    assert receipts["shell-temp-only"]["status"] == "failed" and receipts["shell-temp-only"]["output"].startswith("exit_code=7\n")
    proof = json.loads((root / "verified-structured-build").read_text())
    assert proof["before"]["exit_code"] != 0 and proof["after"]["exit_code"] == 0
    assert proof["before"]["candidate_version"] != proof["after"]["candidate_version"]
    loaded = json.loads((root / "verified-go-plugin").read_bytes())
    assert loaded["plugin"]["mode"] == "plugin" and loaded["ordinary"]["mode"] == "default"
    assert loaded["plugin"]["candidate_version"] == loaded["ordinary"]["candidate_version"]
    assert "PLUGIN_CAPACITY=21" in loaded["loader"] and not list((root / "p").rglob("*.so"))
    print("Verified fresh private Go plugin, distinct default-mode failure, and actual plugin.Open + Lookup invocation.")
    print("Structured file search, versioned patch, stale-write rejection and actual red/green builds passed.")
    print("Verified isolated writes and signed candidate; both host markers are intact.")
