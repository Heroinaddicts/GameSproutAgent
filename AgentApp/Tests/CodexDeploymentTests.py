"""Exercise the deployment CLI with synthetic Git and Cargo output, never a real install."""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


VERIFIER = None
TEST_ENV = os.environ.copy()
SCRIPT = Path(__file__).resolve().parents[1] / "Tools/Codex/deploy.py"
spec = importlib.util.spec_from_file_location("codex_deployment", SCRIPT)
deploy = importlib.util.module_from_spec(spec)
spec.loader.exec_module(deploy)
CLI = "codex.exe" if os.name == "nt" else "codex"
HELPER = "codex-command-runner.exe" if os.name == "nt" else CLI


def snapshot(folder):
    return {p.name: p.read_bytes() for p in folder.iterdir()} if folder.exists() else None


class CodexDeployment(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="codex deployment ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.workspace = self.root / "codex_source/codex-rs"
        self.workspace.mkdir(parents=True)
        self.target = self.root / "cargo target"
        self.app = self.application("Release")
        self.runtime = self.app.parent / "codex-runtime"
        self.sha = "a" * 40
        self.builds = []
        self.change = lambda records: None
        for mock in (patch.dict(os.environ, {"CARGO_HOME": str(self.root / "cargo-home")}, clear=True),
                     patch.object(deploy, "ROOT", self.root), patch.object(deploy, "git", self.git),
                     patch.object(deploy.subprocess, "check_output", self.cargo)):
            mock.start()
            self.addCleanup(mock.stop)

    def application(self, directory):
        path = self.root / directory / ("AgentApp.exe" if os.name == "nt" else "AgentApp")
        path.parent.mkdir()
        path.write_bytes(b"fixture")
        return path

    def git(self, folder, *args):
        if args[0] == "ls-tree":
            return f"160000 commit {self.sha}\tcodex_source"
        self.assertEqual(folder, self.workspace.parent)
        if args[0] == "status":
            return ""
        self.assertEqual(args[0], "rev-parse")
        return str(folder) if "--show-toplevel" in args else self.sha

    def cargo(self, command, *, cwd, env, encoding):
        self.assertEqual(cwd, self.workspace)
        self.assertEqual(command[0], "cargo")
        self.assertIn("--locked", command)
        self.assertEqual(env["STABLE_GIT_COMMIT"], self.sha)
        if "metadata" in command:
            packages = [dict(name=p, id=p, manifest_path=str(cwd / p / "Cargo.toml"),
                             targets=[dict(kind=["bin"], name=n) for n, owner in deploy.PACKAGES.items()
                                      if owner == p]) for p in sorted(set(deploy.PACKAGES.values()))]
            return json.dumps(dict(workspace_root=str(cwd), packages=packages,
                                   workspace_members=[p["id"] for p in packages]))
        self.assertIn("build", command)
        profile = "release" if "--release" in command else command[command.index("--profile")+1]
        target = command[command.index("--target")+1] if "--target" in command else ""
        self.builds.append((profile, target))
        out = Path(command[command.index("--target-dir")+1]) / target / profile
        out.mkdir(parents=True, exist_ok=True)
        rows = []
        for filename, name in deploy.BINARIES.items():
            self.assertIn(name, command)
            exe = out / filename
            exe.write_bytes(f"{name} {self.sha} {profile} {target} {len(self.builds)}".encode())
            exe.chmod(0o755)
            rows.append(dict(reason="compiler-artifact", executable=str(exe),
                             package_id=deploy.PACKAGES[name], target=dict(name=name, kind=["bin"]),
                             profile=dict(opt_level="3" if profile == "release" else "0",
                                          debug_assertions=profile != "release", test=False)))
        rows.append(dict(reason="build-finished", success=True))
        self.change(rows)
        return "\n".join(map(json.dumps, rows))

    def invoke(self, *args, app=None, config="Release", reject=False):
        app = app or self.app
        runtime = app.parent / "codex-runtime"
        before = snapshot(runtime)
        argv = [str(SCRIPT), "--app", str(app), "--config", config, *map(str, args)]
        log = io.StringIO()
        with patch.object(sys, "argv", argv), redirect_stdout(log), redirect_stderr(log):
            try:
                deploy.main()
            except (OSError, ValueError, KeyError, SystemExit) as exc:
                if not reject or (isinstance(exc, SystemExit) and not exc.code):
                    self.fail(f"{argv}: {exc} {log.getvalue()}")
            else:
                if reject:
                    self.fail(f"Accepted invalid deployment: {argv}")
        if reject or "--verify" in args:
            self.assertEqual(snapshot(runtime), before, "failed deployment or verification modified the package")
        return runtime

    def test_debug_and_same_commit_wrong_package(self):
        debug = self.invoke("--build", self.target, "--profile", "dev-small",
                            app=self.application("Debug"), config="Debug")
        self.assertEqual(self.builds, [("dev-small", "")])
        self.invoke("--verify", app=debug.parent / self.app.name, config="Debug")
        shutil.copytree(debug, self.runtime)
        self.invoke("--verify", reject=True)
        self.invoke("--verify", config="Debug", reject=True)
        self.invoke("--build", self.target, "--profile", "dev-small", reject=True)
        self.invoke("--ensure-release", self.target)
        self.assertEqual(self.builds, [("dev-small", ""), ("release", "")])
        self.assertNotEqual((debug / CLI).read_bytes(), (self.runtime / CLI).read_bytes())
        self.invoke("--verify")
        self.invoke("--ensure-release", self.target)
        self.assertEqual(len(self.builds), 2, "valid Release package rebuilt")
        self.invoke("--from-dir", debug, "--source-sha", self.sha, reject=True)
        self.invoke("--from-dir", debug, "--source-sha", self.sha, "--profile", "release", reject=True)

    def test_first_link_and_prebuilt_with_only_a_profile_label(self):
        app = self.root / "before-link" / self.app.name
        self.invoke("--ensure-release", self.target, app=app)
        self.assertFalse(app.exists())
        self.assertEqual(self.builds, [("release", "")])
        app.write_bytes(b"fixture")
        self.invoke("--verify", app=app)
        # Debug accepts a raw directory. Even a "release" label cannot supply Cargo evidence.
        donor = self.invoke("--from-dir", self.target / "release", "--source-sha", self.sha,
                            "--profile", "release", config="Debug", app=self.application("Debug"))
        self.invoke("--from-dir", donor, "--source-sha", self.sha, app=app, reject=True)
        self.invoke("--verify", reject=True)
        self.assertFalse(self.runtime.exists())

    def test_invalid_cargo_output_preserves_install(self):
        self.invoke("--build", self.target)
        self.assertEqual(self.builds, [("release", "")])
        for problem in ("unoptimized", "assertions", "test", "missing-profile", "missing-helper",
                        "wrong-owner", "unfinished", "duplicate"):
            def corrupt(rows):
                row = next(r for r in rows if Path(r["executable"]).name == HELPER)
                if problem == "unoptimized":
                    row["profile"]["opt_level"] = "0"
                elif problem == "assertions":
                    row["profile"]["debug_assertions"] = True
                elif problem == "test":
                    row["profile"]["test"] = True
                elif problem == "missing-profile":
                    row["profile"].pop("opt_level")
                elif problem == "missing-helper":
                    rows.remove(row)
                elif problem == "wrong-owner":
                    row["package_id"] = "foreign"
                elif problem == "unfinished":
                    rows.pop()
                else:
                    rows.insert(0, row)
            with self.subTest(problem=problem):
                self.change = corrupt
                count = len(self.builds)
                self.invoke("--build", self.target, reject=True)
                self.assertEqual(len(self.builds), count + 1)

    def test_prebuilt_evidence_and_update(self):
        self.invoke("--build", self.target)
        old = snapshot(self.runtime)
        self.sha = "b" * 40
        self.invoke("--verify", reject=True)
        source = self.invoke("--build", self.target, app=self.application("producer"))
        args = ("--from-dir", source, "--source-sha", self.sha)
        self.invoke("--from-dir", source, "--source-sha", "c" * 40, reject=True)
        self.invoke("--from-dir", self.target / "release", "--source-sha", self.sha, reject=True)
        self.assertEqual(snapshot(self.runtime), old)
        self.invoke(*args)
        self.assertEqual(snapshot(self.runtime), snapshot(source))
        self.invoke("--verify")
        self.assertEqual(len(self.builds), 2)

    def test_damaged_or_relabelled_package(self):
        self.invoke("--build", self.target)
        donor = self.application("donor")
        source = self.invoke("--build", self.target, app=donor)
        debug = self.invoke("--build", self.target, "--profile", "dev-small",
                            app=self.application("Debug"), config="Debug")
        for issue in ("missing-build", "missing-proof", "missing-digest", "altered-target",
                      "renamed-debug", "wrong-bin", "swapped-helper", "missing-helper"):
            with self.subTest(issue=issue):
                shutil.copytree(debug if issue == "renamed-debug" else source, self.runtime, dirs_exist_ok=True)
                manifest = self.runtime / "manifest.json"
                data = json.loads(manifest.read_bytes())
                if issue == "missing-build":
                    del data["build"]
                elif issue == "missing-proof":
                    del data["build"]["artifacts"][HELPER]
                elif issue == "missing-digest":
                    del data["evidence_sha256"]
                elif issue == "altered-target":
                    data["build"]["target"] = "x86_64-unknown-linux-gnu"
                elif issue == "renamed-debug":
                    data["build"]["profile"] = "release"
                elif issue == "wrong-bin":
                    data["build"]["artifacts"][HELPER]["bin"] = "unrelated"
                elif issue == "swapped-helper":
                    shutil.copyfile(debug / HELPER, self.runtime / HELPER)
                else:
                    (self.runtime / HELPER).unlink()
                # A consistent checksum must not make incomplete or unoptimized evidence valid.
                if issue in ("renamed-debug", "missing-proof", "wrong-bin"):
                    del data["evidence_sha256"]
                    data["evidence_sha256"] = deploy.evidence_hash(data)
                manifest.write_text(json.dumps(data), encoding="utf-8")
                self.invoke("--verify", reject=True)
                self.invoke("--from-dir", self.runtime, "--source-sha", self.sha, app=donor, reject=True)

    def test_release_override_and_compiler_inputs(self):
        self.invoke("--build", self.target)
        wrong = self.root / CLI
        wrong.write_bytes(b"ignored substitute")
        with patch.dict(os.environ, AGENTAPP_CODEX_EXE=str(wrong)):
            for mode in (("--verify",), ("--ensure-release", self.target), ("--build", self.target)):
                self.invoke(*mode)
                self.invoke("--verify")
                self.assertNotEqual((self.runtime / CLI).read_bytes(), wrong.read_bytes())
        with patch.dict(os.environ, AGENTAPP_CODEX_EXE=str(self.runtime / CLI)):
            self.invoke("--verify")
        for name in ("RUSTFLAGS", "CARGO_PROFILE_RELEASE_OPT_LEVEL"):
            with patch.dict(os.environ, {name: "0"}):
                self.invoke("--build", self.target, reject=True)
        self.assertEqual(len(self.builds), 2)
        self.change = lambda rows: os.environ.update(AGENTAPP_CODEX_EXE=str(wrong))
        self.invoke("--build", self.target)
        self.invoke("--verify")
        self.assertEqual(len(self.builds), 3)
        self.assertEqual(wrong.read_bytes(), b"ignored substitute")

    def test_host_verifies_same_commit_packages(self):
        if VERIFIER is None:
            self.skipTest("provide --verifier to exercise the Qt host verifier")
        first = self.invoke("--build", self.target)
        second = self.invoke("--build", self.target, app=self.application("Different build"))
        anchors = [hashlib.sha256((folder / deploy.MANIFEST).read_bytes()).hexdigest()
                   for folder in (first, second)]
        self.assertNotEqual(*anchors)
        subprocess.run([VERIFIER, first.parent, anchors[0], second.parent, anchors[1]],
                       env=TEST_ENV, check=True, timeout=10)

    def test_target_selection(self):
        with patch.dict(os.environ, CARGO_BUILD_TARGET="aarch64-pc-windows-msvc"):
            self.invoke("--build", self.target)
            self.invoke("--build", self.target, "--target", "x86_64-pc-windows-msvc")
        self.assertEqual(self.builds, [("release", "aarch64-pc-windows-msvc"),
                                       ("release", "x86_64-pc-windows-msvc")])


if __name__ == "__main__":
    if sys.argv[1:2] == ["--verifier"]:
        VERIFIER = Path(sys.argv[2]).resolve(strict=True)
        del sys.argv[1:3]
    unittest.main()
