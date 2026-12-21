"""Run the real desktop, shared project execution gate, and native Qt tools against a bounded local protocol fixture."""
import hashlib
import json
import os
import platform
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
from TestPluginFixture import temporary_plugins
from TestModelFixture import write_model
import SessionTaskFixture
from TicketSandboxFixture import filesystem_path, native_path

agent, driver, mock, scratch = (Path(value).resolve() for value in sys.argv[1:5])
model_case = sys.argv[5] if len(sys.argv) > 5 else "default"
basalt_model = "qwen3.8-flash-next-basalt"
strata_model = "qwen3.8-flash-next"
stored_model = "fixture-stored-remote-model"
stored_window = 98304
# The remote case deliberately uses a known local alias to catch catalog leaks.
upstream, expected_model, expected_window = {
    "default": (None, basalt_model, None),
    "strata": ("http://127.0.0.1:8081/v1", strata_model, None),
    "remote": ("https://models.example.invalid:8082/v1", basalt_model, 131072),
    "override": ("http://127.0.0.1:8082/v1", "fixture-custom-model", None),
    "stored-remote": ("https://models.example.invalid/v1", stored_model, stored_window),
    "stored-env-interference": ("https://models.example.invalid/v1", stored_model, stored_window),
}[model_case]
managed_command = os.getenv("AGENT_DIRECT_WORKFLOW") == "managed-command"
missing_fact = os.getenv("AGENT_MISSING_FACT") if os.getenv("AGENT_DIRECT_WORKFLOW") == "acceptance" else None
verification_direct = os.getenv("AGENT_DIRECT_WORKFLOW") == "verify"
read_only = os.getenv("AGENT_DIRECT_WORKFLOW") == "read-only"
mixed_question = os.getenv("AGENT_DIRECT_WORKFLOW") == "mixed-question"
verification_ticket = os.getenv("AGENT_PROTOCOL_CASE") == "verification-ticket"
native_skills = os.getenv("AGENT_PROTOCOL_CASE") == "native-skills"
history_pages = os.getenv("AGENT_PROTOCOL_CASE") == "history-pages"
additional_directories = os.getenv("AGENT_DIRECT_WORKFLOW") == "additional-directories"
coordinator_output = os.getenv("AGENT_DIRECT_WORKFLOW") == "coordinator-output"
direct_resume = os.getenv("AGENT_DIRECT_WORKFLOW") == "resume"
requirement_context = os.getenv("AGENT_DIRECT_WORKFLOW") == "requirements"
requirement_dispatch = os.getenv("AGENT_PROTOCOL_CASE") == "requirement-dispatch"
requirement_recovery = os.getenv("AGENT_PROTOCOL_CASE") == "requirement-recovery"
rea_case = os.getenv("AGENT_DIRECT_WORKFLOW") in ("rea", "rea-runtime")
rea_dispatch = os.getenv("AGENT_PROTOCOL_CASE") == "rea-dispatch"
trace_tools = managed_command or os.getenv("AGENT_DIRECT_WORKFLOW") == "rea-runtime"
if (native_skills or managed_command or missing_fact or read_only or mixed_question or verification_direct or verification_ticket or history_pages or rea_case or rea_dispatch or direct_resume or additional_directories
        or requirement_context or requirement_dispatch or requirement_recovery or coordinator_output):
    scratch.mkdir(parents=True, exist_ok=True)
    # Python must also delete deeply nested tool receipts on Windows. Keep
    # ordinary native paths for the host, Qt and WSL.
    tool_fixture = managed_command or rea_case or rea_dispatch or coordinator_output
    fixture = tempfile.TemporaryDirectory(dir=filesystem_path(scratch) if tool_fixture else scratch)
    root = native_path(fixture.name) if tool_fixture else Path(fixture.name)
    plugins = root / "plugins"
else:
    root = scratch / uuid.uuid4().hex[:12]
    plugins = temporary_plugins(root)
profile = root / "profile"
outputs = {"p": root / "p/Output", "q": root / "external reports"}
if additional_directories or coordinator_output:
    outputs["p"] = root / "lead reports"
external_access = model_case == "strata"  # Exercise both policies for q with the same external folder.
mapped_parent = os.getenv("AGENTAPP_TEST_MAPPED_OUTPUT") if model_case in ("strata","remote") or additional_directories else None
if mapped_parent:
    # Keep the drive letter. resolve() would replace it with the underlying UNC.
    import ctypes
    assert os.name == "nt" and Path(mapped_parent).is_absolute() and len(Path(mapped_parent).drive) == 2
    assert ctypes.windll.kernel32.GetDriveTypeW(Path(mapped_parent).anchor) == 4
    mapped_fixture = tempfile.TemporaryDirectory(prefix="protocol-", dir=mapped_parent)
    outputs["q"] = Path(mapped_fixture.name) / "交付 文件" / "报告"
profile.mkdir(parents=True)
service_file = profile / "model-services.json"
use_stored_service = model_case.startswith("stored-")
if upstream:
    write_model(profile, upstream, expected_model, context_window=expected_window or 0,
                profile_id="fixture-remote" if use_stored_service else model_case)
shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module", ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
if history_pages or native_skills or missing_fact=="slot":
    shutil.copytree(agent.parent / "Logic/View", plugins / "Logic/View", ignore=shutil.ignore_patterns("*.pdb","*.lib"))
else:
    (plugins / "Logic/View").mkdir()
shutil.copy2(driver, plugins / "Logic/View")
projects = []
for pid in ("p","q"):
    work = root / pid
    work.mkdir()
    (work / "proof.txt").write_text(f"proof from fixture {pid}", encoding="utf-8")
    projects.append({"id":pid,"name":"Project " + pid.upper(),"path":work.as_posix()})
    if pid == "q" or additional_directories or coordinator_output:
        projects[-1]["outputDirectory"] = outputs[pid].as_posix()
panel_extra = root / "panel-extra" if model_case == "strata" else None
if panel_extra:
    panel_extra.mkdir()
    projects[0]["additionalDirectories"] = [panel_extra.as_posix()]
if os.getenv("AGENT_VERIFY_ISOLATED_EXEC")=="1":
    (root / "p/组合e\u0301.txt").write_text("中文候选\n",encoding="utf-8")
(root / "p/Common").mkdir()
(root / "p/Service").mkdir()
if verification_direct or verification_ticket or managed_command:
    from VerificationOnly import seed
    seed(root)
if verification_ticket:
    (root / "p/Service/page.txt").write_bytes(b"".join(f"fixture row {i} ".ljust(450,"x").encode()+b"\n" for i in range(50)))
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
(profile / "projects.json").write_text(json.dumps({"version":1,"activeProject":"p","executionMode":"serial","projects":projects}))
sessions = [{"id":actor,"projectId":project,"name":"Session " + actor,
             "parentSessionId":str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"),project)),
             "responsibility":"Session " + actor,"relativeDirectories":["."],"threadId":"thread-b" if actor == "b" else "",
             "approvalMode":"full-access" if actor == "q-worker" and external_access else
                            "auto-review" if actor == "b" else "ask"}
            for project, actor in (("p","a"),("p","b"),("q","q-worker"))]
if native_skills or missing_fact=="slot":
    for folder, name in (("old","guide"),("blocked","disabled"),("one","clash"),("two","clash")):
        path = root/"p"/folder/"SKILL.md"
        path.parent.mkdir(parents=True)
        path.write_text(f"---\nname: {name}\ndescription: Fixture\n---\nPrivate skill body.\n", encoding="utf-8")
if requirement_recovery:
    # Give the newly dispatched component its own workspace, distinguishable from its sibling at thread/start.
    sessions[0].update(relativeDirectory="Service",relativeDirectories=["Service"])
if native_skills or os.getenv("AGENT_DIRECT_WORKFLOW"):
    sessions = []
(profile / "sessions.json").write_text(json.dumps({"version":1,"selected":{"p":"b"} if history_pages else {},"sessions":sessions}))
env = {**os.environ,"AGENTAPP_DATA_DIR":str(profile),"AGENTAPP_CODEX_EXE":str(mock),
       "AGENT_PROTOCOL_DIR":str(root),"AGENT_PROTOCOL_PYTHON":sys.executable,
       "AGENT_PROTOCOL_SCRIPT":str(Path(__file__).resolve().with_name("ExecutionProtocolServer.py")),
       "AGENTAPP_PYTHON":sys.executable,"QT_QPA_PLATFORM":"offscreen"}
if additional_directories:
    second = (Path(mapped_fixture.name) if mapped_parent else root) / "附加 工作目录"
    for path, proof in ((root / "extra", "first"), (second, "second")):
        path.mkdir()
        (path / "proof.txt").write_bytes(proof.encode())
    env["AGENT_SECOND_ROOT"] = str(second)
output_routing = model_case == "default" and not any(env.get(key) for key in (
    "AGENT_PROTOCOL_CASE", "AGENT_DIRECT_WORKFLOW", "AGENT_NATIVE_WORKFLOW", "AGENT_VERIFY_ISOLATED_EXEC"))
def draft_task(draft_id):
    key = json.dumps(["p","b","thread-b",draft_id], separators=(",",":"))
    return hashlib.sha256(key.encode()).hexdigest()


def bind_prior(data, bindings):
    registry = data / "sessions.json"
    index = json.loads(registry.read_bytes())
    owner, = [s for s in index["sessions"] if s["id"]=="b"]
    assert owner["threadId"]=="thread-b"
    SessionTaskFixture.bind(data,owner,bindings)


