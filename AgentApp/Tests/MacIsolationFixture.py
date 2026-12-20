"""Exercise the production macOS isolation host using the real ownership handshake."""
from contextlib import contextmanager
import fcntl
import json
from pathlib import Path
import select
import shutil
import subprocess
import uuid


def probe(host):
    result = subprocess.run([host, "--probe"], cwd=host.parent, input=b"", capture_output=True, timeout=40)
    assert result.returncode == 0, result.stderr
    assert json.loads(result.stdout) == {"isolation":True, "go":True, "cmake":True, "ctest":True}, result.stdout


@contextmanager
def guest(host, fixture, args, *, grant=True, direct=False):
    assert host.is_absolute() and host.is_file()
    assert args[0] == "--workspace"
    scratch = fixture.parent / uuid.uuid4().hex
    scratch.mkdir(mode=0o700)
    st = scratch.stat()
    command = [host, "--scratch", scratch, "--workspace"]
    source = Path(args[1])
    command.append(source if direct else shutil.copytree(source, scratch / "workspace"))
    workspace = "/agent/run/workspace"
    options = [option for option in args[2:] if option != "--watch-stdin"]
    live = []
    if "--project" not in args:
        assert options[0]=="--live-view"
        ticket = Path(options[1])
        assert ticket.parts[-4]=="workspaces" and ticket.parts[-2]=="tickets"
        command.extend(["--ticket-dir",ticket])
        live = ["--live-view","/agent/data/" + "/".join(ticket.parts[-4:])]
        options = options[2:]
    build = "--build-system" in options
    if not build and "--command-receipt" not in options:
        options.insert(0, "--command-receipt")
    command.extend(["--", "--workspace", workspace, *live, "--await-owner", "--watch-stdin", *options])
    receipt = scratch / ("build-result.json" if build else "command-result.json")
    with scratch.with_suffix(".lease").open("xb") as lease:
        fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
        lease.write(f"AgentApp.CommandScratch/1:{scratch.name}:{st.st_dev}:{st.st_ino}".encode())
        lease.flush()
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, cwd=host.parent) as proc:
            try:
                # The production host streams its embedded resources unchanged for
                # every invocation. Use the pair frozen when this suite started.
                for resource in ("isolated_exec.py", "DocumentLimits.def"):
                    data = (fixture / resource).read_bytes()
                    try:
                        proc.stdin.write(str(len(data)).encode() + b"\n" + data)
                        proc.stdin.flush()
                    except BrokenPipeError:
                        # Invalid workspace identities may be rejected before the frames.
                        break
                assert select.select([proc.stdout], [], [], 45)[0], "No guest handshake"
                line = proc.stdout.readline()
                if line:
                    assert line == b"AGENTAPP_READY\n", line
                    if grant:
                        proc.stdin.write(b"G")
                        proc.stdin.flush()
                    else:
                        proc.stdin.close()
                else:
                    assert proc.wait(timeout=8) == 125 and not receipt.exists(), "Unaccounted guest exit"
                yield proc
                if receipt.is_file():
                    assert grant
                    shutil.copyfile(receipt, fixture / receipt.name)
            finally:
                if proc.poll() is None:
                    proc.stdin.close()
                    proc.wait(timeout=12)
