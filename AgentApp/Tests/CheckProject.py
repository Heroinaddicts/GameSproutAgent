"""Open, rename, restore and forget user directories without changing their contents."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from DesktopFixture import arguments, run
from MappedProjectFixture import checked_path


@contextmanager
def project_parent(root, mapped):
    if mapped is None:
        base = root / "projects"
        base.mkdir()
        yield base
        return
    parent = checked_path(mapped, 4)
    checked_path(root, 3)
    base = Path(tempfile.mkdtemp(prefix="AgentApp 项目 & ", dir=parent))
    original = base.resolve(strict=True)
    info = base.stat()
    try:
        yield base
    finally:
        checked_path(base, 4)
        if base.resolve(strict=True) != original or not os.path.samestat(info, base.stat()):
            raise RuntimeError("Mapped directory changed during the test. Cleanup refused.")
        shutil.rmtree(base)


def serve():
    # A stale or foreign thread may claim the same cwd. Its binding still belongs
    # to the other project, so the client must neither show it nor resume it.
    for line in sys.stdin.buffer:
        request = json.loads(line)
        method, params = request["method"], request.get("params", {})
        if method in ("thread/resume", "thread/delete", "thread/archive", "thread/start", "turn/start"):
            with (Path(os.environ["AGENT_FIXTURE_ROOT"]) / "project-rpcs").open("a", encoding="ascii") as log:
                print(method, file=log)
        if method == "initialized":
            continue
        if method == "initialize":
            result = {"userAgent": "project-fixture"}
        elif method == "skills/list":
            result = {"data": []}
        elif method == "thread/list" and "ancestorThreadId" in params:
            assert params == dict(ancestorThreadId="returning", limit=100, sortKey="updated_at")
            result = dict(data=[], nextCursor=None)
        elif method == "thread/list":
            thread = dict(id="returning", cwd=params["cwd"], source="vscode",
                          status={"type": "idle"}, canAcceptDirectInput=True, turns=[])
            result = dict(data=[dict(thread, id="foreign"), thread], nextCursor=None)
        else:
            assert params["threadId"] == "returning"
            if method == "thread/read":
                result = {"thread": thread}
            elif method == "thread/resume":
                assert params["sandbox"] == "read-only" and params["approvalPolicy"] == "on-request"
                assert params["cwd"] == thread["cwd"] and params["model"] == "fixture-model"
                result = dict(thread=thread, model=params["model"], modelProvider=params["modelProvider"],
                              sandbox=dict(type="readOnly", networkAccess=False),
                              approvalPolicy=params["approvalPolicy"])
            else:
                assert method == "thread/turns/list", method
                result = dict(data=[], nextCursor=None)
        print(json.dumps(dict(id=request["id"], result=result)), flush=True)


def check(args, root, base):
    # Project lifecycle tests load only ProjectModule. Reopening additionally
    # exercises SessionModule against a private, read-only App Server peer.
    modules, views = root / "Logic/Module", root / "Logic/View"
    modules.mkdir(parents=True)
    views.mkdir()
    shutil.copy2(args.agent.parent / "Logic/Module" / ("ProjectModule" + args.driver.suffix), modules)
    shutil.copy2(args.driver, views)
    for directory in ("工程 A & B", "second"):
        (base / directory).mkdir()
        (base / directory / "keep.txt").write_bytes(directory.encode())
    (base / "plain.txt").write_bytes(b"not a directory")

    def inventory():
        return {p.relative_to(base): None if p.is_dir() else p.read_bytes() for p in base.rglob("*")}

    before = inventory()
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_FORCE_STDERR_LOGGING="1",
               AGENTAPP_DATA_DIR=str(root / "profile"), AGENT_PROJECT_ROOT=str(base))
    env.pop("AGENT_PROJECT_MAPPED", None)
    if args.mapped_root:
        env["AGENT_PROJECT_MAPPED"] = "1"

    def launch(stage, valid=True):
        result = subprocess.run([args.agent, "--smoke-test", "--plugin-dir=" + str(root)],
                                cwd=root, env=dict(env, AGENT_PROJECT_STAGE=stage),
                                stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        completed = b"completed one update" in result.stdout
        assert result.returncode == (0 if valid else 1) and completed == valid, (
            stage, result.returncode, result.stderr[-1024:])
        assert inventory() == before, "Desktop metadata changes modified a user directory"

    launch("fresh")
    path = root / "profile/desktop-projects.json"
    original = path.read_bytes()
    state = json.loads(original)
    assert set(state) == {"version", "activeProject", "projects"}
    profiles = state["projects"]
    assert len(profiles) == 2 and len({p["id"] for p in profiles}) == 2
    for row in profiles:
        assert set(row) == {"id", "name", "path", "rootDriveIdentity"}
        assert bool(row["rootDriveIdentity"]) == bool(args.mapped_root)
    active, = [p for p in profiles if p["id"] == state["activeProject"]]
    assert active["name"] == "保留在列表中的工程" and Path(active["path"]) == base / "工程 A & B"
    mismatched = json.loads(original)
    selected, = [p for p in mismatched["projects"] if p["id"] == active["id"]]
    selected["rootDriveIdentity"] = "//fixture.invalid/unrelated"
    path.write_text(json.dumps(mismatched), encoding="utf-8")
    launch("identity")
    assert json.loads(path.read_bytes()) == mismatched
    # Keep two valid roots and their drive identity but swap the project IDs.
    # Neither project's saved thread may follow the other directory.
    swapped = json.loads(original)
    a, b = swapped["projects"]
    a["id"], b["id"] = b["id"], a["id"]
    path.write_text(json.dumps(swapped), encoding="utf-8")
    launch("identity")
    assert json.loads(path.read_bytes()) == swapped
    path.write_bytes(b"{")
    launch("damaged", valid=False)
    assert path.read_bytes() == b"{", "Invalid project metadata was silently overwritten"
    path.write_bytes(original)
    assert not (path.parent / "thread-selections.json").exists()
    other, = [p for p in profiles if p["id"] != active["id"]]
    selection = dict(version=1, selected={active["id"]: "returning", other["id"]: "foreign"},
                     threads={"returning": dict(profileId="local", projectId=active["id"], readOnly=True),
                              "foreign": dict(profileId="local", projectId=other["id"], readOnly=False)})
    preferences = path.parent / "thread-selections.json"
    preferences.write_text(json.dumps(selection), encoding="utf-8")
    launch("restore")
    launch("removed")
    assert json.loads(path.read_bytes())["projects"] == []
    assert json.loads(preferences.read_bytes()) == selection

    model = dict(id="local", name="Local", model="fixture-model", baseUrl="http://127.0.0.1:9/v1", contextWindow=0)
    (path.parent / "model-services.json").write_text(
        json.dumps(dict(version=2, defaultId=model["id"], profiles=[model])), encoding="utf-8")
    result = run(args, root, Path(__file__), env=dict(AGENT_PROJECT_ROOT=base, AGENT_PROJECT_STAGE="reopen",
                                                      AGENT_PROJECT_ID=active["id"]))
    assert b"Read-only selection restored after connected project removal" in result.stdout
    methods = (root / "project-rpcs").read_text(encoding="ascii").splitlines()
    assert methods == ["thread/resume"] * 2, methods
    reopened = json.loads(path.read_bytes())
    row, = reopened["projects"]
    assert row["id"] == reopened["activeProject"] == active["id"]
    assert row["path"] == active["path"] and row["rootDriveIdentity"] == active["rootDriveIdentity"]
    assert json.loads(preferences.read_bytes()) == selection and inventory() == before


if __name__ == "__main__" and len(sys.argv) == 1:
    serve()
elif __name__ == "__main__":
    args = arguments()
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve()) as folder:
        root = Path(folder)
        with project_parent(root, args.mapped_root) as base:
            check(args, root, base)
