"""Drive an isolated desktop through a disconnect and a full restart."""
import hashlib
import json
from pathlib import Path
import tempfile

from DesktopFixture import arguments, project_id, run


def recovery_path(root, thread="primary"):
    key = hashlib.sha256(thread.encode("utf-8")).hexdigest()
    return root / "profile" / f"input-recovery-{key}.json"


def transfer_cases(args, root, peer):
    path = recovery_path(root)

    def launch(phase):
        (root / "phase").write_text(phase, encoding="ascii")
        result = run(args, root, peer, env={"AGENT_SESSION_PASS": phase})
        assert b"Native session verified" in result.stdout
        if not path.exists():
            return {}
        data = json.loads(path.read_bytes())
        assert data["version"] == 1 and data["threadId"] == "primary"
        return data["record"]

    assert not launch("transfer-changed")
    # The peer observes and validates the on-disk intent before it drops
    # either reply. Reuse those exact bytes as crash images on a cold boot.
    unknown = launch("transfer-delete")
    assert unknown["state"] == "unknown"
    withdrawn = launch("transfer-steer")
    assert withdrawn["state"] == "withdrawn"
    assert withdrawn["id"] != unknown["id"]
    assert not launch("transfer-review")
    accepted = launch("transfer-accepted")
    assert accepted["state"] == "withdrawn"
    saved = path.read_bytes()
    assert not launch("transfer-review")
    path.write_bytes(saved)
    assert not launch("transfer-receipt")
    assert not launch("transfer-ended")
    # One live reconnect and one cold launch from the same interrupted submission.
    assert not launch("transfer-direct")
    crash = (root / "direct-crash.json").read_bytes()
    lost = json.loads(crash)["record"]
    assert lost["state"] == "direct" and "queuedSubmissionId" not in lost
    assert lost["clientUserMessageId"] == (root / "last-direct-id").read_text(encoding="ascii")
    path.write_bytes(crash)
    assert not launch("transfer-direct-receipt")
    submitted = launch("transfer-submit")
    assert submitted["state"] == "submission" and not {"turnId", "queuedSubmissionId"} & submitted.keys()
    assert submitted["clientUserMessageId"] == (root / "last-submit-id").read_text(encoding="ascii")
    crash = path.read_bytes()
    selection = root / "profile/thread-preferences.json"
    saved_selection = selection.read_bytes()
    assert not launch("page-safety")
    assert (root / "page-safe").is_file()
    selection.write_bytes(saved_selection)
    path.write_bytes(crash)
    wrong = json.loads(crash)
    wrong["record"]["scope"] = hashlib.sha256(b"another-root").hexdigest()
    path.write_text(json.dumps(wrong), encoding="utf-8")
    before = path.read_bytes()
    assert launch("transfer-scope") == wrong["record"] and path.read_bytes() == before
    assert not launch("transfer-isolate")
    assert before in [p.read_bytes() for p in path.parent.glob("quarantine-input-*.json")]
    path.write_bytes(crash)
    assert not launch("transfer-submit-queued")
    path.write_bytes(crash)
    assert not launch("transfer-submit-receipt")
    calls = [json.loads(line) for line in (root / "rpc.jsonl").read_bytes().splitlines()]
    actions = [(row["kind"], row["action"], row.get("page", row.get("state"))) for row in calls
               if row["kind"].startswith("transfer-")]
    assert actions == [
        ("transfer-changed", "snapshot", 1), ("transfer-changed", "snapshot", 2),
        ("transfer-changed", "snapshot", 3), ("transfer-changed", "snapshot", 4),
        ("transfer-delete", "snapshot", 1), ("transfer-delete", "snapshot", 2),
        ("transfer-delete", "thread/queue/delete", "unknown"),
        ("transfer-steer", "snapshot", 1), ("transfer-steer", "snapshot", 2),
        ("transfer-steer", "thread/queue/delete", "unknown"),
        ("transfer-steer", "turn/steer", "withdrawn"),
        ("transfer-accepted", "snapshot", 1), ("transfer-accepted", "snapshot", 2),
        ("transfer-accepted", "thread/queue/delete", "unknown"),
        ("transfer-accepted", "turn/steer", "withdrawn"),
        ("transfer-accepted", "disconnect", None),
        ("transfer-ended", "snapshot", 1), ("transfer-ended", "snapshot", 2),
        ("transfer-ended", "thread/queue/delete", "unknown"),
        ("transfer-ended", "turn/steer", "withdrawn"),
        ("transfer-ended", "turn/interrupt", None),
        ("transfer-direct", "turn/steer", 0), ("transfer-direct", "turn/steer", 1),
        ("transfer-direct", "turn/steer", 2), ("transfer-direct", "turn/steer", 3),
        ("transfer-submit", "thread/queue/add", None),
    ], actions


