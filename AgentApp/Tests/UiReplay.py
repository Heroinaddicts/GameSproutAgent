"""Exercise the real Qt controls with an isolated App Server test peer."""
import hashlib
import json
from pathlib import Path
import shutil
import tempfile

from DesktopFixture import arguments, run


def launch(args, root, expected):
    try:
        result = run(args, root, Path(__file__).with_name("UiReplayServer.py"))
    finally:
        failure = root / "server-failure.txt"
        if failure.exists():
            raise AssertionError(failure.read_text(encoding="utf-8"))
    if expected not in result.stdout:
        raise AssertionError(f"Missing workbench checkpoint {expected!r}")


def setup(root):
    (root / "project").mkdir()
    (root / "spare").mkdir()
    (root / "project" / "SKILL.md").write_text("Offline fixture\n", encoding="utf-8")


def recovery(root, thread="primary"):
    return root / "profile" / ("input-recovery-" + hashlib.sha256(thread.encode()).hexdigest() + ".json")


def main():
    args = arguments()
    with tempfile.TemporaryDirectory(prefix="workbench-", dir=args.scratch) as tmp:
        root = Path(tmp).resolve()
        setup(root)
        launch(args, root, b"ui-replay-complete")
        if (root / "verified").read_text(encoding="ascii") != "approved declined interrupted paginated":
            raise AssertionError("Missing native approvals, interruption or history RPC")
        if not (root / "replacement-created").is_file():
            raise AssertionError("Failed to create an independent thread after deleting its predecessor's service")
        assert (root / "provider-in-use").is_file(), "removed model service was not checked for live references"
        provider = json.loads((root / "ui-bindings.json").read_bytes())["other"]["modelProvider"]
        catalog = json.loads((root / "peer-providers.json").read_bytes())
        assert any(row["id"] == provider and row["baseUrl"] == "http://127.0.0.1:9/other"
                   for row in catalog["data"]), "removed a provider still used by the second thread"
        if not (root / "child-declined").is_file():
            raise AssertionError("Child approval did not reach the native peer")
        if not (root / "descendants-loaded").is_file():
            raise AssertionError("Reconnected session tree omitted native descendant pages")
        if not (root / "searched").is_file() or not (root / "archives-read").is_file():
            raise AssertionError("The project history menus did not query the native server")
        if not (root / "revoked").is_file():
            raise AssertionError("Missing native permission revocation after reconnect")
        for guard in ("list", "create", "branch", "receipt", "diff", "edit", "queue", "thinking",
                      "access", "resume-access", "guide-start", "guide-failed", "steer-receipt", "immediate", "output",
                      "catalog-late", "stale-order", "noncurrent", "select-parent",
                          "approve-held", "auth-recovery", "auto-review", "answer-held", "replace-diff", "queue-aba", "held-guide", "held-edit"):
            if not (root / (guard + "-released")).is_file():
                raise AssertionError(f"Missing UI guard for pending {guard}")
        if not (root / "initial-page").exists() or not (root / "output-requested").exists():
            raise AssertionError("Missing native resume page or deferred tool output")
        for operation in ("read-marked","queue-edited","body-found","disable-skill","enable-skill",
                          "terminal-ended","terminals-cleaned","hit-located","markdown-located","custom-selected","custom-reset",
                          "goals-checked","board-read","hook-trusted","board-switch-released",
                          "board-offset-released","board-total-released","hooks-rename-released","hooks-reopened"):
            assert (root / operation).is_file(), f"Missing native operation: {operation}"
        if not (root / "deleted").is_file() or not (root / "project" / "SKILL.md").is_file():
            raise AssertionError("Expected one confirmed native deletion and preservation of project files")
        if json.loads((root / "peer-projects.json").read_bytes()):
            raise AssertionError("The native project deletion was not confirmed")
        for thread in ("primary", "worker", "inspector", "other", "planning-fork"):
            assert (root / ("queue-checked-" + thread)).is_file(), "removal skipped a native queue"
        print("Detached metadata reads:", sorted(p.name.removeprefix("detached-read-")
                                                 for p in root.glob("detached-read-*")))
        assert (root / "retired-spare").is_dir()
        preferences = json.loads((root / "profile/thread-preferences.json").read_bytes())
        if (set(preferences) != {"version", "selected", "readOnly", "namedEmpty"} or preferences["version"] != 1 or
                not isinstance(preferences["selected"], dict) or preferences["readOnly"] != ["planning-fork"] or
                preferences["namedEmpty"]):
            raise AssertionError("Unexpected thread preferences after removing the renamed empty thread")
        evidence = args.scratch / "evidence"
        evidence.mkdir(exist_ok=True)
        for name in ("approval.png", "file-approval.png", "workbench.png", "queue.png", "narrow.png", "fork.png",
                     "activities.png", "activities-narrow.png", "thinking-narrow.png", "immediate-narrow.png",
                     "goal.png","message-board.png","hooks.png","rea-local.png","inventory.png","skills.png","profiles.png","terminals.png","search-hit.png"):
            source = root / name
            if not source.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"):
                raise AssertionError(f"Invalid offscreen capture: {name}")
            print(shutil.copyfile(source, evidence / name))
    with tempfile.TemporaryDirectory(prefix="stopped-", dir=args.scratch) as tmp:
        root = Path(tmp).resolve()
        setup(root)
        (root / "stop-case").touch()
        launch(args, root, b"ui-replay-queue")
        assert (root / "model-changed").is_file() and (root / "model-change-released").is_file()
        assert (root / "stale-stop-protected").is_file() and (root / "advance-released").is_file()
        assert (root / "held-start-released").is_file() and (root / "held-remove-released").is_file()
        assert (root / "start-queued.png").read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
        print(shutil.copyfile(root / "start-queued.png", evidence / "start-queued.png"))
    for recorded in (False, True):
        with tempfile.TemporaryDirectory(prefix="submission-", dir=args.scratch) as tmp:
            root = Path(tmp).resolve()
            setup(root)
            (root / "submission-case").touch()
            if recorded:
                (root / "direct-recorded").touch()
            launch(args, root, b"ui-replay-submission")
            assert not recovery(root).exists()
    with tempfile.TemporaryDirectory(prefix="recover-", dir=args.scratch) as tmp:
        root = Path(tmp).resolve()
        setup(root)
        (root / "unknown-delete").touch()
        launch(args, root, b"ui-replay-pending")
        store = recovery(root)
        pending = json.loads(store.read_bytes())
        assert pending["version"] == 1 and pending["threadId"] == "primary" and pending["record"]["state"] == "unknown"
        (root / "cold-recovery").touch()
        launch(args, root, b"ui-replay-restored")
        assert not store.exists()
        (root / "damaged-record").touch()
        store.write_bytes(b"{")
        launch(args, root, b"ui-replay-damaged")
        isolated = list(store.parent.glob("quarantine-input-*.json"))
        assert not store.exists() and len(isolated) == 1 and isolated[0].read_bytes() == b"{", "corrupt recovery not preserved"
        assert (root / "isolate-recovery.png").read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
        print(shutil.copyfile(root / "isolate-recovery.png", evidence / "isolate-recovery.png"))
    for recorded, edited in ((True, False), (True, True), (False, False)):
        with tempfile.TemporaryDirectory(prefix="reconnect-", dir=args.scratch) as tmp:
            root = Path(tmp).resolve()
            setup(root)
            (root / "direct-interrupt").touch()
            if recorded:
                (root / "direct-recorded").touch()
            if edited:
                (root / "direct-edited").touch()
            launch(args, root, b"ui-replay-reconnected")
            assert (root / "explicit-resumed").exists(), "reconnect requires explicit native queue resume"
            assert not recovery(root).exists()


if __name__ == "__main__":
    main()
