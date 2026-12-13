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

agent, driver, mock, scratch = (Path(value).resolve() for value in sys.argv[1:5])
model_case = sys.argv[5] if len(sys.argv) > 5 else "default"
basalt_model = "qwen3.8-flash-next-basalt"
strata_model = "qwen3.8-flash-next"
stored_model = "fixture-stored-remote-model"
stored_window = 98304
# Leave the default environment empty. The remote case uses a known local alias to catch catalog leaks.
upstream, override, expected_model, catalog_window = {
    "default": (None, None, basalt_model, 262144),
    "strata": ("http://127.0.0.1:8081/v1", None, strata_model, 131072),
    "remote": ("https://models.example.invalid:8082/v1", basalt_model, basalt_model, None),
    "override": ("http://127.0.0.1:8082/v1", "fixture-custom-model", "fixture-custom-model", None),
    "stored-remote": (None, None, stored_model, None),
    "stored-legacy-override": ("http://127.0.0.1:8081/v1", strata_model, strata_model, 131072),
}[model_case]
root = scratch / uuid.uuid4().hex[:12]
profile = root / "profile"
plugins = root / "plugins"
profile.mkdir(parents=True)
service_file = profile / "model-services.json"
use_stored_service = model_case in ("stored-remote", "stored-legacy-override")
if use_stored_service:
    services = {"version":1, "defaultId":"fixture-remote", "profiles":[
        {"id":"basalt", "name":"Basalt", "baseUrl":"http://127.0.0.1:8082/v1", "model":basalt_model,
         "apiKeyEnv":"", "contextWindow":0},
        {"id":"strata", "name":"Strata", "baseUrl":"http://127.0.0.1:8081/v1", "model":strata_model,
         "apiKeyEnv":"", "contextWindow":0},
        {"id":"fixture-remote", "name":"Fixture Remote", "baseUrl":"https://models.example.invalid/v1",
         "model":stored_model, "apiKeyEnv":"", "contextWindow":stored_window},
    ]}
    service_file.write_text(json.dumps(services), encoding="utf-8")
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
if os.getenv("AGENT_NATIVE_WORKFLOW") or os.getenv("AGENT_DIRECT_WORKFLOW"):
    (root / "p/Service/parcel_test.go").write_bytes(
        b'package parcel\nimport "testing"\nfunc TestCapacity(t *testing.T) { if Capacity()!=7 { t.Fatal("expected seven") } }\n')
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
if os.getenv("AGENT_DIRECT_WORKFLOW"):
    sessions = []
(profile / "sessions.json").write_text(json.dumps({"version":1,"selected":{},"sessions":sessions}))
env = {**os.environ,"AGENTAPP_DATA_DIR":str(profile),"AGENTAPP_CODEX_EXE":str(mock),
       "AGENT_PROTOCOL_DIR":str(root),"AGENT_PROTOCOL_PYTHON":sys.executable,
       "AGENT_PROTOCOL_SCRIPT":str(Path(__file__).resolve().with_name("ExecutionProtocolServer.py")),
       "AGENTAPP_PYTHON":sys.executable,"QT_QPA_PLATFORM":"offscreen"}
rea_case = env.get("AGENT_DIRECT_WORKFLOW") in ("rea", "rea-runtime")
rea_dispatch = env.get("AGENT_PROTOCOL_CASE") == "rea-dispatch"
if rea_case or rea_dispatch:
    import ReaInspection
    ReaInspection.prepare(root, env, agent)
# The real relay can probe /health on startup. Give it the offline-service path before DNS or connect.
network_fixture = root / "offline-network"
network_fixture.mkdir()
(network_fixture / "sitecustomize.py").write_text('''import json
from pathlib import Path
import sys

if Path(sys.argv[0]).name == "budget_guard.py":
    log = Path(__file__).resolve().parent / "relay-sockets.jsonl"
    log.touch()
    def offline(event, args):
        if event == "socket.getaddrinfo":
            host, port = args[:2]
        elif event == "socket.connect":
            host, port = args[1][:2]
        else:
            return
        if host not in ("127.0.0.1", "localhost", "::1") or str(port) in ("8081", "8082"):
            with log.open("a", encoding="utf-8") as output:
                print(json.dumps({"host":host, "port":port, "event":event}), file=output)
            raise ConnectionRefusedError("Offline native protocol fixture")
    sys.addaudithook(offline)
''', encoding="utf-8")
env["PYTHONPATH"] = os.pathsep.join(filter(None, (str(network_fixture), env.get("PYTHONPATH"))))
for key, value in (("AGENTAPP_QWEN_BASE_URL", upstream), ("AGENTAPP_QWEN_MODEL", override)):
    if value is None:
        env.pop(key, None)
    else:
        env[key] = value