if output_routing:
    env["AGENT_PROTOCOL_CASE"] = "output-routing"
    # Resume a native thread with two failed turns and no in-memory output binding.
    prompts = ("我要你出完整的策划案，用html格式，方便我能看懂你逆向出来成果，你可以把我当作一个策划", "刚出错了，你继续")
    history = [{"id":f"prior-{i}", "status":"failed",
                "error":{"message":"Incomplete response returned, reason: max_output_tokens"},
                "items":[{"type":"userMessage", "id":f"prior-user-{i}", "content":[{"type":"text","text":prompt}]}]}
               for i, prompt in enumerate(prompts)]
    prior_task = draft_task(str(uuid.uuid4()))
    bind_prior(profile,{row["id"]:prior_task for row in history})
    (root / "thread-b.json").write_text(json.dumps(history), encoding="utf-8")
elif not history_pages and any(s["threadId"] == "thread-b" for s in sessions):
    # A session reference alone does not create a persisted native thread.
    (root / "thread-b.json").write_text("[]", encoding="utf-8")
if trace_tools:
    import ExecutionStages
    temporary = root / "command-temp"
    temporary.mkdir()
    env.update(TEMP=str(temporary), TMP=str(temporary), TMPDIR=str(temporary), AGENTAPP_TOOL_TRACE="1")
if rea_case or rea_dispatch:
    import ReaInspection
    ReaInspection.prepare(root, env, agent)
