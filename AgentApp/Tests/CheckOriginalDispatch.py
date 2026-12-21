"""Opt-in admission audit. Only --verify-publication creates one temporary, neutral output."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import uuid

from CheckNativeMemoryIsolation import prepare_driver
from SessionTaskFixture import temporary_directory
from TestModelFixture import offline_profile


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def encode(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(",", ":")).encode()


def terminal_status(source, binding, turn):
    """Keep only the outcome of the one execution selected by the saved binding."""
    thread = binding["sessions"][1]["threadId"]
    assert str(uuid.UUID(thread)) == thread
    sessions = source / "codex" / "sessions"
    pattern = "[0-9][0-9][0-9][0-9]/[0-9][0-9]/[0-9][0-9]/rollout-*-" + thread + ".jsonl"
    matches = list(sessions.glob(pattern))
    if len(matches) != 1 or matches[0].resolve(strict=True) != matches[0] or not stat.S_ISREG(matches[0].lstat().st_mode):
        raise ValueError("Expected a unique, unredirected native worker history")
    status = None
    with matches[0].open("rb") as stream:
        for line in stream:
            row = json.loads(line)
            if row.get("type") != "event_msg":
                continue
            payload = row.get("payload", {})
            if payload.get("turn_id") != turn or payload.get("type") not in ("task_complete", "turn_aborted"):
                continue
            if status is not None:
                raise ValueError("Ambiguous native terminal evidence")
            if payload["type"] == "turn_aborted":
                status = "interrupted"
            elif payload.get("error") is None:
                status = "completed"
            elif isinstance(payload["error"], dict) and payload["error"]:
                status = "failed"
            else:
                raise ValueError("Invalid native failure evidence")
    if status is None:
        raise ValueError("Missing native terminal evidence")
    return status


def clean_probe(profile, binding, nonce):
    """Remove precisely the one new file, including when the isolated host failed after creating it."""
    route = profile / "probe-path"
    if not route.exists():
        return None
    logical = route.read_text(encoding="utf-8")
    prefix, *parts = logical.split("/")
    if (prefix != "@output" or not parts or parts[-1] != f"agentapp-probe-{nonce}.txt"
            or any(p in ("", ".", "..") or "\\" in p or ":" in p for p in parts)):
        raise ValueError("Untrusted probe path")
    root = Path(binding["project"]["outputDirectory"])
    path = root.joinpath(*parts)
    try:
        info = path.lstat()
    except FileNotFoundError:
        return None
    expected = f"AgentApp output check {nonce}\n".encode()
    if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_size != len(expected)
            or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
            or path.resolve(strict=True) != root.resolve(strict=True).joinpath(*parts)):
        raise RuntimeError("Refusing cleanup of a changed or redirected probe")
    if os.name == "nt":
        # Deny concurrent replacements and unlink the verified handle, never a second path lookup.
        import ctypes
        from ctypes import wintypes
        import msvcrt
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        create = kernel.CreateFileW
        create.restype = wintypes.HANDLE
        create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                           wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        handle = create(str(path), 0x80010000, 0, None, 3, 0x00200000, None)  # read + delete, open reparse point
        if handle == wintypes.HANDLE(-1).value:
            raise ctypes.WinError(ctypes.get_last_error())
        with os.fdopen(msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY), "rb") as stream:
            if not os.path.samestat(info, os.fstat(stream.fileno())) or stream.read(len(expected)+1) != expected:
                raise RuntimeError("Probe identity or content changed")
            remove = wintypes.BOOL(1)
            if not kernel.SetFileInformationByHandle(wintypes.HANDLE(handle), 4, ctypes.byref(remove),
                                                     ctypes.sizeof(remove)):  # FileDispositionInfo
                raise ctypes.WinError(ctypes.get_last_error())
    else:
        with path.open("rb") as stream:
            if stream.read(len(expected)+1) != expected or not os.path.samestat(path.lstat(), os.fstat(stream.fileno())):
                raise RuntimeError("Probe identity or content changed")
            path.unlink()
    assert not os.path.lexists(path)
    return dict(sha256=digest(expected), pathSha256=digest(logical.encode()))


def records(profile, number, check_admission):
    def read(path):
        info = path.lstat()
        if (not stat.S_ISREG(info.st_mode) or info.st_size > 16 * 1024 * 1024
                or path.resolve(strict=True) != path):
            raise ValueError("Unsafe record")
        return path.read_bytes()

    original = read(profile / "collaborations" / f"{number}.json")
    ledger = json.loads(read(profile / "collaboration-dispatch.json"))
    selected = {key: [row for row in ledger[key] if row.get("number") == number] for key in ("jobs", "turns")}
    binding = None
    if check_admission:
        order = json.loads(original)
        project, lead, worker = order["project"], order["requester"], order["responder"]
        projects = json.loads(read(profile / "projects.json"))
        members = json.loads(read(profile / "sessions.json"))
        assert projects["version"] == members["version"] == 1
        row, = (p for p in projects["projects"] if p["id"] == project)
        location = {k: row[k] for k in ("id", "path", "outputDirectory", "rootDriveIdentity")}
        assert all(isinstance(v, str) for v in location.values())
        assert all(Path(location[k]).is_absolute() for k in ("path", "outputDirectory"))
        output = location["outputDirectory"]
        drives = row.get("directoryDriveIdentities", {})
        if output in drives:
            assert isinstance(drives[output], str)
            location["directoryDriveIdentities"] = {output: drives[output]}
        sessions = []
        for actor, parent in ((lead, ""), (worker, lead)):
            row, = (s for s in members["sessions"] if s["id"] == actor)
            entry = {k: row[k] for k in ("id", "projectId", "threadId", "parentSessionId",
                                          "relativeDirectories", "approvalMode")}
            assert entry["projectId"] == project and entry["parentSessionId"] == parent
            assert isinstance(entry["threadId"], str) and entry["threadId"]
            assert entry["approvalMode"] in ("ask", "auto-review", "full-access")
            dirs = entry["relativeDirectories"]
            assert isinstance(dirs, list) and dirs and all(isinstance(d, str) and d for d in dirs)
            assert row["relativeDirectory"] == dirs[0]
            sessions.append(entry)
        assert sessions[0]["threadId"] == order["origin"]["thread"] != sessions[1]["threadId"]
        binding = dict(project=location, sessions=sessions)
    return original, dict(version=ledger["version"], **selected), binding


def audit(args, root, original, ledger, binding):
    order = json.loads(original)
    job, = ledger["jobs"]
    turn, = ledger["turns"]
    project, lead, worker = order["project"], order["requester"], order["responder"]
    revision = order["workflowSummary"]["revision"]
    events = order["events"]
    assert order["number"] == args.ticket and revision == len(events)
    assert [(e["action"], e["actor"]) for e in events] == [("create", lead), ("accept", worker)]
    assert not any(e["paths"] or e["snapshot"] for e in events)
    assert order["origin"]["userRequest"].strip() and order["acceptance"].strip()
    assert (job["phase"], job["deliveryVersion"]) == ("blocked", 0)
    assert job["turn"] and not turn["unfinished"]
    for row in (job, turn):
        assert (row["owner"], row["revision"], row["kind"], row["turn"]) == (worker, revision, "execute", job["turn"])
    exe = args.agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    command, env = prepare_driver(args.agent, args.driver, exe, root)
    profile = root / "profile"
    offline_profile(profile)
    empty = root / "empty"
    empty.mkdir()
    if binding:
        # No active project: RestoreSelection must not try to open either real thread.
        location = dict(binding["project"], name="Offline")
        sessions = [dict(item, name=item["id"], responsibility=item["id"],
                         relativeDirectory=item["relativeDirectories"][0]) for item in binding["sessions"]]
        env["AGENT_AUDIT_BINDING_SHA256"] = digest(encode(binding))
        if args.verify_publication:
            env["AGENT_VERIFY_PUBLICATION"] = uuid.uuid4().hex
    else:
        location = dict(id=project, name="Offline", path=empty.as_posix())
        sessions = [dict(id=actor, projectId=project, parentSessionId="" if actor == lead else lead,
                         name=actor, responsibility=actor, relativeDirectories=["."], relativeDirectory=".",
                         threadId=order["origin"]["thread"] if actor == lead else "", approvalMode="ask")
                    for actor in (lead, worker)]
    (profile / "projects.json").write_bytes(encode(dict(version=1, activeProject="" if binding else project,
                                                        executionMode="serial", projects=[location])))
    (profile / "sessions.json").write_bytes(encode(dict(version=1, selected={project: worker}, sessions=sessions)))
    (profile / "collaborations").mkdir()
    (profile / "collaborations" / f"{args.ticket}.json").write_bytes(original)
    (profile / "collaboration-dispatch.json").write_bytes(encode(ledger))
    trap = root / "unexpected.py"
    trap.write_text("from pathlib import Path\nPath(__file__).with_suffix('.started').touch()\n", encoding="ascii")
    env.update(AGENTAPP_CODEX_EXE=str(args.protocol), AGENT_PROTOCOL_PYTHON=sys.executable,
               AGENT_PROTOCOL_SCRIPT=str(trap), AGENT_DISPATCH_PASS="audit", AGENT_AUDIT_TICKET=str(args.ticket),
               AGENT_AUDIT_SHA256=digest(original), AGENTAPP_STARTUP_TRACE="1", QT_FORCE_STDERR_LOGGING="1")
    probe = None
    if args.verify_publication:
        server = Path(__file__).resolve().with_name("OriginalDispatchProtocol.py")
        assert server.is_file()
        script = root / "publication.py"
        # The adapter deliberately strips non-protocol environment variables.
        settings = {k: env[k] for k in ("AGENT_AUDIT_TICKET", "AGENTAPP_DATA_DIR", "AGENT_VERIFY_PUBLICATION")}
        settings["AGENT_AUDIT_TURN_STATUS"] = terminal_status(args.source_profile.resolve(strict=True), binding, job["turn"])
        script.write_text("import os, runpy, sys\nfrom pathlib import Path\n"
                          f"os.environ.update({settings!r})\n"
                          "profile = Path(os.environ['AGENTAPP_DATA_DIR'])\n"
                          "os.environ['AGENT_AUDIT_OUTPUT_PATH'] = (profile / 'probe-path').read_text(encoding='utf-8')\n"
                          f"sys.path.insert(0, {str(server.parent)!r})\n"
                          f"runpy.run_path({str(server)!r}, run_name='__main__')\n", encoding="utf-8")
        env["AGENT_PROTOCOL_SCRIPT"] = str(script)
    started = profile / ("probe-started-" + env["AGENT_VERIFY_PUBLICATION"]) if args.verify_publication else trap.with_suffix(".started")
    try:
        child = subprocess.run(command, cwd=root, env=env, stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=55)
    except subprocess.TimeoutExpired:
        raise AssertionError(f"Audit timed out; admitted={(profile / 'probe-path').is_file()} "
                             f"started={started.exists()}") from None
    finally:
        if args.verify_publication:
            probe = clean_probe(profile, binding, env["AGENT_VERIFY_PUBLICATION"])
    if child.returncode or b"Verified dispatch delivery audit" not in child.stdout:
        # Only emit the driver's fixed invariant names and the anonymous startup stages.
        diagnostics = []
        for raw in child.stdout.splitlines():
            line = raw.decode("utf-8", "replace")
            if line.startswith("Dispatch audit failed:") or (
                    line.startswith("AgentApp startup pid=") and "event=failed" in line):
                diagnostics.append(line)
            elif line.startswith("AgentApp: "):
                plugin = re.search(r"([A-Za-z0-9_]+\.(?:dll|so|dylib)):", line)
                stage = re.search(r"(?:Load|BeforeInitialize|Initialize|LaunchFinished|Launch) ", line)
                diagnostics.append("Plugin failure " + (stage[0] if stage else "") +
                                   (plugin[1] if plugin else "unknown"))
        raise AssertionError(f"Audit exit={child.returncode:#x} started={started.exists()}\n"
                             + "\n".join(diagnostics))
    assert not trap.with_suffix(".started").exists() and not any(empty.iterdir())
    assert not (profile / "budget/provider-usage.jsonl").exists()
    copied, copied_ledger, copied_binding = records(profile, args.ticket, args.check_admission)
    assert copied_binding == binding
    if not args.verify_publication:
        assert copied == original and copied_ledger == ledger
    admission = {}
    if binding:
        prefix = b"Dispatch admission "
        result, = (json.loads(line[len(prefix):]) for line in child.stdout.splitlines() if line.startswith(prefix))
        assert result == dict(canContinue=True, workspacePrepared=True, externalOnly=True)
        admission = dict(bindingSha256=digest(encode(binding)), protocolStarted=args.verify_publication, **result)
    if args.verify_publication:
        assert started.is_file()
        prefix = b"Dispatch probe "
        evidence, = (json.loads(line[len(prefix):]) for line in child.stdout.splitlines() if line.startswith(prefix))
        assert probe and probe == evidence
        isolated = json.loads(copied)
        assert isolated["events"][:-1] == events and isolated["origin"] == order["origin"]
        assert all(isolated[k] == order[k] for k in ("number", "project", "title", "acceptance", "requester", "responder"))
        event = isolated["events"][-1]
        assert event["action"] == "deliver" and event["actor"] == worker and event["snapshot"]
        nonce = env["AGENT_VERIFY_PUBLICATION"]
        thread = binding["sessions"][1]["threadId"]
        turn_id, create_id = "probe-" + nonce, "create-" + nonce
        assert event["operation"] == "dynamic:" + digest(encode([worker, thread, turn_id, "deliver-" + nonce]))
        name, = event["paths"]
        assert name.startswith("@output/") and digest(name.encode()) == probe["pathSha256"]
        file_id = digest("\0".join((thread, turn_id, create_id)).encode())
        receipt = json.loads((profile / "project-tool-runs" / digest(worker.encode()) / (file_id + ".json")).read_bytes())
        assert (receipt["session"], receipt["thread"], receipt["turn"], receipt["id"]) == (worker, thread, turn_id, create_id)
        assert (receipt["name"], receipt["status"], receipt["ticketNumber"], receipt["ticketRevision"]) == (
            "ticket_create_file", "completed", args.ticket, revision)
        output = binding["project"]["outputDirectory"]
        summary = json.loads(receipt["summary"])
        assert receipt["outputDirectory"] == output and re.fullmatch("[0-9a-f]{64}", receipt["publicationId"])
        assert summary["path"] == name and summary["version"] == probe["sha256"]
        assert Path(summary["output_path"]) == Path(output) / name.removeprefix("@output/")
        admission["isolatedPublication"] = dict(
            probe, status="delivered", deliveryVersion=sum(e["action"] == "deliver" for e in isolated["events"]),
            snapshotId=event["snapshot"], snapshotVerified=True, signed=False, removed=True,
            logicalPath=name, outputDirectory=output, previousStatus=settings["AGENT_AUDIT_TURN_STATUS"],
            executionTurns=1, turnId=receipt["turn"], writeCallId=receipt["id"], writeReceiptId=file_id,
            publicationId=receipt["publicationId"])
    return dict(number=args.ticket, revision=revision, status="accepted", phase="blocked", deliveryVersion=0,
                attachments=0, signRejected=True, goalCompleted=False, goalStatus="blocked",
                goalConfirmationRejected=True, resubmissions=0,
                orderSha256=digest(original), dispatchSelectionSha256=digest(encode(ledger)), **admission)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("agent", "driver", "protocol"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--source-profile", type=Path, required=True)
    parser.add_argument("--ticket", type=int, required=True)
    parser.add_argument("--check-admission", action="store_true",
                        help="Check the saved external grant and prepare isolated metadata without sending or publishing")
    parser.add_argument("--verify-publication", action="store_true",
                        help="Also create and remove one neutral probe in the configured external destination; "
                             "archive only in the disposable profile and never sign")
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    args.check_admission |= args.verify_publication
    if not __debug__ or args.ticket <= 0:
        parser.error("Requires assertions and a positive ticket number")
    for key, stem in (("agent", "agentapptesthost"), ("driver", "zdispatchdeliveryview"),
                      ("protocol", "agentexecutionprotocolhost")):
        path = getattr(args, key).resolve(strict=True)
        if path.stem.casefold() != stem or not path.is_file():
            parser.error("Requires the isolated test host, delivery view and protocol trap")
        setattr(args, key, path)
    source, scratch = args.source_profile.resolve(strict=True), args.scratch.resolve()
    if source == scratch or source in scratch.parents or scratch in source.parents:
        parser.error("Source and scratch must be disjoint")
    before = records(source, args.ticket, args.check_admission)
    if args.check_admission:
        for key in ("path", "outputDirectory"):
            target = Path(os.path.normpath(before[2]["project"][key]))
            if scratch == target or target in scratch.parents or scratch in target.parents:
                parser.error("Scratch must be outside the project and its output")
    scratch.mkdir(parents=True, exist_ok=True)
    try:
        with temporary_directory(dir=scratch) as directory:
            report = audit(args, directory, *before)
    finally:
        if records(source, args.ticket, args.check_admission) != before:
            raise RuntimeError("Source records changed during the audit")
    print(encode(dict(report, sourceUnchanged=True)).decode())


if __name__ == "__main__":
    main()
