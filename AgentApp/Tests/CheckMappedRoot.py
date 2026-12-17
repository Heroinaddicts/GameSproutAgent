"""Opt-in SMB project round trip. Only the synthetic project lives on the chosen drive."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import uuid

from MappedProjectFixture import checked_path
from NativeToolsFixture import host_state, native_item
from TestModelFixture import offline_profile
from TicketSandboxFixture import filesystem_path, native_path


MAIN = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), "p"))
ROLES = {MAIN: ["."], "a": ["Service", "Common"], "b": ["."]}
NOTE = "Service/parcel.txt"
FINAL = "parcel approved\n"
REPORT = "报告 & 明细.md"


@contextmanager
def workspace(parent):
    work = checked_path(parent, 4) / ("AgentApp 验证 & " + uuid.uuid4().hex)
    share = Path(work.anchor).resolve(strict=True)
    if not share.drive.startswith("\\\\"):
        raise ValueError("Mapped drive does not resolve to a share")
    work.mkdir()
    identity = work.stat()
    physical = work.resolve(strict=True)
    try:
        if not physical.is_relative_to(share):
            raise ValueError("Temporary project does not belong to the mapped drive")
        yield work, share
    finally:
        checked_path(work, 4)
        if work.resolve(strict=True) != physical or not os.path.samestat(identity, work.stat()):
            raise RuntimeError("Mapped directory changed during the test. Cleanup refused.")
        shutil.rmtree(work)


def read(path):
    return json.loads(path.read_bytes())


def write(path, data):
    path.write_bytes(json.dumps(data, ensure_ascii=False).encode())


def exercise(root, thread, turn, label, tool, items):
    """Called by the stdio peer. Every tool result comes from the host."""
    row, = host_state(root / "profile", "projects.json")["projects"]
    project = Path(row["path"])
    assert len(project.drive) == 2

    def call(name, deny=False, **args):
        key = f"{turn}-{len(items)}"
        result = tool(thread, turn, key, name, args)
        text = result["contentItems"][0]["text"]
        items.append(native_item(key, name, args, text, result["success"]))
        assert result["success"] is not deny, (name, key, text)
        if deny or name in ("read_file", "list_directory", "search_text"):
            return text
        return json.loads(text)

    if label == "mapped-extra":
        extra, = row["additionalDirectories"]
        assert row["rootDriveIdentity"] == "" and Path(extra).drive != project.drive
        assert "proof.txt:1: additional receipt" in call("read_file", root=extra, path="proof.txt")
        return
    assert row["rootDriveIdentity"].startswith("//")
    if label == "mapped-component":
        assert "parcel.txt" in call("list_directory", path=".")
        assert "parcel.txt:1" in call("search_text", query="parcel draft")
        previous = call("read_file", root="Common", path="team.txt")
        digest = hashlib.sha256(b"alpha\n").hexdigest()
        assert f"version={digest}" in previous and "alpha" in previous
        edit = dict(root="Common", path="team.txt", expected_version=digest, old_text="alpha", new_text="beta")
        assert call("edit_file", **edit)["version"] == hashlib.sha256(b"beta\n").hexdigest()
        call("edit_file", True, **dict(edit, old_text="beta", new_text="stale"))
        call("read_file", True, path="../../outside.txt")
        call("read_file", True, path=(project / NOTE).resolve(strict=True).as_posix())
        call("create_file", True, path="@output/denied.md", content="out of scope")
    elif label == "mapped-output":
        assert "parcel draft" in call("read_file", path=NOTE)
        published = call("create_file", path="@output/" + REPORT, content=FINAL)
        assert published["ok"] and Path(published["output_path"]) == project / "Output" / REPORT
        call("create_file", True, path="@output/" + REPORT, content="replaced")
    elif label == "mapped-assign":
        created = call("collaboration_request", action="create", peer="a", title="Prepare the parcel note",
                       acceptance="Deliver the approved parcel note")
        assert created["number"] == 1 and not created["existing_ticket"]
    elif label == "order":
        order = call("collaboration_inbox", number=1)
        assert (order["status"], order["revision"], order["execution_phase"]) == ("accepted", 2, "running")
        assert NOTE in [item["path"] for item in call("ticket_list_directory", path="Service")["entries"]]
        assert call("ticket_find_files", pattern="parcel.txt")["matches"] == [NOTE]
        match, = call("ticket_search_text", path="Service", query="parcel draft")["matches"]
        assert (match["path"], match["line"]) == (NOTE, 1)
        call("ticket_create_file", True, path="outside.txt", content="unassigned")
        call("ticket_read_file", True, path="../outside.txt")
        proof = call("ticket_read_file", path=NOTE)
        assert proof["lines"][0]["text"] == "parcel draft"
        assert proof["version"] == hashlib.sha256(b"parcel draft\n").hexdigest()
        patch = dict(path=NOTE, expected_version=proof["version"], old_text="draft", new_text="approved")
        changed = call("ticket_apply_patch", **patch)
        assert changed["version"] == hashlib.sha256(FINAL.encode()).hexdigest()
        call("ticket_apply_patch", True, **dict(patch, old_text="approved", new_text="stale"))
        assert (project / NOTE).read_bytes() == FINAL.encode()
        delivered = call("collaboration_request", action="deliver", number=1, revision=2,
                         note="Parcel note updated", path_base="project", paths=[NOTE])
        assert (delivered["status"], delivered["delivery_version"]) == ("delivered", 1)
    elif label == "review":
        delivery = call("collaboration_inbox", number=1, delivery_version=1)
        attachment, = delivery["files"]
        assert (attachment["path"], attachment["sha256"]) == (NOTE, hashlib.sha256(FINAL.encode()).hexdigest())
        call("collaboration_request", True, action="sign", number=1, revision=3)
        opened = call("collaboration_inbox", number=1, delivery_version=1, path=NOTE)
        assert opened["file"]["text"] == FINAL
        signed = call("collaboration_request", action="sign", number=1, revision=3)
        assert (signed["status"], signed["revision"]) == ("signed", 4)
    elif label == "mapped-reopen":
        assert FINAL.strip() in call("read_file", path="parcel.txt")
    else:
        assert label == "mapped-history", label
        assert call("collaboration_inbox", number=1)["status"] == "signed"


def extra_identity(root, work, share, launch):
    local = root / "p"
    local.mkdir()
    proof = work / "proof.txt"
    proof.write_bytes(b"additional receipt\n")
    (root / "mapped-extra").write_bytes(work.as_posix().encode())
    profile = root / "profile"
    projects = profile / "projects.json"
    write(projects, dict(version=1, activeProject="p", executionMode="serial",
                         projects=[dict(id="p", name="Local project", path=local.as_posix())]))
    launch("extra-setup")
    saved = read(projects)
    row, = saved["projects"]
    assert row["rootDriveIdentity"] == "" and Path(row["path"]) == local
    extra, = row["additionalDirectories"]
    assert Path(extra) == work and Path(row["directoryDriveIdentities"][extra]) == share
    session, = read(profile / "sessions.json")["sessions"]
    assert session["id"] == MAIN and session["threadId"]
    trace = root / "instruction-trace.jsonl"
    before = trace.read_bytes()
    turn, = [r for r in map(json.loads, before.splitlines()) if r["method"] == "turn/start"]
    assert list(map(Path, turn["context"]["workspace_roots"])) == [local, work]
    row["directoryDriveIdentities"][extra] = "//fixture.invalid/share-" + uuid.uuid4().hex
    write(projects, saved)
    launch("extra-mismatch")
    assert read(projects)["projects"] == [row] and proof.read_bytes() == b"additional receipt\n"
    assert trace.read_bytes() == before, "Cross-volume remap reached thread/start, resume or turn/start"
    restored, = read(profile / "sessions.json")["sessions"]
    assert restored["threadId"] == session["threadId"]


def run(root, work, share, agent, driver, mock, *, extra=False):
    profile, plugins, project = root / "profile", root / "plugins", work / "p"
    offline_profile(profile)
    shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module",
                    ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
    (plugins / "Logic/View").mkdir()
    shutil.copy2(driver, plugins / "Logic/View")
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("AGENT", "CODEX_", "GIT_", "PYTHON"))}
    env.update(QT_QPA_PLATFORM="offscreen", AGENTAPP_DATA_DIR=str(profile), AGENTAPP_CODEX_EXE=str(mock),
               AGENTAPP_PYTHON=sys.executable, AGENT_PROTOCOL_DIR=str(root), AGENT_PROTOCOL_PYTHON=sys.executable,
               AGENT_PROTOCOL_SCRIPT=str(Path(__file__).with_name("ExecutionProtocolServer.py").resolve()),
               HOME=str(root), USERPROFILE=str(root), GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
               PYTHONDONTWRITEBYTECODE="1", NO_PROXY="127.0.0.1,localhost", GIT_TERMINAL_PROMPT="0")

    def launch(phase):
        (root / "mapped-phase").write_text(phase, encoding="ascii")
        log = root / (phase + ".log")
        with log.open("wb") as output:
            child = subprocess.run([str(agent), f"--plugin-dir={plugins}"], env=env, cwd=root,
                                   stdout=output, stderr=subprocess.STDOUT, timeout=100)
        failure = root / "protocol-failure"
        if failure.exists():
            raise AssertionError(failure.read_text(encoding="utf-8")[-3000:])
        if child.returncode or b"Verified mapped project" not in log.read_bytes():
            raise AssertionError(f"{phase} exit={child.returncode:#x}\n{log.read_bytes()[-2000:].decode(errors='replace')}")
        print("Verified mapped project", phase, flush=True)

    if extra:
        return extra_identity(root, work, share, launch)
    (project / "Service").mkdir(parents=True)
    (project / "Common").mkdir()
    (project / NOTE).write_bytes(b"parcel draft\n")
    (project / "Common/team.txt").write_bytes(b"alpha\n")
    (work / "outside.txt").write_bytes(b"sibling")
    # First send must validate an existing, as yet unbound, project.
    projects = profile / "projects.json"
    write(projects, dict(version=1, activeProject="p", executionMode="serial",
                         projects=[dict(id="p", name="Mapped project", path=project.as_posix())]))
    write(profile / "sessions.json", dict(version=1, selected={"p": MAIN}, sessions=[
        dict(id=actor, name="Session " + actor, projectId="p", threadId="", approvalMode="ask",
             parentSessionId="" if actor == MAIN else MAIN, responsibility="Owner " + actor,
             relativeDirectories=dirs, relativeDirectory=dirs[0]) for actor, dirs in ROLES.items()]))
    launch("first")
    saved = read(projects)
    row, = saved["projects"]
    assert Path(row["path"]) == project
    assert Path(row["rootDriveIdentity"]) == share
    threads = {s["id"]: s["threadId"] for s in read(profile / "sessions.json")["sessions"]}
    assert set(threads) == ROLES.keys() and all(threads.values()) and len(set(threads.values())) == len(ROLES)
    ticket = profile / "collaborations/1.json"
    binding = profile / "workspaces" / hashlib.sha256(b"p").hexdigest() / "tickets/1/identity.json"
    identity = read(binding)
    assert (identity["projectId"], identity["actorId"], identity["number"]) == ("p", "a", 1)
    assert identity["writableDirectories"] == ROLES["a"] and Path(identity["projectRoot"]) == project
    assert identity["rootDriveIdentity"] == row["rootDriveIdentity"]
    signed = read(ticket)
    events = signed["events"]
    assert [(e["action"], e["actor"]) for e in events] == [
        ("create", MAIN), ("accept", "a"), ("deliver", "a"), ("sign", MAIN)]
    snapshot = events[2]["snapshot"]
    archive, = (profile / "change-sets").rglob("*.json")
    assert hashlib.sha256(archive.read_bytes()).hexdigest() == archive.stem == snapshot
    assert (project / NOTE).read_bytes() == FINAL.encode()
    assert (project / "Common/team.txt").read_bytes() == b"beta\n"
    assert (project / "Output" / REPORT).read_bytes() == FINAL.encode()
    assert not (project / "outside.txt").exists() and not (project / "Output/denied.md").exists()
    assert (work / "outside.txt").read_bytes() == b"sibling"
    launch("restart")
    assert {s["id"]: s["threadId"] for s in read(profile / "sessions.json")["sessions"]} == threads
    assert read(projects)["projects"] == saved["projects"]
    trace = root / "instruction-trace.jsonl"
    rows = [json.loads(line) for line in trace.read_bytes().splitlines()]
    assert {r["thread"] for r in rows if r["method"] == "thread/resume"} >= {threads[MAIN], threads["a"]}
    turns = [r for r in rows if r["method"] == "turn/start"]
    assert [(r["context"]["id"], r["automatic"]) for r in turns] == [
        ("a", False), ("b", False), (MAIN, False), ("a", True), (MAIN, True), ("a", False), (MAIN, False)]
    for r in rows:
        actor, = [k for k, v in threads.items() if v == r["thread"]]
        roots = [project / d for d in ROLES[actor]]
        if r["method"] != "turn/start":
            assert Path(r["cwd"]) == roots[0]
        elif not r["automatic"] or actor != MAIN:
            assert list(map(Path, r["context"]["workspace_roots"])) == roots
            assert Path(r["context"]["output_directory"]) == project / "Output"
    # Substitute only the stored identity, never change a real mapping.
    row["rootDriveIdentity"] = "//fixture.invalid/share-" + uuid.uuid4().hex
    write(projects, saved)
    before = trace.read_bytes()
    launch("mismatch")
    assert trace.read_bytes() == before, "A different mapped share opened a thread or started a turn"
    assert read(projects)["projects"] == [row] and read(ticket) == signed and read(binding) == identity
    assert (project / NOTE).read_bytes() == FINAL.encode() and (work / "outside.txt").read_bytes() == b"sibling"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("agent", "driver", "mock", "scratch"):
        parser.add_argument(key, type=Path)
    parser.add_argument("--mapped-parent", required=True)
    parser.add_argument("--extra-identity", action="store_true")
    args = parser.parse_args()
    agent, driver, mock = (p.resolve(strict=True) for p in (args.agent, args.driver, args.mock))
    if not __debug__ or agent.stem != "AgentAppTestHost" or mock.stem != "AgentExecutionProtocolHost":
        parser.error("Requires enabled assertions, the test host and the offline protocol fixture")
    scratch = checked_path(args.scratch.absolute(), 3)
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=filesystem_path(scratch)) as tmp, workspace(args.mapped_parent) as dirs:
        run(native_path(tmp), *dirs, agent, driver, mock, extra=args.extra_identity)