if (not rea_case and (sys.platform == "darwin" or sys.platform.startswith("linux"))
        and env.get("AGENT_PROTOCOL_CASE") != "native-review" and not os.path.lexists(agent.parent / "codex-runtime")):
    # Launch as a desktop client with the CLI installed by Codex's Unix installer, outside PATH.
    # A packaged app must keep the explicit mock above so the offline test never starts its real CLI.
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
attempts = [json.loads(line) for line in (network_fixture / "relay-sockets.jsonl").read_text().splitlines()]
if use_stored_service:
    # A one-launch environment override must preserve the user's selection for the next process.
    saved = json.loads(service_file.read_bytes())
    assert saved["defaultId"] == "fixture-remote", saved["defaultId"]
    selected, = [row for row in saved["profiles"] if row["id"] == saved["defaultId"]]
    assert (selected["baseUrl"], selected["model"], selected["contextWindow"]) == (
        "https://models.example.invalid/v1", stored_model, stored_window), selected

# Validate what the real adapter sent. Keep tool credentials and conversation bodies out of this trace.
rows = [json.loads(line) for line in (root / "instruction-trace.jsonl").read_text(encoding="utf-8").splitlines()]
stored = {s["id"]: s for s in json.loads((profile / "sessions.json").read_bytes())["sessions"]}
if os.getenv("AGENT_DIRECT_WORKFLOW"):
    main, = [s for s in stored.values() if s["projectId"] == "p"]
    record, = (profile / "session-work").glob("*.json")
    work = json.loads(record.read_bytes())
    assert work["actor"] == main["id"] and work["thread"] == main["threadId"]
    turns = [r for r in rows if r["method"] == "turn/start"]
    if rea_case:
        ReaInspection.verify(profile, main, work, turns)
        raise SystemExit(0)
    assert work["completed"] and work["workflow"]["mode"] == "debug"
    assert "return 7" in (root / "p/Service/parcel.go").read_text()
    assert "return 42" in (root / "p/Service/extension/helper.go").read_text()
    assert len(turns) == 6 and not any(t["automatic"] for t in turns)
    assert all("session_work" not in t["context"] for t in turns)
    assert not turns[-1]["binding"]
    assert turns[1]["binding"] == turns[2]["binding"]
    assert turns[3]["binding"] == turns[4]["binding"] == {"number":work["number"],"id":work["id"]}
    assert len({t["binding"]["number"] for t in turns[:5]}) == 3
    raise SystemExit(0)
projects_by_id = {p["id"]: p for p in projects}
if rea_dispatch:
    assigned, = [r for path in filesystem_path(profile / "project-tool-runs").glob("*/*.json")
                 if (r := json.loads(path.read_bytes()))["id"] == "rea-assigned"]
    assert (assigned["session"], assigned["ticketNumber"], assigned["ticketRevision"], assigned["status"]) == (
        "a", 1, 2, "completed"), assigned
    assert json.loads(assigned["output"])["items"] == ["ExampleExport"]
    print("Verified assigned REA receipt on worker a, ticket 1 revision 2")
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
        assert row["model"] == expected_model, (model_case, row["method"], actor, row["model"])
        assert not row["has_base"], f"{actor} overrides Codex's selected base instructions"
        # Project q supplies its own catalog. Delegated agents use the effective Codex configuration.
        if child or project["id"] == "q" or not prompt_source.is_file() or catalog_window is None:
            assert row["catalog"] is None, (actor, row["catalog"])
            if model_case == "stored-remote":
                assert row["window"] == stored_window, (model_case, actor, row["window"])
            else:
                window = catalog_window if model_case == "default" and project["id"] != "q" else None
                assert row["window"] == window, (model_case, actor, row["window"])
        else:
            catalog_path = Path(row["catalog"])
            assert catalog_path.parent == profile and catalog_path.is_file()
            model, = json.loads(catalog_path.read_bytes())["models"]
            assert model["slug"] == expected_model, (model_case, model["slug"])
            assert model["context_window"] == model["max_context_window"] == catalog_window, (model_case, model["context_window"])
            assert "apply_patch_tool_type" not in model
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
    selected_models = [value for value in (row["model"], row["mode_model"]) if value is not None]
    assert all(value == expected_model for value in selected_models), (model_case, actor, selected_models)
    if model_case == "default" or use_stored_service:
        assert row["model"] == expected_model, (actor, "turn/start.model", row["model"])
    if actor == "b":  # This saved session resumed thread-b before its first turn.
        assert selected_models, (model_case, actor, "turn/start omitted the model")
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

