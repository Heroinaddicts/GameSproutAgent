"""Exercise a real Qwen-driven ticket across two desktop launches. Arguments: AgentApp, driver, scratch directory."""
from hashlib import sha256
import json
from pathlib import Path
import shutil
import subprocess
import sys
import time
import uuid

from CheckLiveGoEditor import git, read, save, verify_delivery
from CheckLiveModel import model_environment, wait_for_model
from TicketSandboxFixture import filesystem_path, guest_command, native_path, verification_workspace


SOURCE = "Packing/capacity.go"
GOAL = "修复 Packing 包中 Capacity 的编译错误。请先找到并读取实现，将容量值改为 7，保持公开签名，使用项目构建工具构建 Go 包，交付实际修改文件和构建结果。"


def run_phase(agent, plugins, lab, env, checkpoint=None):
    lab = filesystem_path(lab)
    phase = "resume" if checkpoint else "fresh"
    cmd = [str(native_path(agent)), "--plugin-dir=" + str(native_path(plugins))]
    if checkpoint:
        cmd.append("--continue-collaboration=" + str(checkpoint["ticket"]))
    deadline = time.monotonic() + 900
    recovery = None
    with (lab / f"{phase}.log").open("wb") as log:
        proc = subprocess.Popen(cmd, cwd=native_path(agent.parent), env=dict(env, AGENT_RESTART_PHASE=phase),
                                stdout=log, stderr=subprocess.STDOUT)
        try:
            while proc.poll() is None:
                if checkpoint and recovery is None:
                    budgets = read(lab / "profile/budget/sessions.json")["agents"]
                    frame = budgets.get(checkpoint["worker"], {}).get("usage", {}).get("workContext", {})
                    if (frame.get("number") == checkpoint["ticket"] and frame.get("revision") == checkpoint["revision"]
                            and frame.get("kind") == "execute" and frame.get("resumedFrom") == checkpoint["turn"]
                            and frame.get("buildCallId") == checkpoint["call"] and frame.get("buildCurrent") is True):
                        recovery = frame
                        save(lab / "recovered-context.json", frame)
                if time.monotonic() >= deadline:
                    raise TimeoutError(f"{phase} did not complete. See {log.name}")
                time.sleep(0.1)
        finally:
            if proc.poll() is None:
                (lab / "stop").touch()
                try:
                    proc.wait(30)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        if proc.returncode:
            raise RuntimeError(f"Desktop exited {proc.returncode}. See {log.name}")
    blocked = lab / f"blocked-{phase}.json"
    if blocked.is_file():
        raise RuntimeError(f"Terminal work order state in {phase}: {read(blocked)}. See {log.name}")
    if checkpoint and recovery is None:
        raise AssertionError("No inference receipt linked the successful build to the resumed work order")


def manifest(directory):
    return {p.relative_to(directory).as_posix(): sha256(p.read_bytes()).hexdigest()
            for p in directory.rglob("*") if p.is_file() and ".git" not in p.relative_to(directory).parts}


