"""Test filtered Git delivery through the desktop's real dynamic tool and dispatch services."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import uuid


IGNORED = "autogen.cpp"
TRACKED = "tracked.go"
NEW = "new.go"
FILES = {TRACKED: "package example\nconst A = 1\n", NEW: "package example\nconst B = 2\n"}


def check_turn(kind, actor, ticket, order, call):
    if kind == "execute":
        assert actor == order["responder"] and order["status"] == "accepted", order
        for path, content in [(IGNORED, "int ignored;"), (NEW, FILES[NEW])]:
            result = call("ticket_create_file", {"path": path, "content": content})
            assert result["status"] == "added", result
        delivery = dict(ticket, action="deliver", note="Source attachments", path_base="project")

        def reject(paths, offending_path):
            error = call("collaboration_request", dict(delivery, paths=paths), expect_error=True)
            assert offending_path in error, error
            current = call("collaboration_inbox", {"number": ticket["number"]})
            assert (current["status"], current["revision"], current["delivery_version"]) == ("accepted", 2, 0), current
            assert [e["action"] for e in current["events_newest_first"]] == ["accept", "create"], current

        reject([IGNORED], IGNORED)
        reject([NEW, TRACKED, IGNORED], IGNORED)
        if os.getenv("AGENT_DELIVERY_BUILD") == "1":
            args = {"system": "go", "cwd": "."}
            first = call("ticket_build", args)
            assert first["ok"] and "input_files" not in first, first
            # An edited source and a new, non-ignored path must both invalidate the old proof.
            previous = call("ticket_read_file", {"path": TRACKED})
            patch = {"path": TRACKED, "expected_version": previous["version"],
                     "old_text": "A = 0", "new_text": "A = 1"}
            assert call("ticket_apply_patch", patch)["ok"]
            reject([NEW, TRACKED], TRACKED)
            late = "late.go"
            assert call("ticket_create_file", {"path": late, "content": "package example\n"})["ok"]
            reject([NEW, late], late)
            rebuilt = call("ticket_build", args)
            assert rebuilt["ok"] and rebuilt["candidate_version"] != first["candidate_version"], rebuilt
            assert "input_files" not in rebuilt
        receipt = call("collaboration_request", dict(delivery, paths=list(FILES)))
        assert (receipt["status"], receipt["revision"], receipt["delivery_version"]) == ("delivered", 3, 1), receipt
    else:
        assert kind == "review" and actor == order["requester"] and order["status"] == "delivered", order
        delivery = call("collaboration_inbox", {"number": ticket["number"], "delivery_version": 1})
        assert {f["path"]: f["sha256"] for f in delivery["files"]} == {
            path: hashlib.sha256(content.encode()).hexdigest() for path, content in FILES.items()}, delivery
        # A manifest is not a content review. Reading one attachment cannot
        # authorize signing the other, even on a standard collaboration.
        for path, expected in FILES.items():
            rejected = call("collaboration_request", dict(ticket, action="sign"), expect_error=True)
            assert path in rejected, rejected
            opened = call("collaboration_inbox", {"number":ticket["number"], "delivery_version":1, "path":path})
            assert opened["file"]["text"] == expected, opened
        receipt = call("collaboration_request", dict(ticket, action="sign"))
        assert (receipt["status"], receipt["revision"]) == ("signed", 4), receipt


if __name__ == "__main__":
    from CheckOutputLimitRecovery import read, run, seed, verify_signed

    agent, host, scratch = (Path(arg).resolve() for arg in sys.argv[1:4])
    build = sys.argv[4:] == ["--build"]
    os.environ["AGENT_DELIVERY_BUILD"] = "1" if build else "0"
    root = scratch / uuid.uuid4().hex[:12]
    seed(root)
    (root / "profile/collaborations/2.json").unlink()
    project = root / "project"
    # A caller running from a Git hook may have exported its own work tree and index.
    for key in ("GIT_DIR", "GIT_COMMON_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY"):
        os.environ.pop(key, None)
    subprocess.run(["git", "init", "--quiet"], cwd=project, check=True)
    (project / TRACKED).write_bytes(b"package example\nconst A = 42\n")
    # Both names match the ignore rules, but Git still includes the indexed file.
    (project / ".gitignore").write_text(f"!{NEW}\n{IGNORED}\n{TRACKED}\n", encoding="utf-8")
    subprocess.run(["git", "add", "-f", "--", TRACKED], cwd=project, check=True)
    (project / "go.mod").write_bytes(b"module example\n\ngo 1.22\n")
    initial = FILES[TRACKED].replace("A = 1", "A = 0") if build else FILES[TRACKED]
    (project / TRACKED).write_bytes(initial.encode())
    run(agent, host, root, "delivery-inputs", "initial", timeout=120 if build else 20)
    verify_signed(root)
    # Rejected deliveries must not leave unreferenced attachment snapshots behind.
    events = read(root / "profile/collaborations/1.json")["events"]
    snapshot, = [event["snapshot"] for event in events if event["action"] == "deliver"]
    archives = list((root / "profile/change-sets").rglob("*.json"))
    assert len(archives) == 1 and archives[0].stem == snapshot, (snapshot, archives)
    assert hashlib.sha256(archives[0].read_bytes()).hexdigest() == snapshot, archives[0]
    assert (project / IGNORED).read_text(encoding="utf-8") == "int ignored;"
    print(f"Verified ignored and included source attachments in {root}")
