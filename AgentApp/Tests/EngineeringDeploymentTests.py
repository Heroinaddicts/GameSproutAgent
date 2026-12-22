"""Exercise Windows engineering package updates in a disposable application tree."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch


SCRIPT = Path(__file__).resolve().parents[1] / "Tools/Toolchains/deploy.py"


def snapshot(root):
    return {p.relative_to(root).as_posix(): (p.stat().st_mtime_ns, digest(p))
            for p in root.rglob("*") if p.is_file()}


def digest(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def reject(operation):
    try:
        operation()
    except (ValueError, OSError):
        return
    raise AssertionError("An invalid installation or failed update was accepted")


def exercise(tool, folder, packages, arch):
    app = folder / "bin/AgentApp.exe"
    app.parent.mkdir()
    app.write_bytes(b"offline fixture")
    root, stamp = app.parent / "EngineeringTools", folder / "state/installed.json"
    args = argparse.Namespace(app=app, packages=packages, stamp=stamp, arch=arch, fetch=False,
                              verify=False, with_llvm=False)
    # Use two generations of a small catalog. Keep all archive, extraction,
    # component fingerprint, publication and backup checks on the production path.
    pins = list(tool.inputs(args))
    first = [entry for entry in pins if entry[4] in {"chromium", "wabt"}]
    second = first + [entry for entry in pins if entry[4] == "typescript"]
    assert {entry[4] for entry in second} == {"chromium", "wabt", "typescript"}
    bad = folder / "bad-cache"
    bad.mkdir()
    (bad / tool.TS_ARCHIVE).write_bytes(b"incomplete")
    with patch.object(args, "packages", bad):
        reject(lambda: tool.collect(args))
    assert not root.exists() and not stamp.exists()

    def deploy():
        tool.deploy(args, root)

    with patch.object(tool, "inputs", return_value=first):
        deploy()
        original = snapshot(root)
        prior, mtime = stamp.read_bytes(), stamp.stat().st_mtime_ns
        assert json.loads(prior) == dict(version=1, root=str(root), arch=arch,
                                         files={k: v[1] for k, v in original.items()})
        deploy()
        assert stamp.stat().st_mtime_ns == mtime and snapshot(root) == original

    with patch.object(tool, "inputs", return_value=second):
        target = root / "wabt/bin/wasm-objdump.exe"
        content = target.read_bytes()
        target.write_bytes(content + b"changed")
        reject(deploy)
        assert target.read_bytes() == content + b"changed" and stamp.read_bytes() == prior
        target.write_bytes(content)
        before = snapshot(root)
        stamp.write_bytes(prior + b"!")
        reject(deploy)
        assert stamp.read_bytes() == prior + b"!"
        stamp.write_bytes(prior)
        with patch.object(args, "verify", True):
            reject(deploy)
        with app.open("rb"):
            reject(deploy)
        with target.open("rb"):
            reject(deploy)
        with patch.object(tool, "publish_record", side_effect=OSError("test record write failure")) as publish:
            reject(deploy)
            publish.assert_called_once()
        assert snapshot(root) == before and stamp.read_bytes() == prior
        assert not list(stamp.parent.glob("previous-engineering-*"))
        assert not list(app.parent.glob(".engineering-*"))
        deploy()
        backup, = stamp.parent.glob("previous-engineering-*")
        assert snapshot(backup / root.name) == before and (backup / stamp.name).read_bytes() == prior
        current = snapshot(root)
        assert (root / "typescript/lib/typescript.js").is_file()
        assert json.loads(stamp.read_bytes())["files"] == {k: v[1] for k, v in current.items()}
        with patch.object(args, "verify", True):
            deploy()
    with patch.object(tool, "inputs", return_value=first):
        reject(deploy)
    assert snapshot(root) == current and snapshot(backup / root.name) == before
    print("Verified two generations, increment, corruption, locks, rollback, backup and component retention")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--stamp", type=Path, required=True)
    parser.add_argument("--packages", type=Path)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    if not __debug__ or os.name != "nt":
        parser.error("Requires Windows and Python assertions")
    record = json.loads(args.stamp.read_bytes())
    arch = record["arch"]
    packages = args.packages or SCRIPT.parents[3] / "build-tools/agent-engineering" / arch
    # Full current catalog and live build record are only read, never modified.
    subprocess.run([sys.executable, "-I", "-B", SCRIPT, "--packages", packages, "--app", args.app,
                    "--arch", arch, "--stamp", args.stamp, "--verify"], check=True)
    spec = importlib.util.spec_from_file_location("engineering_deploy", SCRIPT)
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve()) as temp:
        exercise(tool, Path(temp), packages, arch)


if __name__ == "__main__":
    main()