def verify(lab, original, checkpoint):
    lab = filesystem_path(lab)
    profile = lab / "profile"
    lead, worker, number = (checkpoint[k] for k in ("lead", "worker", "ticket"))
    finished = read(lab / "finished.json")
    assert finished == {k: checkpoint[k] for k in ("lead", "worker", "project", "ticket")}
    ticket, = [read(p) for p in (profile / "collaborations").glob("*.json")]
    assert (ticket["requester"], ticket["responder"], ticket["number"], ticket["project"]) == (
        lead, worker, number, checkpoint["project"])
    assert ticket["origin"]["userRequest"] == GOAL
    events = ticket["events"]
    assert [e["action"] for e in events] == ["create", "accept", "deliver", "sign"]
    assert [e["actor"] for e in events] == [lead, worker, worker, lead]
    assert events[0]["operation"].startswith("dynamic:")
    rows = [read(p) for p in (profile / "project-tool-runs" / sha256(worker.encode()).hexdigest()).glob("*.json")]
    worker_session, = [s for s in read(profile / "sessions.json")["sessions"] if s["id"] == worker]
    assert worker_session["threadId"] == checkpoint["thread"]
    scoped = [r for r in rows if r.get("ticketNumber") == number and
            r["ticketRevision"] == checkpoint["revision"] and r["session"] == worker and
            r["workspaceId"] == checkpoint["workspace"] and r["thread"] == checkpoint["thread"]]
    done = [r for r in scoped if r["status"] == "completed"]
    assert any(r["name"] in {"ticket_list_directory", "ticket_search_text", "ticket_find_files"} for r in done)
    assert any(r["name"] == "ticket_read_file" and r["args"]["path"] == SOURCE
               and json.loads(r["output"])["version"] == original[SOURCE] for r in done)
    patch, = [json.loads(r["output"]) for r in done if r["name"] == "ticket_apply_patch"]
    attempts = [r for r in rows if r.get("ticketNumber") == number and r["name"] == "ticket_build"]
    assert all(r in scoped and r["status"] in ("completed", "failed") for r in attempts)
    build_calls = [r for r in attempts if r["status"] == "completed"]
    build, = [r for r in build_calls if json.loads(r["output"])["reused"] is False]
    built = json.loads(build["output"])
    assert (build["id"], build["turn"]) == (checkpoint["call"], checkpoint["turn"])
    red = [r for r in attempts if r["status"] == "failed"]
    for attempt in red:
        receipt = json.loads(attempt["output"])
        assert attempt["startedMs"] < build["startedMs"] and receipt["exit_code"] != 0
        assert receipt["candidate_version"] != built["candidate_version"] and not receipt["reused"]
    assert built["system"] == "go" and built["kind"] == "build" and built["exit_code"] == 0 and built["ok"]
    assert built["evidence_kind"] == "executed" and built["original_call_id"] == checkpoint["call"]
    reused = []
    for retry in (r for r in build_calls if r != build):
        proof = json.loads(retry["output"])
        assert proof["reused"] is True and proof["evidence_kind"] == "prior_success" and proof["ok"]
        assert proof["original_call_id"] == checkpoint["call"] and "artifact_dir" not in proof and proof["exit_code"] == 0
        assert all(proof[k] == built[k] for k in ("candidate_version", "system", "cwd"))
        reused.append(retry["id"])
    assert patch["path"] == SOURCE and patch["base_version"] == original[SOURCE] and patch["version"] != original[SOURCE]
    host = lab / "ParcelCapacity"
    assert filesystem_path(build["cwd"]).resolve() == host.resolve()
    assert manifest(host) == {**original, SOURCE: patch["version"]}
    # Use the same POSIX path-component ordering as the Linux build supervisor.
    entries = sorted((p for p in host.rglob("*") if ".git" not in p.relative_to(host).parts),
                     key=lambda p: p.relative_to(host).parts)
    inventory = [(p.relative_to(host).as_posix(), sha256(p.read_bytes()).hexdigest() if p.is_file() else None) for p in entries]
    candidate = sha256(json.dumps(inventory, separators=(",", ":")).encode()).hexdigest()
    assert candidate == built["candidate_version"]
    workspace = verification_workspace(lab / "verification-profile", "parcel-verification")
    (workspace / "Packing").mkdir()
    delivery = verify_delivery(profile, workspace, number, SOURCE)
    assert sha256((workspace / SOURCE).read_bytes()).hexdigest() == patch["version"]
    shutil.copy2(host / "Packing/go.mod", workspace / "Packing/go.mod")
    (workspace / "Packing/capacity_test.go").write_text(
        'package packing\nimport "testing"\nfunc TestCapacity(t *testing.T) { if n := Capacity(); n != 7 { t.Fatalf("got %d", n) } }\n',
        encoding="utf-8")
    run = guest_command(workspace, "cd Packing && go test -mod=readonly -count=1 .")
    assert run.returncode == 0, (run.stdout + run.stderr).decode("utf-8", "replace")[-1600:]
    save(lab / "verified.json", {"checkpoint": checkpoint, "recovered": read(lab / "recovered-context.json"),
         "hostOriginal": original, "hostFinal": manifest(host),
         "candidate": candidate, "successfulStructuredBuilds": 1, "failedStructuredBuilds": [r["id"] for r in red],
         "reusedBuildCalls": reused, "isolatedCommandCalls": [{"id": r["id"], "command": r["args"]["command"],
         "status": r["status"]} for r in sorted(scoped,key=lambda call:call["startedMs"]) if r["name"] == "run_isolated_command"],
         "delivery": delivery, "independentTest": run.stdout.decode("utf-8", "replace")})


def main(agent, driver, scratch):
    from TestPluginFixture import temporary_plugins

    lab = filesystem_path(scratch) / ("parcel-restart-" + uuid.uuid4().hex)
    host, profile = lab / "ParcelCapacity", lab / "profile"
    (host / "Packing").mkdir(parents=True)
    (host / SOURCE).write_bytes(b"package packing\n\nfunc Capacity() int { return missingLimit }\n")
    (host / "Packing/go.mod").write_bytes(b"module parcel/packing\n\ngo 1.22\n")
    (host / "proof.txt").write_bytes(uuid.uuid4().hex.encode())
    git(native_path(host), "init", "-q")
    git(native_path(host), "config", "core.autocrlf", "false")
    git(native_path(host), "add", ".")
    original = manifest(host)
    save(lab / "original.json", original)
    (profile / "codex").mkdir(parents=True)
    (profile / "codex/config.toml").write_text("[projects." + json.dumps(str(native_path(host))) + ']\ntrust_level = "trusted"\n',
                                               encoding="utf-8")
    plugins = temporary_plugins(lab)
    shutil.copytree(filesystem_path(agent.parent) / "Logic", plugins / "Logic", ignore=shutil.ignore_patterns("*.lib", "*.pdb", "*.exp"))
    shutil.copy2(filesystem_path(driver), plugins / "Logic/View")
    env = dict(model_environment(profile), AGENTAPP_DATA_DIR=str(native_path(profile)), AGENT_RESTART_LAB=str(native_path(lab)),
               AGENT_RESTART_GOAL=GOAL, QT_QPA_PLATFORM="offscreen")
    print("Ticket restart evidence:", native_path(lab), flush=True)
    wait_for_model(env)
    run_phase(agent, plugins, lab, env)
    checkpoint = read(lab / "checkpoint.json")
    assert {p for p, digest in manifest(host).items() if original.get(p) != digest} == {SOURCE}
    assert manifest(host).keys() == original.keys() and checkpoint["thread"] and checkpoint["turn"] and checkpoint["workspace"]
    order = read(profile / "collaborations" / f'{checkpoint["ticket"]}.json')
    assert [e["action"] for e in order["events"]] == ["create", "accept"]
    run_phase(agent, plugins, lab, env, checkpoint)
    verify(lab, original, checkpoint)
    print("Verified active build recovery in the real project, candidate identity, coordinator signature and Go test.", flush=True)


if __name__ == "__main__":
    main(*(native_path(arg) for arg in sys.argv[1:4]))
