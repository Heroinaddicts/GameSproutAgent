"""Exercise the real macOS guest, WSL or Linux isolation backend with disposable canaries."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import textwrap
import uuid
import unicodedata


def linux_path(path):
    path = path.resolve()
    if os.name != "nt":
        return str(path)
    return "/mnt/" + path.drive[0].lower() + "/" + "/".join(path.parts[1:])


def seed(root, number):
    project = "NamespaceIsolation"
    ticket = root / "workspaces" / hashlib.sha256(project.encode()).hexdigest() / "tickets" / str(number)
    ticket.mkdir(parents=True)
    workspace = root/"sources"/str(number)
    for name in ("Owner", "Other"):
        (workspace / name).mkdir(parents=True)
    (workspace / "Other" / "marker").write_text("original")
    (ticket / "identity.json").write_text(json.dumps({
        "version": 1, "workspaceId": str(uuid.uuid4()), "projectId": project, "actorId": str(number),
        "number": number, "projectRoot":workspace.resolve().as_posix(), "writableDirectories": ["Owner"],
    }))
    return workspace, ticket


def exchange_recovery(host, launch, cmd, proof):
    """Kill just the host. The VM must own the share until its own exit."""
    import fcntl
    from MacIsolationFixture import probe
    private = Path(f"/private/tmp/AgentIsolation-{os.geteuid()}")
    with launch(cmd) as proc:
        assert proc.stdout.readline() == b"exchange-ready\n"
        scratch = Path(proc.args[proc.args.index("--scratch")+1])
        stage = private / ".agentapp-scratch" / scratch.name
        record = private / "command-scratch" / (scratch.name+".json")
        lease = stage.with_suffix(".lease")
        source = stage / "exchange/run/workspace/src/input.txt"
        assert record.is_file() and source.read_bytes()==b"original"
        proc.kill()
        assert proc.wait(timeout=5)<0 and not (scratch/"command-result.json").exists()
        with lease.open("rb") as lock:
            try:
                fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
            except BlockingIOError:
                pass
            else:
                raise AssertionError("vfkit failed to retain its exchange lease")
            probe(host)  # Sweep while the orphan is running.
            assert source.read_bytes()==b"original" and record.is_file()
            deadline = time.monotonic()+45
            while True:
                try:
                    fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    assert time.monotonic()<deadline, "VM still active after command deadline"
                    time.sleep(0.1)
        probe(host)
        assert not any(p.exists() for p in (stage,record,lease,proof,scratch/"command-result.json"))
        print("Verified forced host death, active VM lease, no partial publication and restart sweep",flush=True)


def run(args, root):
    (first, one), (second, two) = seed(root, 1), seed(root, 2)
    tickets = {first:one,second:two}
    real_project = root / "source"
    real_project.mkdir()
    (real_project / "marker").write_text("original")
    # Match the supervisor layout of a real tool invocation. All host paths belong to the fixture.
    output = root / "external output"
    scratch = output / ".agentapp-scratch"
    backend = scratch / uuid.uuid4().hex / "isolated_exec.py"
    backend.parent.mkdir(parents=True)
    shutil.copyfile(Path(__file__).resolve().parents[1] / "Modules/ToolRunModule/isolated_exec.py", backend)
    shutil.copyfile(Path(__file__).resolve().parents[1] / "Modules/Shared/DocumentLimits.def", backend.with_name("DocumentLimits.def"))
    script = linux_path(backend)
    entry = (["wsl.exe", "--cd", "/", "--exec"] if os.name == "nt" else []) + ["/usr/bin/python3", "-I", "-B", script]
    if sys.platform == "darwin":
        from MacIsolationFixture import guest as mac_guest, probe
        probe(args.mac_host)
        # The Python-only builder selector is tested separately. Only the signed
        # guest may run the namespace supervisor or a workspace command.
        entry = [sys.executable, "-I", "-B", script]

    def launch(cmd):
        if sys.platform == "darwin":
            assert cmd[:len(entry)] == entry
            return mac_guest(args.mac_host, backend.parent, cmd[len(entry):])
        return subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def live(work):
        program, source = backend, work
        if sys.platform!="darwin":
            # Overlapping processes must not share a scratch directory.
            parent = scratch / uuid.uuid4().hex
            parent.mkdir()
            program = Path(shutil.copyfile(backend, parent / backend.name))
            shutil.copyfile(backend.with_name("DocumentLimits.def"),parent / "DocumentLimits.def")
            source = shutil.copytree(work,parent/"workspace")
            if os.name == "nt":
                # Windows directory enumeration can report stale mtimes after
                # children are created. The build key includes directory metadata.
                for folder in work.rglob("*"):
                    if folder.is_dir():
                        shutil.copystat(folder, source / folder.relative_to(work))
        return [*entry[:-1],linux_path(program),"--workspace",linux_path(source),"--live-view",linux_path(tickets[work])]
    def command(work, snippet, extra=(), scope="Owner"):
        return [*live(work), "--writable", scope, "--cwd", "Owner",
                *extra, "--", "/usr/bin/python3", "-c", textwrap.dedent(snippet)]
    def check(cmd, code=0):
        if sys.platform == "darwin" and "--workspace" in cmd:
            print("Mac guest", cmd[cmd.index("--build-call")+1] if "--build-call" in cmd else
                  "project" if "--project" in cmd else "ticket", "expected", code, flush=True)
            with launch(cmd) as proc:
                # Keep the owner pipe open until the guest has been destroyed.
                code_seen = proc.wait(timeout=65)
                result = subprocess.CompletedProcess(cmd, code_seen, proc.stdout.read(), proc.stderr.read())
        else:
            result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=45)
        if result.returncode != code:
            raise AssertionError((result.returncode, result.stdout.decode(errors="replace"),
                                  result.stderr.decode(errors="replace")))
        return result.stdout.decode()
    builders = """
        import importlib.util, sys, tempfile
        from pathlib import Path
        spec = importlib.util.spec_from_file_location("isolated_exec", sys.argv[1])
        backend = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(backend)
        with tempfile.TemporaryDirectory(dir=Path(sys.argv[1]).parent) as base:
            # Exercise both generators even on hosts with just one toolchain.
            # A missing builder must not be resolved from the caller's PATH.
            tools = Path(base) / "tools"
            tools.mkdir()
            backend.SAFE_PATH = str(tools)
            try:
                backend.cmake_builder()
            except ValueError:
                pass
            else:
                raise AssertionError("missing isolated builder accepted")
            for tool, generator in (("ninja", "Ninja"), ("make", "Unix Makefiles")):
                program = tools / tool
                program.touch(mode=0o755)
                assert backend.cmake_builder() == (generator, str(program))
    """
    check([*entry[:-1], "-c", textwrap.dedent(builders), script])
    guest = """
        import ctypes, errno, os, socket, subprocess, sys
        from pathlib import Path
        assert os.getuid() == 65534 and os.getgid() == 65534
        facts = dict(line.split(':',1) for line in Path('/proc/self/status').read_text().splitlines() if ':' in line)
        assert all(int(facts[k].strip(),16)==0 for k in ('CapEff','CapPrm','CapBnd','CapAmb'))
        assert int(facts['NoNewPrivs'])==1 and int(facts['Seccomp'])==2
        assert not any(Path(p).exists() for p in ('/mnt','/run','/init','/sys','/root'))
        for name in ('/workspace/Other/marker','/usr/bin/gamesprout-marker','/etc/gamesprout-marker',REAL_MARKER):
            try:
                with open(name, 'w') as f: f.write('unexpected')
            except OSError as e:
                assert e.errno in (errno.EROFS,errno.EACCES,errno.ENOENT)
            else:
                raise AssertionError('unexpected write access: ' + name)
        for family in (socket.AF_INET, socket.AF_INET6, socket.AF_UNIX, socket.AF_VSOCK):
            try: socket.socket(family, socket.SOCK_STREAM)
            except PermissionError: pass
            else: raise AssertionError('unexpected network transport')
        with socket.socketpair()[0] as local:
            assert local.family == socket.AF_UNIX
        Path('owned').write_text('owner')
        Path('/tmp/ticket-marker').write_text('private')
        # Check the backing filesystem, not merely the guest's TEMP variable.
        fs = (ctypes.c_long * 64)()
        assert ctypes.CDLL(None).statfs(b"/tmp",ctypes.byref(fs)) == 0 and fs[0] == 0x01021994
        assert all(os.environ[k] == '/tmp' for k in ('TMPDIR','TMP','TEMP','AGENTAPP_SCRATCH','HOME'))
        subprocess.run([sys.executable,'-c',"import os, pathlib, tempfile;"
                        "assert tempfile.gettempdir() == os.environ['AGENTAPP_SCRATCH'] == '/tmp';"
                        "pathlib.Path(os.environ['TEMP'], 'child.txt').write_text('child');"
                        "pathlib.Path('child-build').mkdir()"], check=True)
        assert Path('/tmp/child.txt').read_text() == 'child'
    """
    rejected = command(first,"raise AssertionError('must not start')")
    if sys.platform=="darwin":
        with mac_guest(args.mac_host,backend.parent,rejected[len(entry):],direct=True) as proc:
            assert proc.wait(timeout=8)==125 and not proc.stdout.read()
    else:
        invalid = list(rejected)
        invalid[invalid.index("--workspace")+1] = linux_path(first)
        check(invalid,125)
    identity = one/"identity.json"
    identity.rename(one/"held.json")
    check(rejected,125)
    (one/"held.json").rename(identity)
    check(command(first, guest.replace("REAL_MARKER", repr(linux_path(real_project / "marker")))))
    assert not (first / "Owner/owned").exists() and not (first / "Owner/child-build").exists()
    assert (first / "Other/marker").read_text()=="original" and (real_project / "marker").read_text()=="original"
    unrelated = scratch / "unrelated"
    unrelated.mkdir()
    (unrelated/"keep").write_bytes(b"unrelated")
    # Use a separate barrier from the grandchild below. The second WSL launch
    # must never eat into the time in which we can detect a leaked process.
    hold = """
        import time
        from pathlib import Path
        assert not Path('/tmp/ticket-marker').exists() and not Path('/tmp/child.txt').exists()
        Path("/tmp/active").write_bytes(b"first")
        Path("/tmp/link").symlink_to(UNRELATED)
        print("active", flush=True)
        time.sleep(30)
    """.replace("UNRELATED",repr(linux_path(unrelated)))
    with launch(command(first, hold, ["--watch-stdin"])) as running:
        assert running.stdout.readline().strip()==b"active"
        check(command(second, """
            import os
            from pathlib import Path
            assert not Path('/tmp/ticket-marker').exists()
            assert not os.path.lexists('/tmp/link') and not Path('/tmp/active').exists()
            Path('/tmp/active').write_bytes(b'second')
            os._exit(0)
        """))
        assert running.poll() is None
        running.stdin.close()
        assert running.wait(timeout=8)==125
        assert not running.stdout.read()
    check(command(first, "raise AssertionError('must never execute')", scope="Other"), 125)
    direct = command(first, "raise AssertionError('must never execute')")
    direct[direct.index("--workspace")+1] = linux_path(real_project)
    if sys.platform=="darwin":
        with mac_guest(args.mac_host,backend.parent,direct[len(entry):],direct=True) as proc:
            assert proc.wait(timeout=8)==125 and not proc.stdout.read()
    else:
        check(direct,125)
    check(command(first, "from pathlib import Path; Path('invalid').symlink_to('/tmp/ticket-marker')"))
    assert not (first / "Owner/invalid").exists()
    # Wait for the grandchild (in its own process group) to announce itself.
    # It inherits our pipe, so a surviving process would print a second line.
    snippet = """
        import os, subprocess, sys, time
        assert not os.path.lexists('/tmp/link') and not os.path.exists('/tmp/active')
        subprocess.Popen([sys.executable, '-c', "import time;print('ready',flush=True);time.sleep(2);print('survived',flush=True)"],
                         start_new_session=True)
        time.sleep(30)
    """
    with launch(command(first, snippet, ["--watch-stdin"])) as running:
        assert running.stdout.readline().strip()==b"ready"
        running.stdin.close()
        assert running.wait(timeout=8)==125
        assert not running.stdout.read()
    assert (unrelated/"keep").read_bytes()==b"unrelated"
    view = backend.parent / "workspace"
    (view / "src").mkdir(parents=True)
    (view / "src/input.txt").write_text("original")
    def project(command, *options):
        return [*entry[:-1], linux_path(backend), "--workspace", linux_path(view),
                "--project", "--cwd", "src", *options, "--", "/bin/sh", "-c", command]
    shell = """set -eu
