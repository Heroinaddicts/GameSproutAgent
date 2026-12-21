"""Drive an isolated desktop through a disconnect and a full restart."""
import json
from pathlib import Path
import tempfile

from DesktopFixture import arguments, run


def check(args, root):
    (root / "project").mkdir()
    (root / "unrelated").mkdir()
    peer = Path(__file__).with_name("SessionServer.py")
    for phase in ("fresh", "restore", "navigation"):
        (root / "phase").write_text("sandbox-mismatch" if phase == "restore" else phase, encoding="ascii")
        try:
            result = run(args, root, peer, env={"AGENT_SESSION_PASS": phase})
        finally:
            failure = root / "server-failure.txt"
            if failure.exists():
                raise AssertionError(failure.read_text(encoding="utf-8"))
        assert b"Native session verified" in result.stdout
        metadata = json.loads((root / "profile/thread-selections.json").read_bytes())
        assert set(metadata) == {"version", "selected", "threads"} and metadata["version"] == 1
        assert not any((root / "project").iterdir())
        calls = [json.loads(line) for line in (root / "rpc.jsonl").read_bytes().splitlines()]
        if phase == "navigation":
            assert metadata["threads"] == {} and metadata["selected"] == {}, metadata
            nav = [row for row in calls if row["kind"] == phase]
            assert any(r["kind"] == "discovery" for r in calls), "root list did not resolve its descendants"
            interaction = dict(kind="interaction", sender="primary", recipient="grandchild")
            assert [r for r in calls if r["kind"] == "interaction"] == [interaction]
            assert calls.index(interaction) < next(i for i, r in enumerate(calls) if r["kind"] == "discovery")
            assert [r["attempt"] for r in calls if r["kind"] == "descendant-check"] == [1, 2, 3]
            assert [r["method"] for r in nav if r["method"] in ("thread/name/set", "thread/delete")] == [
                "thread/name/set", "thread/name/set", "thread/delete", "thread/delete"]
            assert [r["method"] for r in nav if r["method"] in ("thread/start", "turn/start")] == ["thread/start"]
            assert sum(r["kind"] == "creation-bound" for r in calls) == 1
            assert nav[-1]["method"] == "skills/list", nav
            continue
        primary = metadata["threads"]["primary"]
        assert metadata["threads"] == {"primary": {"profileId": "chosen", "projectId": primary["projectId"],
                                                   "readOnly": True}}
        assert primary["readOnly"] is True
        assert metadata["selected"] == {primary["projectId"]: "primary"} and primary["projectId"]
        methods = [row["kind"] for row in calls]
        assert methods.count("initialize") == (2 if phase == "fresh" else 4), methods
        expected = ["read-only", "read-only", "read-only", "workspace-write"]
        if phase == "restore":
            expected.extend(["read-only"] * 4)  # two refusals, valid selection, reconnect
            assert [row for row in calls if row["kind"].endswith("-mismatch")] == [
                dict(kind="sandbox-mismatch", requested="read-only", effective="workspace-write"),
                dict(kind="approval-mismatch", requested="on-request", effective="never"),
            ]
        resumes = [row["sandbox"] for row in calls if row["kind"] == "thread/resume"]
        assert resumes == expected, resumes
        assert methods.count("thread/start") == 1 and methods.count("turn/start") == 3, methods
        assert methods.count("turn/interrupt") == 1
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