# The real relay can probe /health on startup. Give it the offline-service path before DNS or connect.
network_fixture = root / "offline-network"
network_fixture.mkdir()
(network_fixture / "sitecustomize.py").write_text('''import json
import os
from pathlib import Path
import sys

if Path(sys.argv[0]).name == "budget_guard.py":
    assert sys.flags.isolated and sys.flags.no_site
    assert not any(k.startswith("AGENTAPP_") or k == "PYTHONPATH" for k in os.environ)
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
env.pop("PYTHONPATH", None)
env.pop("AGENT_PROTOCOL_PROFILE", None)
env["AGENT_TEST_RELAY_HOOK"] = str(network_fixture / "sitecustomize.py")
if model_case == "stored-env-interference":
    env.update(AGENTAPP_QWEN_BASE_URL="http://127.0.0.1:8081/v1", AGENTAPP_QWEN_MODEL=strata_model,
               CODEX_HOME=str(root / "untrusted-codex"), CODEX_SQLITE_HOME=str(root / "untrusted-db"),
               CODEX_EXEC_SERVER_NOISE_ENVIRONMENT_ID="invalid", GAMESPROUT_CODEX_QUEUE_MODE="auto")
else:
    env.pop("AGENTAPP_QWEN_BASE_URL", None)
    env.pop("AGENTAPP_QWEN_MODEL", None)
assert mock.is_file() and mock.stem == "AgentExecutionProtocolHost", mock
print("Execution protocol fixture:", root, flush=True)
if history_pages:
    report = root / "p/early-report.md"
    report.write_text("Earlier native report",encoding="utf-8")
    history = [dict(id=f"page-{i}", status="completed", startedAt=1700000000+i, completedAt=1700000001+i, items=[
        dict(type="userMessage", id="user", content=[dict(type="text", text=f"question-{i}")]),
        dict(type="agentMessage", phase="commentary", id="note", text=f"progress-{i}"),
        dict(type="agentMessage", id="answer", text=f"answer-{i}" if i else f"Report: `{report}`")])
        for i in (*range(4), *range(3,53))]  # turn 3 overlaps the two header pages
    # Only available through the native earlier page. No live command ledger
    # is seeded, and the output must remain literal even when it looks like HTML.
    history[0]["items"].insert(-1, dict(
        type="commandExecution", id="early-command", command="git diff --exit-code -- sample.txt",
        cwd=str(root / "p"), status="failed", exitCode=1,
        aggregatedOutput="-old <line>\n+new & final"))
    # The last visible turn B must not hide the only native claim for A.
    for row in history:
        row["clientTurnId"] = "grant-" + row["id"]
        if row["id"] in ("page-1", "page-51"):
            # Keep the actual partial answer. The failure is an additional
            # native turn fact, including on a page fetched after opening.
            row.update(status="failed", error={"message": "Transport unavailable " + row["id"]})
    snapshot = json.loads((profile/"sessions.json").read_bytes())
    owner, = [s for s in snapshot["sessions"] if s["id"]=="b"]
    variant = os.getenv("AGENT_HISTORY_VARIANT","normal")
    if variant == "changed-head":
        history[3]["clientTurnId"] = "different-at-boundary"
    if variant == "conflict":
        history[1]["clientTurnId"] = "grant-page-51"
    draft_id = str(uuid.uuid4())
    pending_key = draft_task(draft_id)
    pending_id = "grant-page-1" if variant=="older" else "grant-page-51"
    owner.update(taskThread="thread-b",pendingTasks={pending_id:pending_key})
    owner["drafts"] = [dict(id=draft_id,threadId="thread-b",text=pending_id.replace("grant-page-","question-"),submissionId=pending_id,skills=[],skillSpans=[])]
    if variant=="older":
        skills = []
        for name in ("alpha","beta"):
            path = root/"p"/name/"SKILL.md"
            path.parent.mkdir()
            path.write_text(f"---\nname: {name}\ndescription: Fixture\n---\n",encoding="utf-8")
            skills.append(dict(project="p",session="b",thread="thread-b",cwd=(root/"p").as_posix(),name=name,
                               path=path.as_posix(),fingerprint=hashlib.sha256(path.read_bytes()).hexdigest()))
        matching, = owner["drafts"]
        text="question-1 $alpha $beta $alpha"
        matching["text"]=history[1]["items"][0]["content"][0]["text"]=text
        spans=[dict(start=pos,text=word) for pos,word in ((text.index("$alpha"),"$alpha"),
               (text.index("$beta"),"$beta"),(text.rindex("$alpha"),"$alpha"))]
        remaining = [dict(matching,id=str(uuid.uuid4()),submissionId="",skills=order,skillSpans=spans[i:i+2])
                     for i,order in enumerate((skills,skills[::-1]))]
        owner["drafts"] = [remaining[0],matching,remaining[1]]
    (profile/"sessions.json").write_text(json.dumps(snapshot),encoding="utf-8")
    (root / "thread-b.json").write_text(json.dumps(history),encoding="utf-8")


def diagnostic():
    paths = (root / "methods.log", root / "protocol-failure", root / "isolation-stages.jsonl",
             profile / "collaboration-dispatch.json")
    return "\n".join(f"{p.name}: {p.read_text(encoding='utf-8',errors='replace')[-3000:]}"
                     for p in paths if p.is_file())


if history_pages:
    from NativeQueueFixture import message_id
    stale = "unconfirmed input"
    pending = {"thread-b":dict(id="before-crash",input=[dict(type="text",text=stale)],
                   clientUserMessageId=message_id("b","thread-b",stale,str(uuid.uuid4())))}
    queue_file = root / "peer-queue.json"
    queue_file.write_text(json.dumps(pending),encoding="utf-8")
    gate = root / "peer-auto-start"
    gate.touch()
    denied = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root, env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,timeout=80)
    assert denied.returncode==0 and b"Verified blocked queue" in denied.stdout, (denied.stdout[-2000:], diagnostic())
    methods = (root/"methods.log").read_text().splitlines()
    assert "thread/queue/list" in methods and not set(methods).intersection({
        "thread/resume","thread/start","thread/queue/start","thread/queue/delete","turn/start"}),methods
    assert json.loads(queue_file.read_bytes())==pending
    gate.unlink()
if requirement_recovery:
    missing = root / "missing"
    for phase, data in (("seed", profile), ("missing", missing), ("restore", profile)):
        if phase == "missing":
            shutil.copytree(profile, missing)
            (proof,) = [path for path in (missing / "native-spec-bindings").glob("*.json")
                        if json.loads(path.read_bytes()).get("turn") == "frozen-turn"]
            binding = json.loads(proof.read_bytes())
            assert binding["revision"] == 1 and binding["project"] == "p"
            native = json.loads((root / (binding["thread"] + ".json")).read_bytes())
            assert len(native) == 1 and native[0]["status"] == "inProgress"
            proof.unlink()
        result = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root, capture_output=True,
                                env=dict(env, AGENTAPP_DATA_DIR=str(data), AGENT_PROTOCOL_PROFILE=str(data), AGENT_SPEC_PHASE=phase), timeout=50)
        text = (result.stdout + result.stderr).decode("utf-8", "replace")
        if result.returncode or "Verified project execution protocol" not in text:
            raise SystemExit(f"{phase}: host exit {result.returncode:#x}\n{text[-3200:]}")
        assert (root / "spec-starts").read_text().splitlines() == ["seed"], "Recovery restarted inference"
        tickets = list((data / "collaborations").glob("*.json"))
        if phase == "restore":
            (ticket,) = tickets
            order = json.loads(ticket.read_bytes())
            assert order["origin"]["thread"] == binding["thread"] and order["origin"]["turn"] == binding["turn"]
            assert order["requester"] == binding["actor"] and order["workflow"]["specRevision"] == 1
            assert [e["action"] for e in order["events"]].count("create") == 1
        else:
            assert not tickets, phase
    fixture.cleanup()
    print("Verified in-progress first dispatch across host restart with and without frozen source proof")
    raise SystemExit(0)
if output_routing:
    # A separate native host stages the prefix and is explicitly interrupted.
    # The second process must recover from private data, never from a model echo.
    seed_log = root / "seed-host.log"
    with seed_log.open("wb") as output:
        seed = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root,
                              env={**env,"AGENT_OUTPUT_SEED":"1"},stdout=output,stderr=subprocess.STDOUT,timeout=40)
    report = seed_log.read_text(encoding="utf-8",errors="replace")
    assert not seed.returncode and "Verified interrupted document checkpoint" in report, report[-4000:]
    checkpoint, = (profile / "output-drafts").glob("*.json")
    assert json.loads(checkpoint.read_bytes())["text"] == "<p>恢复"
    assert not (root / "p/Output/restored.html").exists()
    trace = (root / "instruction-trace.jsonl").rename(root / "seed-trace.jsonl")
    seed_turn, = [r for line in trace.read_text(encoding="utf-8").splitlines()
                  if (r := json.loads(line))["method"] == "turn/start"]
    history.append({"id":(root / "seed-staged").read_text(encoding="utf-8"), "status":"interrupted",
                    "items":[{"type":"userMessage","id":"seed-user","content":[{"type":"text","text":"继续"}]}]})
    def receipt(label, final, result):
        from NativeToolsFixture import native_item
        return native_item(label, "create_file", {"path":"@output/restored.html","part":2 if final else 1,"final":final},
                           json.dumps(result))

    history[-1]["items"].append(receipt("saved-prefix",False,
                                      {"ok":True,"staged":True,"path":"@output/restored.html","next_part":2}))
    # A failed final call followed by a native "completed" must not erase the
    # interrupted prefix or present the document as complete after a restart.
    rejected = {"id":"rejected-final","status":"completed","items":[
        {"type":"userMessage","id":"retry-user","content":[{"type":"text","text":"继续"}]},
        receipt("rejected", True, {"ok":False,"code":"OUTPUT_PART_ORDER"})]}
    assert seed_turn["task_id"]==prior_task
    index = json.loads((profile / "sessions.json").read_bytes())
    active, = [s for s in index["sessions"] if s["id"]=="b"]
    assert SessionTaskFixture.bindings(profile, active)[history[-1]["id"]]==prior_task
    bind_prior(profile,{**SessionTaskFixture.bindings(profile, active),"rejected-final":prior_task})
    (root / "thread-b.json").write_text(json.dumps([*history,rejected]),encoding="utf-8")
    saved_draft = checkpoint.read_bytes()
    saved_settings = {file:file.read_bytes() for file in (profile / "projects.json",profile / "sessions.json")}
    destination = root / "p/Output/restored.html"
    for condition in ("destination", "approval", "roots", "occupied"):
        if condition == "occupied":
            destination.parent.mkdir(exist_ok=True)
            destination.write_bytes(b"published elsewhere")
        else:
            field = "projects" if condition == "destination" else "sessions"
            settings = profile / (field + ".json")
            changed = json.loads(saved_settings[settings])
            actor = "p" if field == "projects" else "b"
            row, = [entry for entry in changed[field] if entry["id"] == actor]
            if condition == "destination":
                row["outputDirectory"] = (root / "p/Another").as_posix()
            elif condition == "approval":
                row["approvalMode"] = "ask"
            else:
                row.update(relativeDirectory="Service",relativeDirectories=["Service"])
            settings.write_text(json.dumps(changed),encoding="utf-8")
        attempt = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root,
                                 env={**env,"AGENT_OUTPUT_REFUSAL":condition},
                                 stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30)
        report = attempt.stdout.decode("utf-8",errors="replace")
        assert not attempt.returncode and "Verified local draft refusal" in report, (condition, report[-4000:])
        refused = (root / "instruction-trace.jsonl").rename(root / (condition + "-trace.jsonl"))
        assert not any(json.loads(line)["method"] == "turn/start"
                       for line in refused.read_text(encoding="utf-8").splitlines()), condition
        assert checkpoint.read_bytes() == saved_draft and not (root / "p/Another/restored.html").exists()
        if condition == "occupied":
            assert destination.read_bytes() == b"published elsewhere"
            destination.unlink()
        else:
            assert not destination.exists()
        for settings, original in saved_settings.items():
            settings.write_bytes(original)
    (root / "thread-b.json").write_text(json.dumps(history),encoding="utf-8")
if mixed_question:
    (root/"p/main.cpp").write_bytes(b"int answer = 1;\n")
    (root/"p/src").mkdir(exist_ok=True)
    for source in ("a.py","src/User.cpp","a.js"):
        (root/"p"/source).write_bytes(b"1\n")
    (root/"p/diagnostic.txt").write_bytes(b"reason: expected two\n")
    run = subprocess.run([str(agent),f"--plugin-dir={plugins}"],cwd=root,env=env,timeout=80,
                         stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
    assert run.returncode==0 and b"Verified mixed question authority" in run.stdout, (
        run.stdout[-2400:].decode(errors="replace"),diagnostic())
    assert (root/"p/main.cpp").read_bytes()==b"int answer = 4;\n"
    assert (root/"p/diagnostic.txt").read_bytes()==b"reason: expected two\n"
    for filename in ("result.md","second.md","third.md"):
        assert (outputs["p"]/filename).read_bytes()==b"Verified\n"
    assert not (outputs["p"]/"wrong.md").exists() and not (root/"p/forbidden.txt").exists()
    starts = [r for r in map(json.loads,(root/"peer-queue.jsonl").read_bytes().splitlines())
              if r["method"]=="thread/queue/start"]
    assert len(starts)==len({r["id"] for r in starts})==21,starts
    for source in ("a.py","src/User.cpp","a.js"):
        assert (root/"p"/source).read_bytes()==b"2\n",source
    fixture.cleanup()
    sys.exit(0)
if read_only:
    from ReadOnlyContinuation import check
    check(agent,plugins,root,env,diagnostic)
    fixture.cleanup()
    sys.exit(0)
if missing_fact=="slot":
    from SkillSlotRecovery import check
    check(agent,plugins,root,env,diagnostic)
    fixture.cleanup()
    sys.exit(0)
if missing_fact:
    previous = None
    interrupted = missing_fact in ("interruption","interruption-live")
    for phase in (("seed","restore","restore") if interrupted else ("seed","restore")):
        host = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root,
                              env=dict(env,AGENT_ACCEPTANCE_PHASE=phase), timeout=80,
                              stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        assert host.returncode == 0 and b"Verified direct acceptance" in host.stdout, (
            phase, host.stdout[-4000:].decode(errors="replace"), diagnostic())
        saved, = (profile / "session-work").glob("*.json")
        work = json.loads(saved.read_bytes())
        assert work["completed"] is False and work["workflow"]["verificationOnly"] == (missing_fact!="edits")
        assert work["acceptanceFailures"] == {work["turnId"]:work["workflowSummary"]["next"]}
        native, = json.loads((root/(work["thread"]+".json")).read_bytes())
        assert native["status"]=="completed" and native["id"]==work["turnId"] and native["clientTurnId"]
        if interrupted:
            assert "verifyingTurn" not in work and not work["completed"]
            starts = [json.loads(line) for line in (root/"peer-queue.jsonl").read_bytes().splitlines()
                      if json.loads(line)["method"]=="thread/queue/start"]
            assert len(starts)==1 and starts[0]["id"]==native["clientTurnId"], starts
            if phase=="seed":
                snapshot=(root/"verification.in-progress").read_bytes()
                published=json.loads(snapshot)
                assert published["verifyingTurn"]==native["id"] and not published.get("acceptanceFailures")
                for key in ("actor","number","thread","turnId","id"):
                    assert published[key]==work[key],key
                if missing_fact=="interruption":
                    # Restore the exact persisted bytes from the interrupted boundary.
                    saved.write_bytes(snapshot)
                    continue
                # In the live case the public interrupt action itself must persist
                # the verdict. Both subsequent launches see the unmodified data.
            assert "核验中断" in work["acceptanceFailures"][native["id"]]
        if previous:
            assert (work,native)==previous, "Restore resubmitted or replaced the original verdict"
        previous = (work,native)
    if missing_fact=="tests":
        for phase in ("handoff","handoff-restart"):
            trial = subprocess.run([str(agent),f"--plugin-dir={plugins}"],cwd=root,
                                    env=dict(env,AGENT_ACCEPTANCE_PHASE=phase),timeout=80,
                                    stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
            assert not trial.returncode and b"Verified direct acceptance and handoff" in trial.stdout, (
                phase,trial.stdout[-4000:].decode(errors="replace"),diagnostic())
            order, = [json.loads(p.read_bytes()) for p in (profile/"collaborations").glob("*.json")]
            issued, repeated = json.loads((root/"handoff-receipts.json").read_bytes())
            assert issued["number"]==repeated["number"]==order["number"]
            assert not issued["existing_ticket"] and "reuse_reason" not in issued
            assert repeated["existing_ticket"] and repeated["reuse_reason"]=="idempotent"
            source = order["workflow"]["handoff"]
            assert source["dispatchTurn"] != native["id"],source
            assert source==dict(number=work["number"],sourceTurn=native["id"],
                                dispatchTurn=(root/"verified-handoff-lead").read_text())
            attempts = json.loads((root/(work["thread"]+".json")).read_bytes())
            assert [t["id"] for t in attempts]==[native["id"],source["dispatchTurn"]],attempts
            first, check = map(json.loads,(root/"handoff-events.jsonl").read_bytes().splitlines())
            assert first["event"]["number"]==order["number"] and first["event"]["responder"]==order["responder"]
            assert check["turn"]==(root/"verified-handoff-check").read_text()
            proofs = [r for p in filesystem_path(profile/"project-tool-runs").glob("*/*.json")
                      if (r:=json.loads(p.read_bytes()))["id"]=="new-auth-read"]
            assert len(proofs)==1,(phase,[(r.get("turn"),r.get("status"),r.get("thread")) for r in proofs],order["events"])
            proof, = proofs
            assert proof["turn"]==first["turn"] and proof["status"]=="completed",proof
            assert proof["ticketNumber"]==order["number"]!=work["number"] and proof["ticketRevision"]==first["event"]["revision"],proof
            assert proof["session"]==order["responder"] and proof["thread"]==(root/"verified-handoff-worker").read_text()
            assert json.loads(saved.read_bytes())["acceptanceFailures"]==work["acceptanceFailures"]
    fixture.cleanup()
    sys.exit(0)
if verification_direct:
    initial = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root, env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=80)
    assert initial.returncode == 0 and b"Verified project execution protocol" in initial.stdout, (
        initial.stdout[-4000:].decode(errors="replace"), diagnostic())
    first_work, = (profile / "session-work").glob("*.json")
    original = json.loads(first_work.read_bytes())
    assert original["workflow"]["verificationOnly"] is True and not original["completed"]
    env["AGENT_VERIFY_RESUME"] = "1"
log = root / "host.log"
host_timeout = 270 if env.get("AGENT_REA_OFFICIAL") == "1" else 100
if sys.platform=="darwin" and (env.get("AGENT_VERIFY_ISOLATED_EXEC")=="1" or
        env.get("AGENT_DIRECT_WORKFLOW") in ("1","resume","managed-command") or env.get("AGENT_NATIVE_WORKFLOW")):
    host_timeout = 315
started_host = time.monotonic()
try:
    with log.open("wb") as output:
        result = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root, env=env,
                                stdout=output, stderr=subprocess.STDOUT,
                                timeout=host_timeout)
except subprocess.TimeoutExpired:
    raise SystemExit(f"Host deadline {host_timeout}s at {root}\n{diagnostic()}\n"
                     +log.read_text(encoding="utf-8",errors="replace")[-2000:])
finally:
    print(f"Host elapsed {time.monotonic()-started_host:.3f}s of {host_timeout}s",flush=True)
    if trace_tools:
        stages = ExecutionStages.preserve(log)
text = log.read_text(encoding="utf-8", errors="replace")
if result.returncode or "Verified project execution protocol" not in text:
    raise SystemExit(f"Host exit {result.returncode:#x} at {root}\n{text[-4000:]}\n{diagnostic()}")
if trace_tools:
    assert not list(temporary.glob("GameSprout-AgentApp-command-scratch*")), "Unexpected system temp fallback"
    bucket = outputs["p"] / ".agentapp-scratch"
    assert bucket.is_dir() and not list(bucket.iterdir()), ("Unexpected tool scratch or leases", bucket)
    operation = "command" if managed_command else "rea_official" if env.get("AGENT_REA_OFFICIAL") == "1" else "rea"
    ExecutionStages.verify(stages, operation)
attempts = [json.loads(line) for line in (network_fixture / "relay-sockets.jsonl").read_text().splitlines()]
if use_stored_service:
    # A conflicting process environment must affect neither this run nor the saved selection.
    assert not any(a["port"] in (8081, 8082) for a in attempts), attempts
    saved = json.loads(service_file.read_bytes())
    assert saved["defaultId"] == "fixture-remote", saved["defaultId"]
    selected, = [row for row in saved["profiles"] if row["id"] == saved["defaultId"]]
    assert (selected["baseUrl"], selected["model"], selected["contextWindow"]) == (
        "https://models.example.invalid/v1", stored_model, stored_window), selected

# Validate what the real adapter sent. Keep tool credentials and conversation bodies out of this trace.
rows = [json.loads(line) for line in (root / "instruction-trace.jsonl").read_text(encoding="utf-8").splitlines()]
for row in rows:
    if row["method"] in ("thread/start","thread/resume"):
        # Registration survives approval changes. The relay grants execution per turn.
        assert row["shell"] is ((os.name == "nt" or sys.platform=="darwin") and not row.get("ephemeral", False)), row["thread"]
stored = {s["id"]: s for s in json.loads((profile / "sessions.json").read_bytes())["sessions"]}
if native_skills:
    wire = (root/"methods.log").read_text().splitlines()
    initial, reload = [i for i,m in enumerate(wire) if m=="skills/list"]
    assert initial < wire.index("thread/start") < wire.index("thread/queue/add") < reload,wire
    if os.getenv("AGENT_SKILL_MUTATION"):
        assert "thread/queue/start" not in wire and "turn/start" not in wire and wire.count("thread/start")==1,wire
        assert wire.index("thread/queue/delete")>reload and not (profile/"budget/provider-usage.jsonl").exists()
        sequence = [json.loads(line) for line in (root/"peer-queue.jsonl").read_bytes().splitlines()]
        assert [row["method"].removeprefix("thread/queue/") for row in sequence]==["list","add","list","delete"],sequence
        empty, added, checked, deleted = sequence
        assert empty["id"] is None and added["id"] and added["id"]==checked["id"]==deleted["id"],sequence
        assert len({(row["actor"],row["thread"]) for row in sequence})==1,sequence
        assert json.loads((root/"peer-queue.json").read_bytes())=={}
        print("Refused stale queued skill",os.environ["AGENT_SKILL_MUTATION"],flush=True)
        fixture.cleanup()
        raise SystemExit(0)
    assert reload < wire.index("thread/queue/start"),wire
    assert wire.index("thread/start") < wire.index("thread/queue/add") < wire.index("thread/queue/start"),wire
    assert "turn/start" not in wire and wire.count("thread/queue/start")==3 and wire.count("thread/start")==1,wire
    assert [m for m in wire if m in ("thread/turns/list","thread/items/list")] == [
        "thread/turns/list","thread/items/list"],wire
    starts = [i for i,m in enumerate(wire) if m=="thread/queue/start"]
    assert starts[1] < wire.index("thread/turns/list") < starts[2] and wire.count("turn/interrupt")==1,wire
    audit = [json.loads(line) for line in (root/"peer-queue.jsonl").read_bytes().splitlines()]
    added, started, dropped = [[row["id"] for row in audit if row["method"]=="thread/queue/"+op]
                               for op in ("add","start","delete")]
    assert len(set(added))==len(added)==4 and started==[added[0],added[1],added[3]] and dropped==[added[2]],audit
    claims = [json.loads(path.read_bytes()) for path in (profile/"native-spec-bindings").glob("*.json")]
    conflict = {"version":1,"conflict":True}
    assert claims.count(conflict) == 1, claims
    claims.remove(conflict)
    assert len(claims)==2 and {c["submission"] for c in claims}==set(started[:2]),claims
    assert all(c["turn"] and c["turn"] not in {"late-foreign","late-conflict","unrelated-start","later-other-grant"}
               for c in claims),claims
    assert len({c["requestHash"] for c in claims})==1,claims
    assert len({r["actor"] for r in audit})==len({r["thread"] for r in audit})==1
    assert json.loads((root/"peer-queue.json").read_bytes())=={}
    assert [r["label"] for r in rows if r["method"]=="turn/start"]==["picked","plain"]
    assert not (profile/"budget/provider-usage.jsonl").exists()
    assert not list((profile/"agent-history").glob("*"))
    print("Verified cold skill selection, lost reply, exact turn and input recovery, and refusal of tampered input.")
    raise SystemExit(0)
if history_pages or verification_direct or verification_ticket:
    # The startup /health probe is rejected by the hook before a socket can connect.
    assert all(a == {"host":"127.0.0.1","port":8082,"event":"socket.getaddrinfo"} for a in attempts), attempts
if history_pages:
    assert json.loads(queue_file.read_bytes())==(pending if variant=="changed-head" else {}),variant
    if variant in ("conflict","changed-head"):
        assert stored["b"]["drafts"]==owner["drafts"] and stored["b"]["pendingTasks"]=={pending_id:pending_key}
        assert pending_key not in SessionTaskFixture.bindings(profile, stored["b"]).values()
    else:
        assert stored["b"].get("drafts",[])==(remaining if variant=="older" else []) and not stored["b"].get("pendingTasks"), stored["b"]
        assert stored["b"]["threadId"]=="thread-b" and SessionTaskFixture.bindings(profile, stored["b"])[pending_id[6:]]==pending_key
    methods = (root/"methods.log").read_text().splitlines()
    assert methods.count("thread/resume")==1 and methods.count("thread/queue/delete")==int(variant!="changed-head"),methods
    assert not set(methods).intersection({"turn/start","thread/queue/start","thread/queue/add"})
    pages = [json.loads(line) for line in (root / "page-requests.jsonl").read_bytes().splitlines()]
    offsets = [p["offset"] for p in pages if p["method"] == "thread/turns/list"]
    assert offsets == ([0,50] if variant=="changed-head" else [0,50,50]), pages
    if variant=="changed-head":
        assert all(p["turn"]!="page-0" for p in pages)
        fixture.cleanup()
        print("Rejected inconsistent overlapping native headers without consuming the draft")
        raise SystemExit(0)
    assert {p["turn"] for p in pages if p["method"]=="thread/items/list" and p["offset"]==2} == {
        f"page-{i}" for i in range(53)}
    assert [r["method"] for r in rows] == ["thread/resume"], rows
    if variant=="older":
        for restart in ("take","discard"):
            again = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root,
                                   env=dict(env,AGENT_HISTORY_VARIANT=restart),capture_output=True,timeout=50)
            assert again.returncode==0 and b"Verified selective draft recovery" in again.stdout, (
                restart,again.stdout[-1000:],again.stderr[-1000:],diagnostic())
            saved, = [s for s in json.loads((profile/"sessions.json").read_bytes())["sessions"] if s["id"]=="b"]
            assert saved.get("drafts",[])==(remaining if restart=="take" else [])
            assert SessionTaskFixture.bindings(profile, saved)["page-1"]==pending_key
        assert not set((root/"methods.log").read_text().splitlines()).intersection({
            "turn/start","thread/queue/start","thread/queue/add"})
    fixture.cleanup()
    print("Verified native turn and item continuations, overlapping pages and no automatic submission")
    raise SystemExit(0)
if verification_direct or verification_ticket:
    turns = [r for r in rows if r["method"] == "turn/start"]
    assert len(turns) == 2 and all(r["context"]["output_directory"] == "" for r in turns), turns
    if verification_ticket:
        assert stored["a"]["approvalMode"] == "full-access" and all(r["automatic"] for r in turns)
        ticket = json.loads((profile / "collaborations/1.json").read_bytes())
        assert ticket["workflow"]["verificationOnly"] is True
        assert [e["action"] for e in ticket["events"]] == ["create","accept","deliver","sign"]
    else:
        path, = (profile / "session-work").glob("*.json")
        work = json.loads(path.read_bytes())
        assert stored[work["actor"]]["approvalMode"] == "full-access" and work["id"] == original["id"]
        assert work["workflow"]["verificationOnly"] is True and work["workflow"]["mode"] == "standard"
        assert all(not r["automatic"] and r["thread"] == original["thread"] and
                   r["binding"] == {"number": original["number"], "id": original["id"]} for r in turns)
        assert sum(r["method"] == "thread/resume" for r in rows) == 1
        if env.get("AGENT_VERIFY_GO"):
            assert work["completed"] and work["workflow"]["stage"] == "ready"
            assert work["workflow"]["build"]["source_read_only"] is True
        else:
            assert not work["completed"], "A text-only answer was treated as a completed test"
    fixture.cleanup()
    print("Verified read-only test authorization", "ticket" if verification_ticket else "across direct restart")
    raise SystemExit(0)
if requirement_dispatch:
    turns = [row for row in rows if row["method"] == "turn/start"]
    expected = [f"{stage}-{i}" for i in (0, 1) for stage in ("spec-holder", "spec-request", "execute", "review")]
    assert [t["stage"] for t in turns] == expected, turns
    for i in (0, 1):
        holder, submitted, executed, reviewed = turns[i*4:i*4+4]
        assert holder["spec"] is None and not submitted["automatic"]
        assert executed["automatic"] and reviewed["automatic"]
        assert submitted["spec"] == executed["spec"] == reviewed["spec"]
        assert submitted["thread"] == reviewed["thread"] != executed["thread"]
        if i == 0:
            assert submitted["spec"] is None
        else:
            assert submitted["spec"]["revision"] == 1 and submitted["spec"]["text"] == "spec-rev-1"
        ticket = json.loads((profile / "collaborations" / f"{i+1}.json").read_bytes())
        assert [event["action"] for event in ticket["events"]] == ["create", "accept", "deliver", "sign"]
        assert ticket["events"][-1]["actor"] == ticket["requester"] and ticket["responder"] == "a"
        assert ticket["workflow"]["specRevision"] == i and ticket["origin"]["thread"] == submitted["thread"]
    fixture.cleanup()
    print("Verified queued specification binding through first dispatch, execution and review")
    raise SystemExit(0)
if coordinator_output:
    main, = [s for s in stored.values() if s["projectId"] == "p" and not s["parentSessionId"]]
    assert any(s["parentSessionId"] == main["id"] for s in stored.values())
    turns = [r for r in rows if r["method"] == "turn/start"]
    assert [r["publishing"] for r in turns] == [False, True], turns
    assert all(r["thread"] == main["threadId"] and not r["automatic"] and not r["binding"] and
               list(map(Path,r["runtime_roots"])) == [root / "p"] for r in turns), turns
    assert (outputs["p"] / "brief.md").read_bytes() == "# 摘要\n已核对。\n".encode()
    assert not (root / "p/brief.md").exists() and not (root / "p/@output").exists()
    assert not list((profile / "collaborations").glob("*.json"))
    fixture.cleanup()
    print("Verified scoped direct publication by a coordinator with an assigned peer")
    raise SystemExit(0)
if os.getenv("AGENT_DIRECT_WORKFLOW"):
    main, = [s for s in stored.values() if s["projectId"] == "p"]
    if requirement_context:
        turns = [r for r in rows if r["method"] == "turn/start"]
        assert len(turns) == 8 and {r["thread"] for r in turns} == {main["threadId"]}, turns
        assert "QA_FOREIGN" not in json.dumps(rows)
        keys = [r["binding"]["number"] if r["binding"] else None for r in turns]
        assert keys==[keys[0],keys[0],keys[2],keys[2],None,None,keys[2],keys[7]] and len(set(keys))==4,keys
        assert [t["prompt"] for t in turns[4:6]]==["我们讨论一下接口 B 的命名。","继续"]
        assert turns[4]["task_id"]==turns[5]["task_id"] and len(turns[4]["task_id"])==64
        charges = [r["billing"] for r in turns]
        assert charges==[charges[0]]*2+[charges[2]]*2+[charges[4]]*2+[charges[2],charges[7]]
        assert len(set(charges))==4
        usage = list(map(json.loads,(root/"requirement-usage.jsonl").read_bytes().splitlines()))
        assert [r["task"] for r in usage]==charges
        for turn, count, receipt in zip(turns,[1,2,1,2,1,2,3,1],usage):
            assert receipt["cost_nano_cny"]==8_000_000 and turn["requests"]==count,receipt
            assert turn["total"]==count*8_000_000,turn
        assert turns[0]["spec"] is None and turns[1]["spec"] is None, "Retroactive spec on revision zero"
        assert turns[2]["spec"] == turns[3]["spec"] == turns[6]["spec"], "Continuation used current head"
        assert turns[4]["spec"] == turns[5]["spec"] == turns[7]["spec"]
        for index, revision, marker in ((2, 1, "QA_FIRST"), (7, 2, "QA_SECOND")):
            spec = turns[index]["spec"]
            assert spec["revision"] == revision and spec["text"].startswith(marker)
            assert spec["truncated"] and len(spec["text"].encode()) <= 1536
            assert spec["criteria"] == [marker + " acceptance"] and spec["plan"] == [marker + " plan"]
        assert [i for i, r in enumerate(turns) if r["resume"] is not None] == [6]
        selected = turns[6]["resume"]
        assert selected["original_request"] == turns[2]["prompt"] != turns[6]["prompt"]
        assert selected["spec_revision"] == 1 and isinstance(selected["evidence"], list)
        assert all(not r["automatic"] for r in turns)
        fixture.cleanup()
        print("Verified frozen specification and explicit native requirement resume")
        raise SystemExit(0)
    if additional_directories:
        turns = [r for r in rows if r["method"] == "turn/start"]
        assert len(turns) == 4 and {r["thread"] for r in turns} == {main["threadId"]}, turns
        for row, extras in zip(turns, [[], [root / "extra", second], [second], []]):
            expected = [root / "p", *extras]
            assert list(map(Path, row["runtime_roots"])) == expected, row
            assert list(map(Path, row["context"]["workspace_roots"])) == expected, row
            assert list(map(Path, row["policy"]["writableRoots"])) == extras, row
            assert row["context"]["relative_directories"] == ["."]
            assert not row["binding"]
        assert (second / "新增 文件.txt").read_bytes() == b"from lead"
        assert (outputs["p"] / "external.md").read_bytes() == "# 外部报告\n".encode()
        assert not any((directory / "external.md").exists() for directory in (second, root / "p", root / "extra"))
        assert not (root / "p/新增 文件.txt").exists()
        settings = json.loads((profile / "projects.json").read_bytes())["projects"][0]
        assert not settings.get("additionalDirectories")
        if mapped_parent:
            mapped_fixture.cleanup()
        fixture.cleanup()
        print("Verified workspace expansion, removal and stable native thread")
        raise SystemExit(0)
    if managed_command:
        from ManagedCommand import verify
        verify(root, main, rows)
        fixture.cleanup()
        assert not root.exists()
        raise SystemExit(0)
    record, = (profile / "session-work").glob("*.json")
    work = json.loads(record.read_bytes())
    assert work["actor"] == main["id"] and work["thread"] == main["threadId"]
    turns = [r for r in rows if r["method"] == "turn/start"]
    if direct_resume:
        assert work["completed"] and work["workflow"]["mode"] == "explore"
        assert len(turns) == 1 and turns[0]["binding"] == {"number":work["number"],"id":work["id"]}
        assert (root / "ready-direct-resume").exists()
        assert any(r["method"] == "thread/resume" and r["thread"] == main["threadId"] for r in rows)
        fixture.cleanup()
        assert not root.exists()
        raise SystemExit(0)
    if rea_case:
        ReaInspection.verify(profile, main, work, turns)
        fixture.cleanup()
        assert not root.exists()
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
if panel_extra:
    # The panel creates #1 before the lead has spoken. Both thread creation
    # and its first review must exclude the ordinary lead's additional root.
    lead, = [s for s in stored.values() if s["projectId"] == "p" and not s["parentSessionId"]]
    lead_rows = [r for r in rows if r["thread"] == lead["threadId"]]
    opened = lead_rows[0]
    review, = [r for r in lead_rows if r.get("automatic")]
    order, = [r for r in rows if r["thread"] == stored["a"]["threadId"] and r.get("automatic")]
    assert opened["method"] == "thread/start" and rows.index(order) < rows.index(opened)
    assert next(r for r in lead_rows if r["method"] == "turn/start") is review
    for event in (opened, review):
        assert list(map(Path, event["runtime_roots"])) == [root / "p"], event
    assert list(map(Path, order["runtime_roots"])) == [root / "p/Service", root / "p/Common"]
    ordinary = [r for r in lead_rows if r.get("automatic") is False]
    assert ordinary and all(list(map(Path, r["runtime_roots"])) == [root / "p", panel_extra] for r in ordinary)
if output_routing:
    routed = [r for r in rows if "output_case" in r]
    receipts = {r["id"]: r for path in filesystem_path(profile / "project-tool-runs").glob("*/*.json")
                if (r := json.loads(path.read_bytes()))["session"] == "b"}

    def document_target(record):
        saved = json.loads(record["output"])
        path = Path(saved["output_path"])
        assert record["status"] == "completed" and Path(record["outputDirectory"]) == path.parent == outputs["p"]
        assert saved["ok"] and saved["status"] == "added" and path.suffix.lower() == ".html"
        assert record["args"]["path"] == saved["path"] == "@output/" + path.name
        assert saved["version"] == hashlib.sha256(path.read_bytes()).hexdigest()
        return path

    # The receipt, the policy sent at turn start, and the newly created file
    # must agree even if the host changes its filename or collision policy.
    initial, fresh, corrected, rewritten = (document_target(receipts[call]) for call in
                                             ("outputMap", "outputMap2", "outputTopology", "outputRewrite"))
    assert len({initial, fresh, corrected, rewritten}) == 4
    destinations = [(r["output_case"], r["output_facts"].get("output_filename") or None) for r in routed]
    assert destinations == [
        ("outputRestored", None), ("outputCommand", "清单.txt"), ("outputExplicit", "报告.md"), ("outputDefault", None),
        ("outputMap", initial.name), ("outputMap", fresh.name), ("outputMap", fresh.name),
        ("outputTopology", corrected.name), ("outputRewrite", rewritten.name),
        ("outputUnfinished", None), ("outputUnfinished", None), ("outputHtml", None), ("outputReset", None)], destinations
    assert seed_turn["task_id"] == routed[0]["task_id"] and routed[-2]["task_id"] == routed[-3]["task_id"]
    first_map, second_map, resumed_map = [r["task_id"] for r in routed if r["output_case"] == "outputMap"]
    assert first_map != second_map == resumed_map
    assert len({r["task_id"] for r in routed}) == len(routed)-2
    assert not list((profile / "output-drafts").glob("*.json"))
    for row in routed:
        facts = row["output_facts"]
        guarded = row["output_case"] != "outputReset"
        assert row["thread"] == "thread-b" and not row["automatic"]
        assert facts.get("output_only", False) is guarded, facts
        assert facts["output_writable"] is True and facts["output_parts"] is True, facts
        previous = {"outputTopology": fresh, "outputRewrite": corrected}.get(row["output_case"])
        bound = row["output_case"] == "outputMap" or previous is not None
        assert facts.get("output_host_bound", False) is bound, facts
        assert facts.get("output_document_revision", False) is (previous is not None), facts
        if previous:
            assert facts["output_document_sources"][-1] == previous.name and "output_draft" not in facts, facts
        long_document = bound or row["output_case"] in ("outputRestored", "outputUnfinished", "outputHtml")
        assert facts.get("output_parts_required", False) is long_document, facts
        assert Path(facts["output_directory"]) == Path(row["context"]["output_directory"]), facts
        if guarded:
            assert facts["sandbox"] == "read-only", facts
            assert facts["native_commands"] is False, facts
            assert row["sandbox"]["type"] == "readOnly" and not row["sandbox"].get("writableRoots"), row["sandbox"]
            assert row["approval"] == "never"
        else:
            assert "output_draft" not in facts and not facts.get("output_path_only"), facts
            assert facts["sandbox"] == "workspace-write" and row["sandbox"]["type"] == "workspaceWrite"
            assert row["approval"] == "on-request"
    css = "".join(f".card-{i}{{padding:{i%8}px;color:#274032}}\n" for i in range(240))
    opening = '<!doctype html>\r\n<html lang="zh"><head><style>' + css + '</style></head><body>\n'
    plan = (opening.ljust(32766) + "🌱" +
            "".join(f"<p>{i}{'玩法' * 16379}🌱</p>" for i in range(6)) +
            "\n</body></html>".rjust(32768))
    assert len(plan.encode("utf-16-le")) == 2 * 262144
    map_details = ('<section id="quest">完成任务后发放奖励。</section>'
                   '<section id="reward">获得{}枚金币。</section><a href="#map">返回关系图</a>')
    module_map = ('<!doctype html><meta charset="utf-8"><title>模块关系图</title>'
                  '<nav id="map"><a href="#quest">任务</a> → <a href="#reward">奖励</a></nav>') + map_details
    topology = ('<!doctype html><meta charset="utf-8"><title>关系拓扑图</title>'
                '<svg id="map"><path d="M25 20H125"/><a href="#quest"><text y="20">任务</text></a>'
                '<a href="#reward"><text x="125" y="20">奖励</text></a></svg>') + map_details.format(2)
    assert not any(call.startswith("html-stage-") for call in receipts)
    assert "ordinary-stage" not in receipts
    assert not any((root / "p").rglob("other.html"))
    for call, relative, content in (("outputRestored", "Output/restored.html", "<p>恢复策划案</p>"),
                                    ("outputCommand", "Output/清单.txt", "proof.txt\n"),
                                    ("outputExplicit", "Common/报告.md", "# 报告\n"),
                                    ("outputMap", initial.relative_to(root / "p"), module_map.format(1)),
                                    ("outputMap2", fresh.relative_to(root / "p"), module_map.format(2)),
                                    ("outputTopology", corrected.relative_to(root / "p"), topology),
                                    ("outputRewrite", rewritten.relative_to(root / "p"),
                                     receipts["outputRewrite"]["args"]["content"]),
                                    ("outputHtml", "Output/plan.html", plan),
                                    ("optional-part-limit", "Output/边界.txt", "甲"*32766+"🌱"),
                                    ("ordinary-document", "Output/交付记录", "阶段一\n"*1500+"完成\n"),
                                    ("outputDefault", "Output/摘要.md", "# 摘要\n")):
        path = root / "p" / relative
        assert list((root / "p").rglob(path.name)) == [path] and path.read_bytes() == content.encode("utf-8"), path
        assert not (root / "q" / path.name).exists()
        record = receipts[call]
        assert record["status"] == "completed" and Path(record["outputDirectory"]) == path.parent
        assert record["args"]["path"] == "@output/" + path.name and "root" not in record["args"]
        saved = json.loads(record["output"])
        assert Path(saved["output_path"]) == path and saved["version"] == hashlib.sha256(path.read_bytes()).hexdigest()
    assert not any((root / "p").rglob("unrequested.md"))
    assert (root / "p/Service/ordinary.txt").read_bytes() == b"ordinary project file\n"
    assert "outputDirectory" not in receipts["ordinary-after-export"]
    print("Verified per-turn export destinations, restricted native policy, direct dynamic tools denials and ordinary write recovery.")
if rea_dispatch:
    assigned = {r["id"]:r for path in filesystem_path(profile / "project-tool-runs").glob("*/*.json")
                if (r := json.loads(path.read_bytes()))["id"] in ("rea-assigned","rea-assigned-il","rea-assigned-official")}
    for key, expected in (("rea-assigned",["ExampleExport"]), ("rea-assigned-il",["IL_0000: ldc.i4.s 42","IL_0002: ret"])):
        receipt = assigned[key]
        assert (receipt["session"],receipt["ticketNumber"],receipt["ticketRevision"],receipt["status"]) == (
            "a",1,2,"completed"), receipt
        assert json.loads(receipt["output"])["items"] == expected
    official = assigned["rea-assigned-official"]
    assert (official["session"], official["ticketNumber"], official["ticketRevision"], official["status"]) == (
        "a", 1, 2, "completed"), official
    assert json.loads(official["output"])["official_tool"] == "inspect_artifact"
    print("Verified REA export, official artifact and IL receipts on worker a, ticket 1 revision 2")
assert stored["a"]["relativeDirectories"] == ["Service", "Common"]
assert stored["a"]["responsibility"] == "Maintain parcel rules"
instructions = {}
child_prompts = []
expected_kernel = "winnt" if os.name == "nt" else platform.system().lower()
policy = json.loads((profile / "budget/sessions.json").read_bytes())
# The child is already retired at shutdown. Sample its published policy at
# the native start boundary, and audit retirement against the separate final file.
retired = {}
for entry in rows:
    if entry.get("ephemeral") and entry["method"]=="turn/start":
        bindings = entry["active_bindings"]
        assert bindings and retired.keys().isdisjoint(bindings), entry
        assert not bindings.keys() & policy["agents"].keys(), ("Live grant survived terminal run",entry["label"])
        retired.update(bindings)
remaining = {k:v for k,v in policy["agents"].items() if v["role"] in ("read","test")}
assert len(remaining)==int(os.getenv("AGENT_PROTOCOL_CASE")=="native-review"),remaining
for actor, preset in remaining.items():
    task = json.loads((profile/"agent-tasks"/(actor+".json")).read_bytes())
    run = json.loads((profile/"agent-runs"/("run-"+actor+".json")).read_bytes())
    assert task["call"]=="detachedChild/0" and task["id"]==run["task"]==actor,task
    assert run["status"]=="queued" and not run["thread"] and not run["turn"],run
    assert preset["role"]==task["kind"]=="test" and preset["target"]==task["budgetTokens"]==16384,preset
    assert not {"thread","turn","pinnedContext"}.intersection(preset) and "guardian/"+actor not in policy["agents"]
registry = {**policy["agents"], **retired}
for row in rows:
    if row.get("ephemeral"):
        actor, = [a for a,r in registry.items() if r.get("thread")==row["thread"] and r.get("role") in ("read","test")]
    else:
        actor = row["thread"].removeprefix("thread-")
    child = actor not in stored
    session = stored["a" if child else actor]  # This fixture always delegates from session a.
    project = projects_by_id[session["projectId"]]
    directories = session["relativeDirectories"]
    roots = [Path(project["path"], path).resolve() for path in directories]
    if row["method"] in ("thread/start", "thread/resume"):
        coordinator = not child and not session["parentSessionId"] and any(s["parentSessionId"] == actor for s in stored.values())
        assert row["model"] == expected_model, (model_case, row["method"], actor, row["model"])
        assert row["has_base"] is child and bool(row.get("ephemeral")) is child
        # Model metadata is resolved natively. No generated or user-provided catalog enters thread settings.
        window = expected_window
        if child:
            window = {"read": 8192, "test": 16384}[registry[actor]["role"]]
        assert row["window"] == window, (model_case, actor, row["window"], window)
        expected_compact = {8192:5727, 16384:11461}.get(window, window * 9 // 10 if window else None)
        if window and project["id"] == "q":
            expected_compact = min(45678, expected_compact)
        assert row["scope"] == "total" and row["compact"] == expected_compact, (actor, row["compact"])
        assert row["catalog"] is None, (actor,row["catalog"])
        assert Path(row["cwd"]) == roots[0], (actor, row["cwd"], roots)
        developer = row["developer"]
        if child:
            assert developer and "Fixture policy" not in developer and "gamesprout_session" not in developer
            expected = {"read_file","list_directory","search_text"}
            if registry[actor]["role"]=="test":
                expected.add("ticket_build")
            assert set(row["tools"])==expected, row
            child_prompts.append(developer)
            instructions[actor] = developer
            continue
        if coordinator:
            assert "dispatch receipt" in developer and "independent tests" in developer
        assert developer and "gamesprout_session" in developer, f"{actor} lost its product rules"
        if project["id"] == "q":
            assert "Fixture policy for " not in developer, f"{actor} received another project's config"
        else:
            instructions_prefix = f"Fixture policy for {roots[0].name}."
            assert developer.startswith(instructions_prefix) and developer.count("Fixture policy for ") == 1, (actor, instructions_prefix)
        assert all(p["name"] not in developer for p in projects), f"{actor} embedded project identity in static rules"
        assert "Maintain parcel rules" not in developer, f"{actor} embedded an assignment in static rules"
        instructions[actor] = developer
        continue
    if child:
        assert row["ephemeral"] and actor in instructions and "context" not in row and row["label"]
        assert row["thread"] == registry[actor]["thread"] and not row["automatic"]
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
    expected_output = root / "p/Common" if row.get("output_case") == "outputExplicit" else outputs[project["id"]]
    assert Path(state["output_directory"]) == expected_output, (actor, state)
    # The restored turn precedes the fixture's mid-flight change to b's assignment.
    responsibility = session["name"] if row.get("output_case") == "outputRestored" else session["responsibility"]
    assert (state["name"], state["responsibility"]) == (session["name"], responsibility), (actor, state)
    assert state["relative_directories"] == directories, (actor, state)
    if row["automatic"] and not session.get("parentSessionId"):
        assert state["execution_os"] == "Linux" and state["shell"] == "/bin/sh", (actor, state)
        assert state["workspace_roots"] == [("/workspace/" + d).removesuffix("/.") for d in directories]
    elif row["automatic"]:
        assert state["workspace_mode"] == "project" and list(map(Path, state["workspace_roots"])) == roots, (actor,state)
    else:
        assert not state.get("isolated_work_order")
        if panel_extra and actor == lead["id"]:
            roots.append(panel_extra)
        assert [Path(path) for path in state["workspace_roots"]] == roots, (actor, state)
    assert state["role"] == ("component" if session.get("parentSessionId") else "project_main"), (actor, state)
    assert "component_assignments" not in state, "A stale dispatch directory was copied into turn history"

saved_methods = [r["method"] for r in rows if r["thread"] == "thread-b"]
assert saved_methods and saved_methods[0] == "thread/resume" and "turn/start" in saved_methods[1:], saved_methods
assert any(r["method"] == "thread/start" and r["thread"] == "thread-a" for r in rows)
assert child_prompts and all(s != instructions["a"] for s in child_prompts), "Child inherited primary-agent policy"
if model_case in ("default", "strata"):
    for agent_row in registry.values():
        expected_target = {"project_lead": 0, "component_lead": 0, "read": 8192,
                           "test": 16384, "guardian": 32768}[agent_row["role"]]
        assert agent_row["budgetPolicy"] == dict(window=expected_target, reserve=2048 if expected_target==8192 else 4096,margin=8), agent_row["budgetPolicy"]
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
    if panel_extra and actor == lead["id"]:
        roots.append(panel_extra)
    role = task["kind"] if child else ("component_lead" if session["parentSessionId"] else "project_lead")
    if child:
        run = json.loads((profile / "agent-runs" / ("run-"+actor+".json")).read_bytes())
        assert run["thread"] == row["thread"] != task["parentThread"] and run["task"] == actor, run
        assert task["id"]==actor and run["status"] in ("completed","failed","cancelled","interrupted"),run
        assert actor not in policy["agents"] and "guardian/"+actor not in policy["agents"]
    else:
        assert row["thread"] == "thread-" + actor, row
    assert row["role"] == role, (actor,row)
    assert (facts["agent_id"], facts["agent_role"], facts["session_id"]) == (actor, role, session["id"])
    assert (facts["project_id"], facts["project_name"]) == (project["id"], project["name"])
    if role == "test":
        assert facts["verificationOnly"] is True and facts["output_directory"] == "", facts
        assert not any(facts[k] for k in ("native_commands", "project_commands", "output_writable")), facts
    else:
        assert Path(facts["output_directory"]) == outputs[project["id"]], (actor, facts)
    assert (facts["session_name"], facts["relative_directories"]) == (session["name"], session["relativeDirectories"])
    assert Path(facts["cwd"]) == roots[0] and list(map(Path, facts["workspace_roots"])) == roots
    assert facts["responsibility"] == (task["goal"] if child else session["responsibility"])
    if child:
        assert facts["session_responsibility"] == session["responsibility"]
    assert facts["host_os"] and facts["host_kernel"] == expected_kernel, facts
    coordinator = role == "project_lead" and len(policy["projectSessions"][project["id"]]) > 1
    expected_policy = ("read-only", "never") if role in ("read","test") or coordinator else ("workspace-write", "on-request")
    if actor == "q-worker" and external_access:
        expected_policy = ("danger-full-access", "never")
    assert (facts["sandbox"], facts["approval_policy"]) == expected_policy, (actor, role, expected_policy)
    if facts["native_commands"]:
        assert (os.name=="nt" or sys.platform=="darwin") and expected_policy==("danger-full-access","never"),facts
        expected_shell=("macOS","zsh") if sys.platform=="darwin" else ("Windows","powershell")
        assert (facts["execution_os"], facts["shell"]) == expected_shell, facts
    elif facts["project_commands"]:
        assert not child and not coordinator and not facts["output_only"], facts
        assert (facts["execution_os"], facts["shell"]) == ("Linux", "/bin/sh"), facts
    else:
        assert facts["shell"] == ("powershell" if os.name == "nt" else "zsh" if sys.platform=="darwin" else "bash"), facts
guardian = registry["guardian/b"]
assert guardian["parentAgent"] == "b" and guardian["pinnedContext"] == {
    **registry["b"]["pinnedContext"], "agent_id": "guardian/b", "agent_role": "guardian"}
print("Verified primary/child instruction layers, scoped config and per-turn project assignments.")
if os.getenv("AGENT_PROTOCOL_CASE") != "native-review":
    assert (outputs["p"] / "protocol.md").read_bytes() == "# 项目输出\n".encode("utf-8")
    assert (root / "p/Common/protocol.md").read_bytes() == b"project source\n"
    assert not (outputs["p"] / "restricted.md").exists() and not (outputs["q"] / "restricted.md").exists()
    assert stored["q-worker"]["parentSessionId"]
    assert (outputs["q"] / "external.md").read_bytes() == "# 外部报告\n".encode("utf-8")
    assert not any((folder / "external.md").exists() for folder in (root / "q", root / "q/Output", outputs["p"]))
    if mapped_parent:
        mapped_fixture.cleanup()
        assert not Path(mapped_fixture.name).exists()
        print("Verified mapped-drive output and cleanup, external access =", external_access)
    assert not any((root / folder / "@output").exists() for folder in ("p", "p/Service", "q"))
    print("Verified default project output, explicit project file and restricted output paths.")
if output_routing:
    # Replay the two distinct export errors and the intervening interruption after a real publication.
    # The only new input is "继续". All existing maps must remain byte-for-byte intact.
    published = json.loads((root / "published-map.json").read_bytes())
    last_result = json.loads(published["items"][-2]["contentItems"][0]["text"])
    assert last_result["ok"] and last_result["status"] == "added" and Path(last_result["output_path"]) == initial
    correction = "我要的是你这种连连看吗？？ 我要的是关系拓扑图"
    def correction_turn(turn_id, text, message=None):
        turn = {"id": turn_id, "status": "failed" if message else "interrupted",
                "items": [{"type": "userMessage", "id": turn_id + "-correction",
                           "content": [{"type": "text", "text": text}]}]}
        if message:
            turn["error"] = {"message": message}
        return turn

    history = [
        published,
        correction_turn("unauthorized-topology", correction, "本轮未获分段导出授权，未发布文件。"),
        correction_turn("interrupted-topology", "你\n" + correction + "\n"),
        correction_turn("old-topology", correction, "当前会话的工具调用未执行：输出文件必须匹配本轮授权的目录和文件名"),
    ]

    def replay_revision(name, flags, turns, source, content, marker):
        (root / "thread-b.json").write_text(json.dumps(turns), encoding="utf-8")
        before = {path:path.read_bytes() for path in outputs["p"].iterdir() if path.is_file()}
        trace = root / "instruction-trace.jsonl"
        offset = trace.stat().st_size
        # No in-memory binding, previous draft or unrelated background work orders.
        replay_profile = root / (name + "-profile")
        replay_profile.mkdir()
        for filename, data in saved_settings.items():
            (replay_profile / filename.name).write_bytes(data)
        key = draft_task(str(uuid.uuid4()))
        bindings = {row["id"]:key for row in turns if not row["id"].startswith("auto-")}
        bindings[published["id"]] = first_map
        if name.startswith("layout-"):
            for row in history[1:]:
                bindings[row["id"]] = topology_task
        bind_prior(replay_profile,bindings)
        replay_log = root / (name + "-host.log")
        with replay_log.open("wb") as output:
            replay = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root,
                                    env={**env, **flags, "AGENTAPP_DATA_DIR":str(replay_profile),
                                         "AGENT_PROTOCOL_PROFILE":str(replay_profile)},
                                    stdout=output, stderr=subprocess.STDOUT, timeout=30)
        report = replay_log.read_text(encoding="utf-8",errors="replace")
        assert not replay.returncode and marker in report, report[-4000:]
        new_turn, = [row for line in trace.read_bytes()[offset:].splitlines() if (row := json.loads(line))["method"] == "turn/start"]
        if flags.get("AGENT_OUTPUT_LAYOUT_CASE")=="direct":
            assert new_turn["task_id"] not in bindings.values()
        else:
            assert new_turn["task_id"] == key, (name,new_turn["task_id"],key)
        restored = new_turn["output_facts"]
        assert restored["output_host_bound"] and restored["output_parts_required"] and "output_draft" not in restored
        assert restored["output_document_revision"] and restored["output_path_only"]
        assert restored["output_document_sources"][-1] == source.name
        assert restored["output_only"] and restored["output_writable"] and not restored["native_commands"]
        assert new_turn["sandbox"]["type"] == "readOnly" and not new_turn["sandbox"].get("writableRoots")
        publication, = [row for path in filesystem_path(replay_profile / "project-tool-runs").glob("*/*.json")
                        if (row := json.loads(path.read_bytes()))["status"] == "completed" and row["session"] == "b"]
        target = document_target(publication)
        assert target not in before and {p for p in outputs["p"].iterdir() if p.is_file()} == set(before) | {target}
        assert restored["output_filename"] == target.name and Path(restored["output_directory"]) == target.parent
        assert target.read_bytes() == content.encode("utf-8")
        assert all(path.read_bytes() == data for path, data in before.items())
        assert not list((replay_profile / "output-drafts").glob("*.json"))
        return target

    from NativeHistoryFixture import external_item
    # Only the failed title change and 49 automatic turns fit the visible page.
    # The authentic publication is on the previous page.
    title_history = [published, correction_turn("title-change","只把刚才的 HTML 标题改成模块总览，其他内容不变。","Interrupted")]
    for i in range(49):
        scope = dict(kind="execute",number=100+i,revision=2,requester=stored["b"]["parentSessionId"],
                     responder="b",event_id=f"automatic-{i}")
        item = external_item(dict(name="gamesprout_collaboration_event",output=json.dumps(scope)),f"event-{i}")
        title_history.append(dict(id=f"auto-{i}",status="completed",items=[item]))
    page_log = root / "page-requests.jsonl"
    page_offset = page_log.stat().st_size
    replay_revision("title", {"AGENT_OUTPUT_TOPOLOGY_RECOVERY":"title"}, title_history, initial,
                    module_map.format(1).replace("模块关系图","模块总览"),"Verified topology correction after restart")
    pages = [json.loads(row) for row in page_log.read_bytes()[page_offset:].splitlines()]
    assert [p["offset"] for p in pages if p["method"]=="thread/turns/list"] == [0,50], pages
    assert any(p["turn"] == published["id"] and p["offset"] > 0 for p in pages), pages
    print("Verified the original HTML publication was recovered before continuing a title change across 49 automatic turns.")
    recovered = replay_revision("topology", {"AGENT_OUTPUT_TOPOLOGY_RECOVERY":"1"}, history, initial, topology,
                                "Verified topology correction after restart")
    print("Verified published HTML correction from a failed turn on a fresh host.")
    # This thread now contains two genuine deliveries. The second was completed via a bare
    # continuation. A layout refinement must bind to that map even after two rejected calls.
    published_topology = json.loads((root / "published-topology.json").read_bytes())
    assert published_topology["items"][0]["content"][0]["text"] == "继续"
    topology_result = json.loads(published_topology["items"][-2]["contentItems"][0]["text"])
    assert topology_result["ok"] and Path(topology_result["output_path"]) == recovered
    topology_snapshot = json.loads((root/"topology-profile/sessions.json").read_bytes())
    topology_owner, = [s for s in topology_snapshot["sessions"] if s["id"]=="b"]
    topology_task = SessionTaskFixture.bindings(root/"topology-profile", topology_owner)[published_topology["id"]]
    history.append(published_topology)
    request = ("调整一下，拓扑图在屏幕左边，点击具体的，在右边显示策划案 \n"
               "还有你这个策划案逆向的也太简单了吧，不够系统不够精细")
    denied = "stream disconnected before completion: 该会话本轮未开放工具 create_file"
    failed = [correction_turn("old-layout-1", request + "\n", denied), correction_turn("old-layout-2", request, denied)]
    layout = (topology.replace("<svg", '<style>main{display:grid;grid-template-columns:1fr 1fr}'
                               'section:not(:target){display:none}</style><main><svg')
              .replace("</svg>", "</svg><aside>") + "</aside></main>")
    for case, turns in (("retry", history + failed), ("direct", history)):
        replay_revision("layout-" + case, {"AGENT_OUTPUT_LAYOUT_CASE":case}, turns, recovered, layout,
                        "Verified topology layout revision after restart")
    print("Verified direct layout revision and bare continuation after two rejected create_file calls.")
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
    print("Verified native workflow", mode, "on the real dynamic tools and isolated Go toolchain")
if os.getenv("AGENT_VERIFY_ISOLATED_EXEC") == "1":
    assert (root / "verified-isolated-writes").is_file()
    receipts = {r["id"]:r for path in filesystem_path(profile / "project-tool-runs").glob("*/*.json")
                if (r := json.loads(path.read_bytes()))}
    for key in ("read-source","find-source","build-original"):
        row = receipts[key]
        binding = json.loads((filesystem_path(Path(row["ticketDirectory"]))/"identity.json").read_bytes())
        assert row["cwd"]==binding["projectRoot"]==(root/"p").as_posix()
        assert row["workspaceId"]==binding["workspaceId"] and row["ticketNumber"]==binding["number"]
        assert "importsVersion" not in row and "group" not in binding
    command_changes = {"check-writes":False,"load-go-plugin":False,"shell-temp-only":False}
    assert all(receipts[k].get("workspaceChanged") is v for k,v in command_changes.items())
    assert receipts["shell-temp-only"]["status"] == "failed" and receipts["shell-temp-only"]["output"].startswith("exit_code=7\n")
    proof = json.loads((root / "verified-structured-build").read_text())
    assert proof["before"]["exit_code"] != 0 and proof["after"]["exit_code"] == 0
    assert proof["before"]["candidate_version"] != proof["after"]["candidate_version"]
    for key in ("build-unchanged","build-defaults","repeat-plugin","check-writes-again"):
        rejected = receipts[key]
        assert rejected["status"]=="failed" and "processAction" not in rejected, rejected
        denial=json.loads(rejected["output"])
        assert denial["code"]=="DUPLICATE_ACTION" and rejected["started"] is False and "started" not in denial,rejected
    reserved = {key:row["processAction"] for key,row in receipts.items() if
                row["turn"]==receipts["build-original"]["turn"] and row["name"]=="ticket_build" and "processAction" in row}
    assert set(reserved)=={"build-original","build-edited","build-plugin","default-after-plugin","build-delivery"},reserved
    assert len(set(reserved.values()))==len(reserved) and all(len(value)==64 for value in reserved.values())
    for key in reserved:
        row=receipts[key]
        assert row["processCandidate"]==json.loads(row["output"])["candidate_version"],row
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

if rea_dispatch:
    fixture.cleanup()
    assert not root.exists()
