"""Exercise the real Qt controls with an isolated App Server test peer."""
import json
from pathlib import Path
import shutil
import tempfile

from DesktopFixture import arguments, run


def main():
    args = arguments()
    with tempfile.TemporaryDirectory(prefix="workbench-", dir=args.scratch) as tmp:
        root = Path(tmp).resolve()
        (root / "project").mkdir()
        (root / "spare").mkdir()
        (root / "project" / "SKILL.md").write_text("Offline fixture\n", encoding="utf-8")
        try:
            result = run(args, root, Path(__file__).with_name("UiReplayServer.py"))
        finally:
            failure = root / "server-failure.txt"
            if failure.exists():
                raise AssertionError(failure.read_text(encoding="utf-8"))
        if b"ui-replay-complete" not in result.stdout:
            raise AssertionError("The workbench driver did not complete")
        if (root / "verified").read_text(encoding="ascii") != "approved declined interrupted paginated":
            raise AssertionError("Missing native approvals, interruption or history RPC")
        if not (root / "replacement-created").is_file():
            raise AssertionError("Failed to create an independent thread after deleting its predecessor's service")
        if not (root / "child-declined").is_file():
            raise AssertionError("Child approval did not reach the native peer")
        if not (root / "descendants-loaded").is_file():
            raise AssertionError("Reconnected session tree omitted native descendant pages")
        if not (root / "searched").is_file() or not (root / "archives-read").is_file():
            raise AssertionError("The project history menus did not query the native server")
        for guard in ("list", "create", "branch", "receipt", "diff", "edit", "queue", "thinking"):
            if not (root / (guard + "-released")).is_file():
                raise AssertionError(f"Missing UI guard for pending {guard}")
        if not (root / "deleted").is_file() or not (root / "project" / "SKILL.md").is_file():
            raise AssertionError("Expected one confirmed native deletion and preservation of project files")
        if json.loads((root / "peer-projects.json").read_bytes()):
            raise AssertionError("The native project deletion was not confirmed")
        preferences = json.loads((root / "profile/thread-preferences.json").read_bytes())
        if (set(preferences) != {"version", "selected", "readOnly", "namedEmpty"} or preferences["version"] != 1 or
                not isinstance(preferences["selected"], dict) or preferences["readOnly"] != ["planning-fork"] or
                preferences["namedEmpty"]):
            raise AssertionError("Unexpected thread preferences after removing the renamed empty thread")
        evidence = args.scratch / "evidence"
        evidence.mkdir(exist_ok=True)
        for name in ("approval.png", "file-approval.png", "workbench.png", "queue.png", "narrow.png", "fork.png",
                     "activities.png", "activities-narrow.png", "thinking-narrow.png"):
            source = root / name
            if not source.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"):
                raise AssertionError(f"Invalid offscreen capture: {name}")
            print(shutil.copyfile(source, evidence / name))


if __name__ == "__main__":
    main()