test "$PWD" = /workspace/src
test "$(cat input.txt)" = original
test ! -e ../ExportedFBX_model_test
test ! -e /tmp/test-file
echo changed > input.txt
/bin/sh -c 'mkdir ../ExportedFBX_model_test && touch "$AGENTAPP_SCRATCH/test-file"'
test -f /tmp/test-file
test -d ../ExportedFBX_model_test
"""
    check(project(shell, "--command-receipt"))
    receipt = json.loads(backend.with_name("command-result.json").read_bytes())
    assert receipt == {"exit_code":0, "workspaceChanged":False}
    check(project(shell + "exit 19"), 19)
    proof = backend.with_name("command-result.json")
    proof.unlink()
    check(project(shell + "sleep 20", "--timeout", "1", "--command-receipt"), 124)
    assert json.loads(proof.read_bytes()) == {"exit_code":124, "code":"TIMEOUT", "workspaceChanged":False}
    proof.unlink()
    check(project(shell + "exit 124", "--command-receipt"), 124)
    assert json.loads(proof.read_bytes()) == {"exit_code":124, "workspaceChanged":False}
    proof.unlink()
    if sys.platform == "darwin":
        denied = project("printf unexpected", "--command-receipt")
        with mac_guest(args.mac_host, backend.parent, denied[len(entry):], grant=False) as proc:
            assert proc.wait(timeout=8)==125 and not proc.stdout.read()
        assert not proof.exists()
        exchange_recovery(args.mac_host,launch,project("echo exchange-ready; sleep 15","--timeout","25"),proof)
    check(project(shell))
    check(project(shell, "--writable", "src"), 125)
    assert (view / "src/input.txt").read_text() == "original" and not (view / "ExportedFBX_model_test").exists()
    for work in (first, second):
        (work / "Owner/go.mod").write_text("module fixture\n\ngo 1.22\n")
        (work / "Owner/p.go").write_text("package p\nconst Value = 7\n")
    extra_source = first / "Owner/中文e\u0301.txt"
    extra_source.write_bytes("公开\n".encode())
    def build(work, call, revision=2, cwd="Owner", owner=None, expected=0, fresh=False, mode=None, system="go"):
        prefix = live(work)
        invocation = backend.parent if sys.platform=="darwin" else scratch / Path(prefix[len(entry)-1]).parent.name
        proof = invocation/"build-result.json"
        proof.unlink(missing_ok=True)
        actor = tickets[work].name
        check([*prefix, "--ticket", actor,
               "--writable", "Owner", "--cwd", cwd, "--build-system", system, "--build-owner", owner or actor,
               "--build-revision", str(revision), "--build-call", call, *(["--build-fresh"] if fresh else []),
               *(["--build-mode", mode] if mode else [])], expected)
        return json.loads(proof.read_bytes()) if proof.is_file() else None
    compiled = build(first, "original")
    assert compiled["reused"] is False and compiled["artifact_dir"]
    assert compiled["input_files"]["Owner/p.go"] == hashlib.sha256((first / "Owner/p.go").read_bytes()).hexdigest()
    # Qt exposes NFC names on macOS even on a filesystem returning decomposed
    # spelling. Compare the entire published set and hash, including Unicode.
    inventory = {}
    for path in first.rglob("*"):
        if path.is_file():
            key = path.relative_to(first).as_posix()
            if sys.platform=="darwin":
                key = unicodedata.normalize("NFC",key)
            assert key not in inventory
            inventory[key] = hashlib.sha256(path.read_bytes()).hexdigest()
    assert compiled["input_files"]==inventory, (compiled["input_files"],inventory)
    snapshot = json.dumps(sorted(inventory.items()),separators=(",",":")).encode()
    assert compiled["candidate_version"]==hashlib.sha256(snapshot).hexdigest()
    again = build(first, "same")
    assert again["reused"] is True and again["original_call_id"] == "original" and "artifact_dir" not in again
    assert again["input_files"] == compiled["input_files"]
    forced = build(first, "forced", fresh=True)
    assert forced["reused"] is False and forced["evidence_kind"] == "executed" and forced["original_call_id"] == "forced"
    assert forced["input_files"] == compiled["input_files"] and forced["artifact_dir"] != compiled["artifact_dir"]
    cached = build(first, "reuse-forced")
    assert cached["reused"] and cached["original_call_id"] == "forced"
    assert build(first, "wrong-owner", owner="2", expected=125) is None
    assert build(second, "other-order")["reused"] is False
    assert build(first, "new-revision", revision=3)["reused"] is False
    # An intervening command invalidates reuse, but does not inherit the last build's files.
    check(command(first, "from pathlib import Path; Path('/tmp/extra-input').write_text('different')"))
    assert build(first, "new-temp", revision=3)["reused"] is False
    same = build(first, "same-again", revision=3)
    assert same["reused"] and same["original_call_id"] == "new-temp"
    (first / "Owner/p.go").write_text("package p\nconst Value = missing\n")
    for call in ("failure", "retry-failure"):
        red = build(first, call, revision=3, expected=1)
        assert red["reused"] is False and not red["ok"] and red["candidate_version"] != compiled["candidate_version"]
    (first / "Owner/p.go").write_text("package p\nconst Value = 8\n")
    green = build(first, "fixed", revision=3)
    assert green["reused"] is False and green["candidate_version"] != red["candidate_version"]
    assert green["input_files"]["Owner/p.go"] == hashlib.sha256((first / "Owner/p.go").read_bytes()).hexdigest()
    assert green["input_files"]["Owner/p.go"] != compiled["input_files"]["Owner/p.go"]
    empty = build(first, "no-tests", mode="test", expected=1)
    assert not empty["ok"] and empty["mode"] == "test" and not empty["reused"]
    tests = first / "Owner/p_test.go"
    for name, body in (("skipped", "t.Skip()"), ("failed", "t.Fail()"), ("passing", "if Value != 8 {t.Fail()}")):
        tests.write_text('package p\nimport "testing"\nfunc TestValue(t *testing.T) {' + body + '}\n')
        receipt = build(first, name, mode="test", expected=0 if name == "passing" else 1)
        assert receipt["mode"] == "test" and receipt["ok"] == (name == "passing") and not receipt["reused"]
    repeated = build(first, "repeat-test", mode="test")
    assert repeated["evidence_kind"] == "executed" and repeated["original_call_id"] == "repeat-test"
    assert repeated["candidate_version"] == receipt["candidate_version"] and not repeated["reused"]
    available = json.loads(check(command(first, """
        import json, shutil
        print(json.dumps([p for p in ("cmake","ctest","make","gmake","smake","ninja","ninja-build","samu")
                          if shutil.which(p)]))
    """)))
    if "cmake" in available and "ctest" in available and len(available) > 2:
        project = first / "Owner/CMakeLists.txt"
        setup = "cmake_minimum_required(VERSION 3.20)\nproject(fixture NONE)\nenable_testing()\n"
        if sys.platform == "darwin":
            (first / "Unused" / "Nested").mkdir(parents=True)
            setup += 'if(IS_DIRECTORY "../Unused")\nmessage(FATAL_ERROR "unsigned empty directory")\nendif()\n'
        generator = "Unix Makefiles" if {"make","gmake","smake"}.intersection(available) else "Ninja"
        setup += f'if(NOT CMAKE_GENERATOR STREQUAL "{generator}")\nmessage(FATAL_ERROR "wrong builder")\nendif()\n'
        project.write_text(setup)
        assert not build(first, "no-ctest", system="cmake", mode="test", expected=8)["ok"]
        project.write_text(setup + 'add_test(NAME probe COMMAND "${CMAKE_COMMAND}" -E true)\n')
        compiled = build(first, "cmake-build", system="cmake")
        assert compiled["ok"] and not compiled["reused"]
        again = build(first, "cmake-cached", system="cmake")
        assert again["reused"] and again["original_call_id"] == "cmake-build"
        tested = build(first, "ctest", system="cmake", mode="test")
        assert tested["ok"] and not tested["reused"] and tested["evidence_kind"] == "executed"
        assert tested["candidate_version"] == compiled["candidate_version"]
    else:
        assert build(first, "missing-ctest", system="cmake", mode="test", expected=125) is None
    print("PASS: disposable project and ticket writes, private child temp, read-only peers, inaccessible source,"
          " capabilities and network, independent tickets, crash recovery and active leases, timeout and cancellation; "
          "scoped build evidence, forced builds, fresh tests, empty suites, stale revisions and failed build invalidation.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--mac-host", required=sys.platform=="darwin", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="agentapp-namespace-", dir=args.scratch) as scratch:
        run(args, Path(scratch).resolve())
