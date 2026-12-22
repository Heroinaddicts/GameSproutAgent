"""Check the installed Chrome for Testing package without launching a browser."""
import argparse
from contextlib import chdir
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import tempfile
from types import SimpleNamespace
from unittest.mock import patch


def check(app, scratch):
    source = Path(__file__).resolve().parents[1] / "Tools"
    deployment = runpy.run_path(str(source / "Toolchains/deploy.py"))
    verify = deployment["verify_chromium"]
    original = app.parent / "EngineeringTools/chromium"
    verify(original)

    project = scratch / "project"
    project.mkdir()
    shell = "chrome-headless-shell.exe"
    decoy = project / shell
    decoy.write_bytes(b"Not a browser")
    target = scratch / "app space/EngineeringTools/chromium"
    skills = target.parents[1] / "AgentSkills"

    def skill(relative, *, isolate=False, **bindings):
        path = app.parent / "AgentSkills" / relative
        assert path.read_bytes() == (source / "Skills" / relative).read_bytes()
        if isolate:
            copy = skills / relative
            copy.parent.mkdir(parents=True, exist_ok=True)
            path = shutil.copyfile(path, copy)
        return runpy.run_path(str(path), init_globals=bindings)

    pollution = dict(PATH=str(project), CHROME_PATH=str(decoy), CHROME_BIN=str(decoy),
                     PLAYWRIGHT_BROWSERS_PATH=str(project), CHROMIUM_PATH=str(decoy))
    with chdir(project), patch.dict(os.environ, pollution):
        backend = skill("dotnet-engineering/scripts/backend.py")
        web = skill("web-engineering/scripts/rea_web.py", isolate=True, backend=SimpleNamespace(**backend))
        assert web["CHROMIUM_TREE"] == deployment["CHROMIUM_TREE"]
        runtime = skill("dotnet-engineering/scripts/dotnet.py")
        _, package = runtime["rea_runtime"]()
        manifest = package / "node_modules/playwright-core/browsers.json"
        browser, = [it for it in json.loads(manifest.read_bytes())["browsers"]
                    if it["name"] == "chromium-headless-shell"]
        assert browser["browserVersion"] == deployment["CHROMIUM_VERSION"]
        assert browser["browserVersion"] == web["RESOLVER"]["version"]

        def refused(case):
            for check_one, errors in ((lambda: verify(target), (OSError, ValueError)),
                                      (web["chromium"], (web["Refused"],))):
                try:
                    check_one()
                except errors:
                    continue
                raise AssertionError(f"Accepted {case}")

        refused("missing package with a browser on PATH")
        shutil.copytree(original, target)
        verify(target)
        assert web["chromium"]() == target / shell
        entries = [p for p in target.rglob("*") if p.is_file()]
        assert len(entries) == 288 and sum(p.stat().st_size for p in entries) == 300652590
        with (target / shell).open("rb") as stream:
            assert hashlib.file_digest(stream, "sha256").hexdigest() == (
                "b23921f57bcff971495917b208b63df393788525120c6ce23a79c1e3e1583114")
        for name in (shell, "LICENSE.headless_shell", "ABOUT"):
            held = scratch / name
            (target / name).rename(held)
            refused("missing " + name)
            assert not (target / name).exists()
            held.rename(target / name)
        extra = target / "locales/unlisted"
        extra.mkdir()
        refused("unexpected empty directory")
        extra.rmdir()
        extra.write_bytes(b"unexpected")
        refused("unexpected file")
        extra.unlink()
        resource = target / "headless_command_resources.pak"
        saved = resource.read_bytes()
        resource.write_bytes(saved[:-1] + bytes([saved[-1] ^ 1]))
        refused("modified resource of the same size")
        resource.write_bytes(saved)
        alias = scratch / "linked"
        os.link(resource, alias)
        refused("hard link")
        alias.unlink()
        with (target / shell).open("r+b") as binary:
            binary.seek(60)
            offset = struct.unpack("<I", binary.read(4))[0] + 4
            binary.seek(offset)
            assert binary.read(2) == struct.pack("<H", 0x8664)
            binary.seek(offset)
            binary.write(struct.pack("<H", 0xAA64))
        refused("wrong machine")
        shutil.copyfile(original / shell, target / shell)
        verify(target)
        assert web["chromium"]() == target / shell
    print("Verified pinned win64 Chromium, Playwright version, full tree and isolation")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", required=True, type=Path)
    parser.add_argument("--scratch", required=True, type=Path)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="chromium-") as folder:
        check(args.app.absolute(), Path(folder))
