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
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch


VERIFIER = None
TEST_ENV = os.environ.copy()
run_process = subprocess.run
SCRIPT = Path(__file__).resolve().parents[1] / "Tools/Codex/deploy.py"
spec = importlib.util.spec_from_file_location("codex_deployment", SCRIPT)
deploy = importlib.util.module_from_spec(spec)
spec.loader.exec_module(deploy)
CLI = "codex.exe" if os.name == "nt" else "codex"
HELPER = "codex-command-runner.exe" if os.name == "nt" else CLI
DARWIN = sys.platform == "darwin"
ARCH_REQUIRED = DARWIN or os.name == "nt"
ARM64 = "aarch64-apple-darwin" if DARWIN else "aarch64-pc-windows-msvc"
X64 = "x86_64-apple-darwin" if DARWIN else "x86_64-pc-windows-msvc"
X64_ARCH = "x86_64" if DARWIN else "x64"
TARGET = ARM64 if ARCH_REQUIRED else ""
MIRROR = '[source.crates-io]\nreplace-with="vendor"\n[source.vendor]\ndirectory="vendor"\n'


def executable(path, data, target=TARGET):
    # Minimal independent PE or Mach-O headers. Never execute the fixture.
    if os.name == "nt":
        machine = {ARM64: 0xaa64, X64: 0x8664}[target]
        data = b"MZ" + bytes(58) + (64).to_bytes(4, "little") + b"PE\0\0" + machine.to_bytes(2, "little") + data
    elif DARWIN:
        cpu = {ARM64:0x0100000c, X64:0x01000007}[target]
        header = struct.pack("<8I",0xfeedfacf,cpu,0,2,1,24,0,0)
        data = header + struct.pack("<6I",0x32,24,1,0,0,0) + data
    path.write_bytes(data)
    path.chmod(0o755)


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
        self.stamp = self.root / "headers" / "CodexManifest.h"
        self.app = self.application("Release")
        self.runtime = self.app.parent / "codex-runtime"
        self.sha = "a" * 40
        self.tools = self.root / "工具 bin"
        self.tools.mkdir()
        self.home = self.root / "cargo home"
        self.home.mkdir()
        self.git, self.cargo, self.rustc = [self.tools / (name + (".exe" if os.name == "nt" else ""))
                                           for name in ("git", "cargo", "rustc")]
        for path in (self.git, self.cargo, self.rustc):
            executable(path, b"test tool")
        self.tool_calls = []
        self.builds = []
        self.change = lambda records: None
        env = dict(PATH="", HOME=str(self.root), USERPROFILE=str(self.root))
        for mock in (patch.dict(os.environ, env, clear=True), patch.object(deploy, "ROOT", self.root),
                     patch.object(deploy.subprocess, "run", self.run_tool)):
            mock.start()
            self.addCleanup(mock.stop)

    def application(self, directory, target=TARGET):
        path = self.root / directory / ("AgentApp.exe" if os.name == "nt" else "AgentApp")
        path.parent.mkdir()
        executable(path, b"fixture", target)
        return path

    def assert_stamp(self, app):
        digest = hashlib.sha256((app.parent / "codex-runtime" / deploy.MANIFEST).read_bytes()).hexdigest()
        self.assertEqual(self.stamp.read_bytes(), f'#define AGENTAPP_CODEX_MANIFEST_SHA256 "{digest}"\n'.encode())

    @property
    def invocations(self):
        return [Path(args[0]) for args, _ in self.tool_calls]

    def run_tool(self, command, **kwargs):
        # Keep deployment's real tool resolution, argument and environment construction.
        program = Path(command[0])
        self.assertTrue(program.is_absolute(), command)
        self.assertFalse(kwargs.get("shell"))
        env = kwargs["env"]
        args = list(map(str, command))
        self.tool_calls.append((args, env))
        if program == self.git:
            pos = args.index("-C")
            output = self.git_output(Path(args[pos+1]), *args[pos+2:])
        else:
            self.assertEqual(program, self.cargo)
            output = self.cargo_output(args, Path(kwargs["cwd"]), env)
        if not (kwargs.get("text") or kwargs.get("encoding") or kwargs.get("universal_newlines")):
            output = output.encode("utf-8")
        return subprocess.CompletedProcess(command, 0, output, "")

    def git_output(self, folder, *args):
        if args[0] == "ls-tree":
            self.assertEqual(folder, self.root)
            return f"160000 commit {self.sha}\tcodex_source"
        self.assertEqual(folder, self.workspace.parent)
        if args[0] == "status":
            return ""
        self.assertEqual(args[0], "rev-parse")
        return str(folder) if "--show-toplevel" in args else self.sha

    def cargo_output(self, command, cwd, env):
        self.assertEqual(cwd, self.workspace)
        self.assertIn("--locked", command)
        self.assertEqual(env["STABLE_GIT_COMMIT"], self.sha)
        self.assertEqual(Path(env["CARGO_HOME"]), self.home)
        self.assertEqual(Path(env["RUSTC"]), self.rustc)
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
            executable(exe, f"{name} {self.sha} {profile} {target} {len(self.builds)}".encode(), target)
            rows.append(dict(reason="compiler-artifact", executable=str(exe),
                             package_id=deploy.PACKAGES[name], target=dict(name=name, kind=["bin"]),
                             profile=dict(opt_level="3" if profile == "release" else "0",
                                          debug_assertions=profile != "release", test=False)))
        rows.append(dict(reason="build-finished", success=True))
        self.change(rows)
        return "\n".join(map(json.dumps, rows))

    def invoke(self, *args, app=None, config="Release", reject=False, build_tools=True, arch=True):
        app = app or self.app
        runtime = app.parent / "codex-runtime"
        before = snapshot(runtime)
        header = self.stamp.read_bytes() if self.stamp.exists() else None
        argv = [str(SCRIPT), "--app", str(app), "--config", config, *map(str, args)]
        if "--git" not in args:
            argv.extend(["--git", str(self.git)])
        if ARCH_REQUIRED and arch and "--arch" not in args:
            argv.extend(["--arch", "ARM64"])
        if build_tools and ("--build" in args or "--ensure-release" in args):
            for flag, path in (("--cargo", self.cargo), ("--rustc", self.rustc), ("--cargo-home", self.home)):
                if flag not in args:
                    argv.extend([flag, str(path)])
        log = io.StringIO()
        with patch.object(sys, "argv", argv), redirect_stdout(log), redirect_stderr(log):
            try:
                deploy.main()
            except (OSError, ValueError, KeyError, SystemExit) as exc:
                if not reject or (isinstance(exc, SystemExit) and not exc.code):
                    self.fail(f"{argv}: {exc} {log.getvalue()}")
                self.assertNotIn("unrecognized arguments", log.getvalue())
                self.failure = f"{exc}\n{log.getvalue()}"
            else:
                if reject:
                    self.fail(f"Accepted invalid deployment: {argv}")
        if reject or "--verify" in args:
            self.assertEqual(snapshot(runtime), before, "failed deployment or verification modified the package")
            self.assertEqual(self.stamp.read_bytes() if self.stamp.exists() else None, header)
        return runtime

    def test_debug_and_same_commit_wrong_package(self):
        debug = self.invoke("--build", self.target, "--profile", "dev-small",
                            app=self.application("Debug"), config="Debug")
        self.assertEqual(self.builds, [("dev-small", TARGET)])
        self.invoke("--verify", app=debug.parent / self.app.name, config="Debug")
        shutil.copytree(debug, self.runtime)
        self.invoke("--verify", reject=True)
        self.invoke("--verify", config="Debug", reject=True)
        self.invoke("--build", self.target, "--profile", "dev-small", reject=True)
        self.invoke("--ensure-release", self.target)
        self.assertEqual(self.builds, [("dev-small", TARGET), ("release", TARGET)])
        self.assertNotEqual((debug / CLI).read_bytes(), (self.runtime / CLI).read_bytes())
        self.invoke("--verify")
        self.invoke("--ensure-release", self.target)
        self.assertEqual(len(self.builds), 2, "valid Release package rebuilt")
        self.invoke("--from-dir", debug, "--source-sha", self.sha, reject=True)
        self.invoke("--from-dir", debug, "--source-sha", self.sha, "--profile", "release", reject=True)

    def test_first_link_and_prebuilt_with_only_a_profile_label(self):
        app = self.root / "before-link" / self.app.name
        self.invoke("--ensure-release", self.target, "--stamp", self.stamp, app=app)
        self.assertFalse(app.exists())
        self.assertEqual(self.builds, [("release", TARGET)])
        self.assert_stamp(app)
        executable(app, b"fixture")
        self.invoke("--verify", app=app)
        # Debug accepts a raw directory. Even a "release" label cannot supply Cargo evidence.
        donor = self.invoke("--from-dir", self.target / TARGET / "release", "--source-sha", self.sha,
                            "--profile", "release", config="Debug", app=self.application("Debug"))
        self.invoke("--from-dir", donor, "--source-sha", self.sha, app=app, reject=True)
        self.invoke("--verify", reject=True)
        self.assertFalse(self.runtime.exists())

    def test_invalid_cargo_output_preserves_install(self):
        self.invoke("--build", self.target)
        self.assertEqual(self.builds, [("release", TARGET)])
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
        self.invoke("--from-dir", self.target / TARGET / "release", "--source-sha", self.sha, reject=True)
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

    def test_offline_release_locks_metadata_and_compilation(self):
        ensure = ("--ensure-release", self.target, "--stamp", self.stamp, "--offline")
        with patch.dict(os.environ, CARGO_NET_OFFLINE="false"):
            self.invoke(*ensure)
            self.invoke(*ensure)
        cargo = [(args, env) for args, env in self.tool_calls if Path(args[0]) == self.cargo]
        self.assertEqual(len(cargo), 2)
        for (args, env), step in zip(cargo, ("metadata", "build")):
            self.assertIn(step, args)
            self.assertIn("--locked", args)
            self.assertIn("--offline", args)
            self.assertEqual(env["CARGO_NET_OFFLINE"], "true")
        self.assertIn("--release", cargo[1][0])
        self.invoke("--verify")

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
        overrides = {"RUSTFLAGS": "-Copt-level=0", "CARGO_PROFILE_RELEASE_OPT_LEVEL": "0",
                     "RUSTC_WRAPPER": str(wrong), "CARGO_BUILD_RUSTC": str(wrong),
                     "CARGO_ENCODED_RUSTFLAGS": "-Copt-level=0",
                     "CARGO_TARGET_AARCH64_PC_WINDOWS_MSVC_RUSTFLAGS": "-Copt-level=0"}
        self.tool_calls.clear()
        with patch.dict(os.environ, overrides):
            self.invoke("--build", self.target)
            self.invoke("--verify")
        cargo = [(args, env) for args, env in self.tool_calls if Path(args[0]) == self.cargo]
        self.assertEqual(len(cargo), 2)
        for (args, env), step in zip(cargo, ("metadata", "build")):
            self.assertIn(step, args)
            self.assertFalse(overrides.keys() & env.keys(), step)
        self.assertEqual(len(self.builds), 3)
        self.change = lambda rows: os.environ.update(AGENTAPP_CODEX_EXE=str(wrong))
        self.invoke("--build", self.target)
        self.invoke("--verify")
        self.assertEqual(len(self.builds), 4)
        self.assertEqual(wrong.read_bytes(), b"ignored substitute")

    def test_explicit_tools_ignore_foreign_paths_and_source_settings(self):
        foreign = self.root / "other bin"
        foreign.mkdir()
        for tool in (self.git, self.cargo, self.rustc):
            executable(foreign / tool.name, b"not selected")
        (foreign / "config.toml").write_text('[build]\ntarget="invalid"\n', encoding="ascii")
        noise = dict(PATH=str(foreign), CARGO=str(foreign / self.cargo.name), CARGO_HOME=str(foreign),
                     CARGO_BUILD_TARGET=X64, CARGO_TARGET_DIR=str(foreign),
                     CARGO_REGISTRIES_CRATES_IO_INDEX=str(foreign), RUSTUP_TOOLCHAIN="other-toolchain",
                     RUSTUP_HOME=str(foreign), GIT_DIR=str(foreign), GIT_WORK_TREE=str(foreign),
                     GIT_INDEX_FILE=str(foreign), GIT_CONFIG_GLOBAL=str(foreign / "gitconfig"),
                     GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="core.worktree", GIT_CONFIG_VALUE_0=str(foreign))
        for name in ("TEMP", "TMP", "TMPDIR"):
            noise[name] = str(foreign / ("missing-" + name))
        with patch.dict(os.environ, noise):
            self.invoke("--ensure-release", self.target, "--stamp", self.stamp)
            self.invoke("--verify")
        self.assertEqual(self.builds, [("release", TARGET)])
        self.assertEqual(set(self.invocations), {self.git, self.cargo})
        for args, env in self.tool_calls:
            for key, value in noise.items():
                self.assertNotEqual(env.get(key), value, (key, args[0]))
            for key in ("TEMP", "TMP", "TMPDIR"):
                if key in env:
                    self.assertTrue(Path(env[key]).is_absolute() and Path(env[key]).is_dir(), (key, args[0]))
            self.assertNotIn(foreign, map(Path, env.get("PATH", "").split(os.pathsep)))
        self.assert_stamp(self.app)

    def test_external_cargo_config_requires_explicit_selection(self):
        # An ancestor's implicit configuration has no authority to switch sources.
        config = self.root / ".cargo/config.toml"
        config.parent.mkdir()
        config.write_text(MIRROR, encoding="ascii")
        self.invoke("--build", self.target, reject=True)
        self.assertNotIn(self.cargo, self.invocations)
        if sys.version_info < (3, 11):
            self.assertIn("3.11", self.failure)
            return
        self.invoke("--build", self.target, "--cargo-config", config)
        commands = [args for args, env in self.tool_calls if Path(args[0]) == self.cargo]
        self.assertEqual(len(commands), 2)
        for args in commands:
            self.assertEqual(Path(args[args.index("--config") + 1]), config)
        for setting in ('[profile.release]\nopt-level=0', '[build]\ntarget="other"',
                        '[env]\nRUSTC="untrusted"', '[build]\nrustflags=["-Copt-level=0"]'):
            with self.subTest(setting=setting):
                config.write_text(setting, encoding="ascii")
                self.invoke("--build", self.target, "--cargo-config", config, reject=True)
        self.assertEqual(self.invocations.count(self.cargo), 2)

    def test_managed_cargo_homes_and_default_toolchain(self):
        # Both the operator-selected home and the repository home may provide
        # dependency mirrors. Neither may change the compiler's release options.
        for explicit in (True, False):
            if not explicit:
                rust = self.root / "build-tools/rust"
                self.home = rust / "cargo"
                self.home.mkdir(parents=True)
                tools = rust / "toolchain/bin"
                tools.mkdir(parents=True)
                self.cargo, self.rustc = tools / self.cargo.name, tools / self.rustc.name
                for tool in (self.cargo, self.rustc):
                    executable(tool, b"default tool")
            with self.subTest(explicit=explicit), patch.dict(os.environ, PATH=str(self.tools)):
                config = self.home / "config.toml"
                config.write_text(MIRROR, encoding="ascii")
                self.tool_calls.clear()
                if sys.version_info >= (3, 11):
                    self.invoke("--build", self.target, build_tools=explicit)
                    self.assertEqual(self.invocations.count(self.cargo), 2)
                else:
                    self.invoke("--build", self.target, build_tools=explicit, reject=True)
                    self.assertIn("3.11", self.failure)
                config.write_text(MIRROR + '[profile.release]\nopt-level=0\n', encoding="ascii")
                self.tool_calls.clear()
                self.invoke("--build", self.target, build_tools=explicit, reject=True)
                self.assertNotIn(self.cargo, self.invocations)

    def test_explicit_paths_must_be_absolute(self):
        for flag in ("--git", "--cargo", "--rustc", "--cargo-home", "--release-package"):
            with self.subTest(flag=flag):
                self.invoke("--ensure-release", self.target, flag, "relative", reject=True)
        self.assertNotIn(self.cargo, self.invocations)

    def test_missing_tool_diagnostic(self):
        missing = self.tools / "缺失" / self.git.name
        # Exercise the real CLI exit channel seen by Visual Studio, including Python -I.
        env = dict(os.environ)
        if os.name == "nt":
            env["SystemRoot"] = TEST_ENV["SYSTEMROOT"]
        result = run_process([sys.executable, "-I", "-B", SCRIPT, "--app", self.app, "--config", "Release",
                              "--ensure-release", self.target, "--stamp", self.stamp, "--git", missing,
                              *(["--arch", "ARM64"] if ARCH_REQUIRED else [])],
                             env=env, cwd=self.root, capture_output=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        diagnostic = result.stderr.decode("ascii")
        self.assertNotIn("Traceback", diagnostic)
        self.assertIn("AGENTAPP_CODEX_GIT", diagnostic)
        self.assertIn(str(missing).encode("ascii", "backslashreplace").decode("ascii"), diagnostic)
        self.assertFalse(self.stamp.exists() or self.runtime.exists())
        with patch.object(self, "cargo_output", side_effect=FileNotFoundError(2, "missing", str(self.cargo))):
            self.invoke("--ensure-release", self.target, "--stamp", self.stamp, reject=True)
        self.assertIn("metadata", self.failure)
        self.assertIn("AGENTAPP_CODEX_CARGO", self.failure)
        self.assertIn(str(self.cargo), self.failure)
        self.assertFalse(self.stamp.exists() or self.runtime.exists())

    def test_host_verifies_same_commit_packages(self):
        if VERIFIER is None:
            self.skipTest("provide --verifier to exercise the Qt host verifier")
        first = self.invoke("--build", self.target)
        second = self.invoke("--build", self.target, app=self.application("Different build"))
        anchors = [hashlib.sha256((folder / deploy.MANIFEST).read_bytes()).hexdigest()
                   for folder in (first, second)]
        self.assertNotEqual(*anchors)
        run_process([VERIFIER, first.parent, anchors[0], second.parent, anchors[1]],
                    env=TEST_ENV, check=True, timeout=10)

    def test_target_selection(self):
        with patch.dict(os.environ, CARGO_BUILD_TARGET=X64):
            self.invoke("--ensure-release", self.target, "--stamp", self.stamp)
            self.assert_stamp(self.app)
            self.invoke("--verify")
            if ARCH_REQUIRED:
                self.invoke("--build", self.target, "--target", X64, reject=True)
                self.invoke("--verify", "--arch", X64_ARCH, reject=True)
                self.invoke("--build", self.target, "--arch", X64_ARCH, "--target", X64,
                            app=self.application("Other arch", X64))
            else:
                self.invoke("--build", self.target, "--target", X64)
        self.assertEqual(self.builds, [("release", TARGET), ("release", X64)])

    @unittest.skipUnless(ARCH_REQUIRED, "macOS and Windows require an explicit architecture")
    def test_release_always_requires_arch(self):
        runtime = self.invoke("--build", self.target)
        self.tool_calls.clear()
        for mode in (("--verify",), ("--build", self.target), ("--ensure-release", self.target),
                     ("--from-dir", runtime, "--source-sha", self.sha)):
            with self.subTest(mode=mode):
                self.invoke(*mode, "--target", ARM64, arch=False, reject=True)
                self.assertIn("--arch", self.failure)
        self.assertNotIn(self.cargo, self.invocations)

    def test_release_package_first_link_and_reuse(self):
        producer = self.invoke("--build", self.target, app=self.application("Producer"))
        # The generated header authenticates the exact donor bytes, not a reserialized object.
        manifest = producer / deploy.MANIFEST
        manifest.write_bytes(json.dumps(json.loads(manifest.read_bytes())).encode("ascii") + b"\n")
        copy = snapshot(producer)
        self.tool_calls.clear()
        self.cargo.unlink()
        self.rustc.unlink()
        app = self.root / "first link" / self.app.name
        ensure = ("--ensure-release", self.target, "--stamp", self.stamp)
        installed = self.invoke(*ensure, "--release-package", producer, app=app, build_tools=False)
        self.assertFalse(app.exists())
        self.assertEqual(snapshot(installed), copy)
        self.assertEqual(snapshot(producer), copy)
        self.assert_stamp(app)
        executable(app, b"fixture")
        self.invoke("--verify", app=app)
        # A valid install takes precedence, even if the donor is no longer mounted.
        self.stamp.unlink()
        self.invoke(*ensure, "--release-package", self.root / "missing", app=app, build_tools=False)
        self.assert_stamp(app)
        last_write = self.stamp.stat().st_mtime_ns
        self.invoke(*ensure, app=app, build_tools=False)
        self.assertEqual(self.stamp.stat().st_mtime_ns, last_write)
        self.assertEqual(snapshot(installed), copy)
        self.assertEqual(set(self.invocations), {self.git}, "using a package must not invoke Cargo or rustc")

    def test_invalid_release_package_never_falls_back_to_build(self):
        ensure = ("--ensure-release", self.target, "--stamp", self.stamp)
        old = self.invoke(*ensure)
        original = snapshot(old)
        self.sha = "b" * 40
        source = self.invoke("--build", self.target, app=self.application("Producer"))
        debug = self.invoke("--build", self.target, "--profile", "dev-small",
                            app=self.application("Debug"), config="Debug")
        wrong = [self.root / "missing", self.target / TARGET / "release", debug, old]
        if ARCH_REQUIRED:
            wrong.append(self.invoke("--build", self.target, "--arch", X64_ARCH, app=self.application("x64", X64)))
        self.tool_calls.clear()
        for package in wrong:
            with self.subTest(package=package):
                self.invoke(*ensure, "--release-package", package, reject=True)
        self.invoke("--build", self.target, "--release-package", source, reject=True)
        self.invoke("--verify", "--release-package", source, app=source.parent / self.app.name, reject=True)
        # One helper with the wrong machine type must fail even with internally consistent hashes.
        manifest = source / deploy.MANIFEST
        saved, helper = manifest.read_bytes(), (source / HELPER).read_bytes()
        executable(source / HELPER, b"replacement", X64)
        self.invoke(*ensure, "--release-package", source, reject=True)
        if ARCH_REQUIRED:
            changed = json.loads(saved)
            changed["files"][HELPER] = hashlib.sha256((source / HELPER).read_bytes()).hexdigest()
            del changed["evidence_sha256"]
            changed["evidence_sha256"] = deploy.evidence_hash(changed)
            manifest.write_text(json.dumps(changed), encoding="utf-8")
            self.invoke(*ensure, "--release-package", source, reject=True)
        self.assertEqual(snapshot(old), original)
        manifest.write_bytes(saved)
        (source / HELPER).write_bytes(helper)
        self.invoke(*ensure, "--release-package", source)
        self.assertEqual(snapshot(old), snapshot(source))
        self.assert_stamp(self.app)
        self.assertEqual(set(self.invocations), {self.git})


if __name__ == "__main__":
    if sys.argv[1:2] == ["--verifier"]:
        VERIFIER = Path(sys.argv[2]).resolve(strict=True)
        del sys.argv[1:3]
    unittest.main()
