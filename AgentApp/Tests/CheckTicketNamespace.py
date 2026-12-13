"""Exercise the real WSL/Linux isolation backend with disposable canaries."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import textwrap
import time
import uuid


def linux_path(path):
    path = path.resolve()
    if os.name != "nt":
        return str(path)
    return "/mnt/" + path.drive[0].lower() + "/" + "/".join(path.parts[1:])


def seed(root, number):
    project = "NamespaceIsolation"
    workspace = root / "workspaces" / hashlib.sha256(project.encode()).hexdigest() / "tickets" / str(number) / "workspace"
    for name in ("Owner", "Other"):
        (workspace / name).mkdir(parents=True)
    (workspace / "Other" / "marker").write_text("original")
    (workspace.parent / "identity.json").write_text(json.dumps({
        "version": 1, "workspaceId": str(uuid.uuid4()), "projectId": project, "actorId": str(number),
        "number": number, "writableDirectories": ["Owner"],
    }))
    return workspace


def run(args, root):
    first, second = seed(root, 1), seed(root, 2)
    real_project = root / "source"
    real_project.mkdir()
    (real_project / "marker").write_text("original")
    script = linux_path(Path(__file__).resolve().parents[1] / "Modules/ToolRunModule/isolated_exec.py")
    entry = (["wsl.exe", "--cd", "/", "--exec"] if os.name == "nt" else []) + ["/usr/bin/python3", "-I", script]
    def command(work, snippet, extra=(), scope="Owner"):
        return [*entry, "--workspace", linux_path(work), "--writable", scope, "--cwd", "Owner",
                *extra, "--", "/usr/bin/python3", "-c", textwrap.dedent(snippet)]
    def check(cmd, code=0):
        result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=45)
        if result.returncode != code:
            raise AssertionError((result.returncode, result.stdout.decode(errors="replace"),
                                  result.stderr.decode(errors="replace")))
        return result.stdout.decode()
    guest = """
        import errno, os, socket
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
    """
    check(command(first, guest.replace("REAL_MARKER", repr(linux_path(real_project / "marker")))))
    assert (first / "Owner/owned").read_text()=="owner"
    assert (first / "Other/marker").read_text()=="original" and (real_project / "marker").read_text()=="original"
    check(command(first, "from pathlib import Path; assert Path('/tmp/ticket-marker').read_text()=='private'"))
    check(command(second, "from pathlib import Path; assert not Path('/tmp/ticket-marker').exists()"))
    check(command(first, "raise AssertionError('must never execute')", scope="Other"), 125)
    check(command(real_project, "raise AssertionError('must never execute')"), 125)
    check(command(first, "from pathlib import Path; Path('invalid').symlink_to('/tmp/ticket-marker')"), 125)
    assert not (first / "Owner/invalid").exists()
    # Wait for a live grandchild (in a separate process group), then drop the owner's
    # pipe. A fresh invocation checks that it did not survive namespace shutdown.
    snippet = """
        import subprocess, sys, time
        subprocess.Popen([sys.executable, '-c', "import time;from pathlib import Path;time.sleep(2);Path('/tmp/survived').touch()"],
                         start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        print('ready', flush=True)
        time.sleep(30)
    """
    with subprocess.Popen(command(first, snippet, ["--watch-stdin"]), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as running:
        assert running.stdout.readline().strip()==b"ready"
        running.stdin.close()
        assert running.wait(timeout=8)==125
    time.sleep(2.4)
    check(command(first, "from pathlib import Path; assert not Path('/tmp/survived').exists()"))
    # Reproduce Qt's per-invocation private receipt path. No repository source or real project's files are writable.
    backend = root / "supervisor" / "isolated_exec.py"
    backend.parent.mkdir()
    shutil.copyfile(Path(__file__).resolve().parents[1] / "Modules/ToolRunModule/isolated_exec.py", backend)
    for work in (first, second):
        (work / "Owner/go.mod").write_text("module fixture\n\ngo 1.22\n")
        (work / "Owner/p.go").write_text("package p\nconst Value = 7\n")
    def build(work, call, revision=2, cwd="Owner", owner=None, expected=0, fresh=False, mode=None, system="go"):
        proof = backend.with_name("build-result.json")
        proof.unlink(missing_ok=True)
        actor = work.parent.name
        check([*entry[:-1], linux_path(backend), "--workspace", linux_path(work), "--ticket", actor,
               "--writable", "Owner", "--cwd", cwd, "--build-system", system, "--build-owner", owner or actor,
               "--build-revision", str(revision), "--build-call", call, *(["--build-fresh"] if fresh else []),
               *(["--build-mode", mode] if mode else [])], expected)
        return json.loads(proof.read_bytes()) if proof.is_file() else None
    compiled = build(first, "original")
    assert compiled["reused"] is False and compiled["artifact_dir"]
    assert compiled["input_files"]["Owner/p.go"] == hashlib.sha256((first / "Owner/p.go").read_bytes()).hexdigest()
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
    # Even with identical source, an intervening command may have changed /tmp and its build products.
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
    if check(command(first, "import shutil; print(bool(shutil.which('cmake') and shutil.which('ctest')))")).strip() == "True":
        project = first / "Owner/CMakeLists.txt"
        setup = "cmake_minimum_required(VERSION 3.20)\nproject(fixture NONE)\nenable_testing()\n"
        project.write_text(setup)
        assert not build(first, "no-ctest", system="cmake", mode="test", expected=8)["ok"]
        project.write_text(setup + 'add_test(NAME probe COMMAND "${CMAKE_COMMAND}" -E true)\n')
        assert build(first, "ctest", system="cmake", mode="test")["ok"]
    else:
        assert build(first, "missing-ctest", system="cmake", mode="test", expected=125) is None
    print("PASS: own writes, read-only peers, inaccessible source, capabilities and network, persistent private temp,"
          " separate tickets, provenance validation, rejected symlink, cancellation of descendants; "
          "scoped build evidence, forced builds, fresh tests, empty suites, stale revisions and failed build invalidation.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scratch", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="agentapp-namespace-", dir=args.scratch) as scratch:
        run(args, Path(scratch))