def access_cases(args, root, peer):
    path = root / "profile/thread-preferences.json"
    saved = path.read_bytes()
    prefs = json.loads(saved)
    assert prefs["readOnly"] == [] and set(prefs["fullAccess"]) == {"primary"}
    assert len(bytes.fromhex(prefs["fullAccess"]["primary"])) == 32

    def launch(phase):
        (root / "phase").write_text(phase, encoding="ascii")
        result = run(args, root, peer, env={"AGENT_SESSION_PASS": phase})
        assert b"Native session verified" in result.stdout

    # Preserve the original directory while substituting a new object at the
    # very same project path. The native thread and project IDs do not change.
    project = root / "project"
    original = root / "original-project"
    project.rename(original)
    project.mkdir()
    try:
        launch("access-replaced")
        assert "fullAccess" not in json.loads(path.read_bytes())
    finally:
        project.rmdir()
        original.rename(project)
    corrupt = dict(prefs, fullAccess={"primary": True})
    path.write_text(json.dumps(corrupt), encoding="utf-8")
    launch("access-corrupt")
    assert json.loads(path.read_bytes()) == corrupt
    path.write_bytes(saved)
    recovery = recovery_path(root)
    for phase, damaged in (("access-unreadable", b'{"record":'),
                           ("access-damaged", b'{"version":1,"threadId":"primary","record":{"state":null}}')):
        recovery.write_bytes(damaged)
        launch(phase)
        if phase == "access-unreadable":
            assert recovery.read_bytes() == damaged
        else:
            isolated, = recovery.parent.glob("quarantine-input-*.json")
            assert not recovery.exists() and isolated.read_bytes() == damaged
    damaged = recovery_path(root, "elsewhere")
    damaged.write_bytes(b'{"record":')
    launch("access-stop")
    assert damaged.read_bytes() == b'{"record":' and not recovery.exists()
    assert json.loads(path.read_bytes())["stoppedTurns"] == {"primary": "halt"}
    launch("access-stop-unverified")
    launch("access-stop-resume")
    assert "stoppedTurns" not in json.loads(path.read_bytes())
    assert damaged.read_bytes() == b'{"record":'
    damaged.unlink()
    detached = root / "detached-project"
    try:
        launch("access-release-restrict")
        assert json.loads(path.read_bytes())["readOnly"] == ["primary"]
    finally:
        if detached.exists():
            if project.exists():
                project.rmdir()
            detached.rename(project)
    path.write_bytes(saved)
    launch("access-downgrade")
    assert json.loads(path.read_bytes())["readOnly"] == ["primary"]
    launch("access-release")
    launch("access-release-model")
    prior = path.read_bytes()
    launch("access-release-busy")
    path.write_bytes(prior)
    calls = [json.loads(line) for line in (root / "rpc.jsonl").read_bytes().splitlines()]
    assert [r["action"] for r in calls if r["kind"] == "release-busy"] == [
        "resume-primary", "resume-secondary", "ended", "unsubscribed"]
    # The first three release probes and the selected thread's resume can overlap.
    actions = [row["action"] for row in calls if row["kind"] == "release"]
    assert [op for op in actions if op.startswith("resume-")] == [
        "resume-primary", "resume-secondary", "resume-primary", "resume-secondary", "resume-primary"]
    assert [op for op in actions if not op.startswith("resume-")] == [
        "child-held", "terminal-held", "unsubscribing", "unsubscribed"]
    assert actions[-2:] == ["unsubscribed", "resume-primary"]
    restrictions = [row["action"] for row in calls if row["kind"] == "release-restrict"]
    assert restrictions[0] == "resume-primary"
    assert sorted(restrictions[1:3]) == ["resume-secondary", "unsubscribed"]
    assert restrictions[3:] == ["reattach", "read-only", "resume-primary"]
    changes = [row["action"] for row in calls if row["kind"] == "release-model"]
    assert changes[0] == "resume-primary"
    assert sorted(changes[1:3]) == ["resume-secondary", "unsubscribed"]
    assert changes[3:] == ["secondary-replacement", "reattach", "primary-replacement", "primary-fixture-model"]
    launch("access-custom")
    grant = json.loads(path.read_bytes())["customAccess"]["primary"]
    assert grant["permission"] == "profile:sample" and len(bytes.fromhex(grant["binding"])) == 32
    launch("access-custom-cold")
    named = path.read_bytes()
    for phase in ("access-custom-error", "access-custom-disconnect"):
        launch(phase)
        assert json.loads(path.read_bytes())["customAccess"]["primary"] == grant
    for phase in ("access-custom-disabled", "access-custom-deleted"):
        launch(phase)
        restricted = json.loads(path.read_bytes())
        assert "customAccess" not in restricted and restricted["readOnly"] == ["primary"]
        path.write_bytes(named)
    launch("access-custom-changed")
    path.write_bytes(saved)
    launch("access-cold")
    assert "fullAccess" not in json.loads(path.read_bytes())
    launch("access-reviewer")
    launch("access-plan")
    launch("access-rejected")
    assert "fullAccess" not in json.loads(path.read_bytes())
    launch("access-no-event")
    assert "fullAccess" not in json.loads(path.read_bytes())
    launch("access-dropped")
    assert "fullAccess" not in json.loads(path.read_bytes())
    calls = [json.loads(line) for line in (root / "rpc.jsonl").read_bytes().splitlines()]
    assert [r["state"] for r in calls if r["kind"] == "catalog"] == [
        "failed", "disconnected", "access-custom-disabled", "access-custom-deleted"]
    assert [(r["kind"], r["action"], r["permission"]) for r in calls if r["kind"].startswith("access-")] == [
        ("access-replaced", "thread/resume", "read-only"),
        ("access-corrupt", "thread/resume", "read-only"),
        ("access-unreadable", "thread/resume", "danger-full-access"),
        ("access-damaged", "thread/resume", "danger-full-access"),
        ("access-stop", "thread/resume", "danger-full-access"),
        ("access-stop-resume", "thread/resume", "danger-full-access"),
        ("access-stop-resume", "thread/queue/start", "danger-full-access"),
        ("access-downgrade", "thread/resume", "danger-full-access"),
        ("access-downgrade", "thread/settings/update", "read-only"),
        ("access-custom", "thread/resume", "read-only"),
        ("access-custom-disabled", "thread/resume", "read-only"),
        ("access-custom-deleted", "thread/resume", "read-only"),
        ("access-cold", "thread/resume", "danger-full-access"),
        ("access-cold", "thread/resume", "danger-full-access"),  # only the profile label changed
        ("access-cold", "thread/queue/add", "danger-full-access"),
        ("access-cold", "thread/settings/update", "read-only"),
        ("access-cold", "thread/settings/update", "replacement"),
        ("access-reviewer", "thread/resume", "read-only"),
        ("access-reviewer", "thread/settings/update", "danger-full-access"),
        ("access-plan", "thread/resume", "read-only"),
        ("access-plan", "thread/settings/update", "read-only"),
        ("access-rejected", "thread/resume", "read-only"),
        ("access-rejected", "thread/settings/update", "danger-full-access"),
        ("access-no-event", "thread/resume", "read-only"),
        ("access-no-event", "thread/settings/update", "danger-full-access"),
        ("access-no-event", "verify", "read-only"),
        ("access-dropped", "thread/resume", "read-only"),
        ("access-dropped", "thread/settings/update", "danger-full-access"),
    ]


