"""Drive an isolated desktop through a disconnect and a full restart."""
import json
from pathlib import Path
import tempfile

from DesktopFixture import arguments, project_id, run


def check(args, root):
    (root / "project").mkdir()
    (root / "unrelated").mkdir()
    peer = Path(__file__).with_name("SessionServer.py")
    for phase in ("fresh", "restore", "navigation", "history", "switching"):
        (root / "phase").write_text("sandbox-mismatch" if phase == "restore" else phase, encoding="ascii")
        try:
            result = run(args, root, peer, env={"AGENT_SESSION_PASS": phase})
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
                ("turn/start", "draft-a"), ("thread/queue/add", "draft-a"), ("turn/interrupt", "draft-a"),
                ("turn/start", "draft-b"), ("thread/queue/add", "draft-b"), ("thread/queue/delete", "draft-b"),
                ("thread/settings/update", "draft-a"), ("thread/queue/delete", "draft-a")]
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
            assert sum(r["kind"] == "archive-preflight" for r in calls) == 1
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
        expected = ["read-only"] * 6 + ["workspace-write"]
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
        assert methods.count("thread/start") == 1 and methods.count("turn/start") == 3, methods
        assert methods.count("turn/interrupt") == 1
        permissions = ["readOnly", "readOnly", "workspaceWrite", "dangerFullAccess", "readOnly"]
        if phase == "restore":
            permissions.extend(["readOnly", "readOnly"])
        assert [r["permission"] for r in calls if r["kind"] == "policy"] == permissions
        assert [r["mode"] for r in calls if r["kind"] == "plan"] == ["plan", "default"]
        assert [m for m in methods if m in ("turn/steer", "thread/queue/add", "thread/queue/delete",
                                           "thread/queue/start", "turn/interrupt")] == [
            "thread/queue/add", "thread/queue/add", "thread/queue/delete", "turn/steer",
            "thread/queue/delete", "thread/queue/delete", "turn/steer",
            "thread/queue/delete", "turn/steer", "thread/queue/delete", "thread/queue/delete", "turn/interrupt"]
        assert [(r["selected"], r.get("deleted")) for r in calls
                if r["kind"] in ("queue-removal", "steer-attempt")] == [
            ("chosen", True), ("chosen", None), ("gone", False), ("reject", True), ("reject", None),
            ("uncertain", True), ("uncertain", None), ("attachment", True), ("native-queued", True)]
        added, removed, stopped = map(methods.index, ("thread/queue/add", "thread/queue/delete", "turn/interrupt"))
        assert any(r.get("entries") == ["native-queued"] for r in calls[added:removed])
        assert any(r.get("entries") == ["native-queued", "gone", "reject", "uncertain", "attachment"]
                   for r in calls[removed:stopped])
        assert any(r.get("entries") == [] for r in calls[removed:stopped])
        assert all(row["owner"] == "primary" for row in calls if row["kind"] in ("thread/resume", "turn/start"))
        assert [row["id"] for row in calls if row["kind"] == "decision"] == [7, "7"]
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