saved_methods = [r["method"] for r in rows if r["thread"] == "thread-b"]
assert saved_methods and saved_methods[0] == "thread/resume" and "turn/start" in saved_methods[1:], saved_methods
assert any(r["method"] == "thread/start" and r["thread"] == "thread-a" for r in rows)
assert child_prompts and all(s != instructions["a"] for s in child_prompts), "Child inherited primary-agent policy"
policy = json.loads((profile / "budget/sessions.json").read_bytes())
registry = policy["agents"]
if model_case in ("default", "strata"):
    for agent_row in registry.values():
        expected_target = {"project_lead": 0, "component_lead": 0, "read": 8192,
                           "test": 16384, "guardian": 32768}[agent_row["role"]]
        assert agent_row["target"] == expected_target, (model_case, agent_row["role"], agent_row["target"])
if model_case == "default":
    assert any((a["host"], a["port"]) == ("127.0.0.1", 8082) for a in attempts), (model_case, attempts)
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
    coordinator = role == "project_lead" and len(policy["projectSessions"][project["id"]]) > 1
    expected_policy = ("read-only", "never") if role == "read" or coordinator else ("workspace-write", "on-request")
    assert (facts["sandbox"], facts["approval_policy"]) == expected_policy, (actor, role, expected_policy)
guardian = registry["guardian/b"]
assert guardian["parentAgent"] == "b" and guardian["pinnedContext"] == {
    **registry["b"]["pinnedContext"], "agent_id": "guardian/b", "agent_role": "guardian"}
print("Verified primary/child instruction layers, scoped config and per-turn project assignments.")
if mode := os.getenv("AGENT_NATIVE_WORKFLOW"):
    record = json.loads((profile / "collaborations/1.json").read_bytes())
    state = record["workflow"]
    assert state["mode"] == mode and state["stage"] == "ready"
    assert state["build"]["mode"] == "test" and state["build"]["reused"] is False
    assert [row["action"] for row in record["events"]] == ["create","accept","deliver","sign"]
    if mode == "spec":
        assert state["archived"] and len(record["publishedSpecs"]) == 1 and state["items"][0]["verification"]["mode"] == "test"
    else:
        assert state["failure"]["mode"] == "test" and state["failure"]["exit_code"] != 0
    print("Verified native workflow", mode, "on the real MCP and isolated Go toolchain")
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
    fixed, stale = receipts["fix-source"], receipts["reject-stale-source"]
    assert fixed["status"] == "completed" and stale["status"] == "failed"
    assert json.loads(stale["output"])["code"] == "VERSION_CHANGED", stale
    source = (root / "p" / proof["path"]).read_bytes()
    assert b"return 7" in source and b"unknownCapacity" not in source
    assert hashlib.sha256(source).hexdigest() == json.loads(fixed["output"])["version"]
    loaded = json.loads((root / "verified-go-plugin").read_bytes())
    assert loaded["plugin"]["mode"] == "plugin" and loaded["ordinary"]["mode"] == "default"
    assert loaded["plugin"]["candidate_version"] == loaded["ordinary"]["candidate_version"]
    assert "PLUGIN_CAPACITY=21" in loaded["loader"] and not list((root / "p").rglob("*.so"))
    print("Verified fresh private Go plugin, distinct default-mode failure, and actual plugin.Open + Lookup invocation.")
    print("Structured file search, versioned patch, stale-write rejection and actual red/green builds passed.")
    print("Verified isolated writes and signed candidate; both host markers are intact.")