def check(args, root):
    (root / "project").mkdir()
    (root / "unrelated").mkdir()
    peer = Path(__file__).with_name("SessionServer.py")
    for phase in ("fresh", "restore", "navigation", "history", "switching"):
        (root / "phase").write_text("sandbox-mismatch" if phase == "restore" else phase, encoding="ascii")
        try:
            result = run(args, root, peer, env={"AGENT_SESSION_PASS": phase})
            if phase == "fresh":
                access_cases(args, root, peer)
                transfer_cases(args, root, peer)
                (root / "phase").write_text("goals", encoding="ascii")
                goals = run(args, root, peer, env={"AGENT_SESSION_PASS": "goals"})
                assert b"Native session verified" in goals.stdout
                events = [json.loads(line) for line in (root / "rpc.jsonl").read_bytes().splitlines()]
                assert [e["request"] for e in events if e["kind"] == "collab"] == [
                    "cold", "explicit", "trust", "board", "set-1", "board", "set-2", "interrupt",
                    "set-3", "set-4", "interrupt", "board", "switched", "set-5", "interrupt",
                    "clear", "set-6", "reconnected"]
        except Exception:
            audit = root / "rpc.jsonl"
            events = [json.loads(line) for line in audit.read_bytes().splitlines()] if audit.exists() else []
            print("Session phase", phase, "recent RPCs", [r.get("method", r["kind"]) for r in events[-24:]])
            raise
        finally:
            failure = root / "server-failure.txt"
            if failure.exists():
                raise AssertionError(failure.read_text(encoding="utf-8"))
        assert b"Native session verified" in result.stdout
        metadata = json.loads((root / "profile/thread-preferences.json").read_bytes())
        assert all(not any((root / name).iterdir()) for name in ("project", "unrelated"))
        project = project_id(root, root / "project")
        assert project and project != project_id(root, root / "unrelated")
        binding = json.loads((root / "native-binding.json").read_bytes())
        assert binding["projectId"] == project and binding["modelProvider"].startswith("agentapp_")
        calls = [json.loads(line) for line in (root / "rpc.jsonl").read_bytes().splitlines()]
        if phase == "switching":
            switched = [r for r in calls if r["kind"] == phase]
            actions = {"thread/start", "thread/resume", "thread/settings/update", "turn/start", "turn/steer",
                       "turn/interrupt", "thread/queue/add", "thread/queue/start", "thread/queue/delete"}
            assert [(r["method"], r["owner"]) for r in switched if r["method"] in actions] == [
                ("thread/queue/delete", "waiting"),
                ("thread/start", None), ("thread/start", None), ("thread/settings/update", "draft-a"),
                ("thread/queue/add", "draft-a"), ("thread/queue/add", "draft-a"), ("turn/steer", "draft-a"),
                ("turn/interrupt", "draft-a"),
                ("thread/queue/add", "draft-b"), ("thread/queue/add", "draft-b"), ("thread/queue/delete", "draft-b"),
                ("thread/queue/delete", "draft-a")]
            cold = [r["method"] for r in switched if r["owner"] == "waiting"]
            assert "thread/read" in cold[cold.index("thread/queue/list") + 1:cold.index("thread/queue/delete")]
            continue
        if phase == "history":
            actions = {"thread/archive", "thread/unarchive", "thread/fork", "thread/compact/start",
                       "thread/delete", "thread/start", "turn/start"}
            assert [(r["method"], r["owner"]) for r in calls if r["kind"] == phase and r["method"] in actions] == [
                ("thread/compact/start", "source"), ("thread/archive", "spare"),
                ("thread/unarchive", "spare"), ("thread/fork", "source")]
            assert [r["selected"] for r in calls if r["kind"] == "archived-list"] == [
                None, ["outside"], ["spare"]]
            assert sum(r["kind"] == "searched" for r in calls) == 1
            assert sum(r["kind"] == "archive-preflight" for r in calls) == 3
            assert [r["attempt"] for r in calls if r["kind"] == "archive-goal"] == [1, 2, 3]
            assert not any(r["kind"] == phase and r["method"] == "thread/resume" and r["owner"] == "spare"
                           for r in calls[:next(i for i, r in enumerate(calls) if r.get("method") == "thread/archive")])
            assert metadata["selected"][project] == "branch" and "branch" in metadata["readOnly"]
            continue
        if phase == "navigation":
            assert metadata == dict(version=1, readOnly=[], namedEmpty=[], selected={}), metadata
            nav = [row for row in calls if row["kind"] == phase]
            assert any(r["kind"] == "discovery" for r in calls), "root list did not resolve its descendants"
            interaction = dict(kind="interaction", sender="primary", recipient="grandchild")
            assert [r for r in calls if r["kind"] == "interaction"] == [interaction]
            assert calls.index(interaction) < next(i for i, r in enumerate(calls) if r["kind"] == "discovery")
            assert [r["attempt"] for r in calls if r["kind"] == "descendant-check"] == [1, 2, 3]
            assert [r["attempt"] for r in calls if r["kind"] == "archived-check"] == [2, 3]
            assert [r["method"] for r in nav if r["method"] in ("thread/name/set", "thread/delete")] == [
                "thread/name/set", "thread/name/set", "thread/delete", "thread/delete"]
            assert [r["method"] for r in nav if r["method"] in ("thread/start", "turn/start")] == ["thread/start"]
            assert sum(r["kind"] == "creation-bound" for r in calls) == 1
            assert nav[-1]["method"] == "skills/list", nav
            continue
        assert metadata == dict(version=1, readOnly=["primary"], namedEmpty=[], selected={project: "primary"}), metadata
        methods = [row["kind"] for row in calls]
        for archived in (False, True):
            assert [r["directory"] for r in calls if r["kind"] == "import-search"
                    and r["archived"] is archived] == ["unrelated", "project"]
        assert methods.count("initialize") == (2 if phase == "fresh" else 4), methods
        # Active approval, two hot selections with one recheck each, explicit re-selection, reconnect.
        expected = ["read-only"] * 6 + ["danger-full-access"]
        assert [r["effective"] for r in calls if r["kind"] == "hot-resume"] == [
            "workspace-write", "read-only", "workspace-write", "workspace-write", "read-only"]
        if phase == "restore":
            expected.extend(["read-only"] * 6)  # two refusals with rechecks, valid selection, reconnect
            assert [row for row in calls if row["kind"].endswith("-mismatch")] == [
                dict(kind="sandbox-mismatch", requested="read-only", effective="workspace-write"),
                dict(kind="approval-mismatch", requested="on-request", effective="never"),
            ]
            assert [r for r in calls if r["kind"] == "recheck"] == [
                dict(kind="recheck", phase="sandbox-mismatch", requested="read-only", effective="workspace-write"),
                dict(kind="recheck", phase="approval-mismatch", requested="on-request", effective="never"),
            ]
        resumes = [row["sandbox"] for row in calls if row["kind"] == "thread/resume"]
        assert resumes == expected, resumes
        assert methods.count("thread/start") == 1 and "turn/start" not in methods and methods.count("thread/queue/add") == 6, methods
        assert methods.count("turn/interrupt") == 1
        assert [m for m in methods if m in ("thread/queue/update", "thread/queue/reorder")] == [
            "thread/queue/update", "thread/queue/reorder", "thread/queue/update"]
        edits = [r for r in calls if r["kind"] == "queue-edit"]
        assert [r["text"] for r in edits] == ["  amended  ", "adjust-t2"]
        assert edits[0]["client"] == edits[1]["client"]
        assert methods.count("thread/items/read") == (1 if phase == "fresh" else 3)
        permissions = ["readOnly", "readOnly", "workspaceWrite", "dangerFullAccess", "readOnly"]
        if phase == "restore":
            permissions.extend(["readOnly", "readOnly"])
        assert [r["permission"] for r in calls if r["kind"] == "policy"] == permissions
        assert [r["mode"] for r in calls if r["kind"] == "plan"] == ["plan", "default"]
        assert [m for m in methods if m in ("turn/steer", "thread/queue/add", "thread/queue/delete",
                                           "thread/queue/start", "turn/interrupt")] == [
            "thread/queue/add", "thread/queue/add", "thread/queue/add", "thread/queue/add",
            "thread/queue/delete", "turn/steer",
            "thread/queue/delete", "thread/queue/delete", "turn/steer",
            "thread/queue/delete", "turn/steer", "thread/queue/delete", "thread/queue/delete", "turn/interrupt",
            "thread/queue/add", "thread/queue/start", "thread/queue/add"]
        assert [(r["selected"], r.get("deleted")) for r in calls
                if r["kind"] in ("queue-removal", "steer-attempt")] == [
            ("chosen", True), ("chosen", None), ("gone", False), ("reject", True), ("reject", None),
            ("uncertain", True), ("uncertain", None), ("attachment", True), ("native-queued", True)]
        added, removed, stopped = map(methods.index, ("thread/queue/add", "thread/queue/delete", "turn/interrupt"))
        assert any(r.get("entries") == ["native-queued"] for r in calls[added:removed])
        assert any(r.get("entries") == ["native-queued", "gone", "reject", "uncertain", "attachment"]
                   for r in calls[removed:stopped])
        assert any(r.get("entries") == [] for r in calls[removed:stopped])
        assert all(row["owner"] == "primary" for row in calls if row["kind"] in ("thread/resume", "thread/queue/add", "thread/queue/start"))
        assert [row["id"] for row in calls if row["kind"] == "decision"] == [7, "7"]
        assert [row["awaiting"] for row in calls if row["kind"] == "other-project-list"] == [True, False]
        assert [row for row in calls if row["kind"] == "approval-history"] == [
            dict(kind="approval-history", owner="primary", turn="t1")]
        assert methods.index("approval-history") < methods.index("decision")
        assert any(row["kind"] == "thread/read" and row["owner"] == "worker" for row in calls)
        assert any(row["kind"] == "thread/items/list" and row["cursor"] == "rest" for row in calls)
        assert any(row["kind"] == "thread/turns/list" and row["cursor"] == "older" for row in calls)
        assert any(row["kind"] == "thread/list" and row["cursor"] == "threads-2" for row in calls)


if __name__ == "__main__":
    opts = arguments()
    with tempfile.TemporaryDirectory(dir=opts.scratch) as directory:
        check(opts, Path(directory).resolve())
