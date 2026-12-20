"""Single-use guest controller. Only PID 1 and this controller see /exchange."""

import hashlib
import json
import os
from pathlib import Path
import selectors
import shutil
import subprocess
import sys
import traceback


EXCHANGE = Path("/exchange")
ROOT = Path("/agent")
RUN = ROOT / "run"
PROGRAM = """import sys
from pathlib import Path
image = sys.argv.pop(1)
source = Path('/agent/supervisor.py').read_bytes()
limits = Path('/agent/DocumentLimits.def').read_bytes()
sys.argv[0] = '/agent/run/isolated_exec.py'
exec(compile(source,sys.argv[0],'exec'),dict(__name__='__main__',__file__=sys.argv[0],
    _HOST_SOURCE=source,_HOST_LIMITS=limits,_HOST_GUEST_ID=image))
"""


def supervise(args, image):
    # Project code gets pipes, never a descriptor for the host exchange.
    proc = subprocess.Popen(["/usr/bin/python3", "-I", "-S", "-B", "-c", PROGRAM, image, *args],
                            cwd=RUN, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    size = 0
    granted = False
    with selectors.DefaultSelector() as pipes, (EXCHANGE / "out").open("xb", buffering=0) as out, \
            (EXCHANGE / "err").open("xb", buffering=0) as err:
        pipes.register(proc.stdout, selectors.EVENT_READ, out)
        pipes.register(proc.stderr, selectors.EVENT_READ, err)
        while pipes.get_map() or proc.poll() is None:
            for key, _ in pipes.select(0.04):
                block = os.read(key.fd, 65536)
                if not block:
                    pipes.unregister(key.fileobj)
                    continue
                size += len(block)
                if size > 64 << 20 or key.data.write(block) != len(block):
                    raise RuntimeError("Guest output limit exceeded")
            if not granted and (EXCHANGE / "grant").exists() and proc.poll() is None:
                proc.stdin.write(b"G")
                proc.stdin.flush()
                granted = True
    return proc.wait()


def main():
    # The namespace supervisor runs on private Linux files so host share
    # permissions, aliases and inode semantics cannot become guest authority.
    job = json.loads((EXCHANGE / "request.json").read_bytes())
    shutil.copytree(EXCHANGE / "run", RUN)
    state = None
    if job["ticket"]:
        shutil.copytree(EXCHANGE / "data", ROOT / "data")
        ticket = Path(job["ticket"])
        for proof in ticket.glob("build-inputs-*.json"):
            proof.chmod(0o400)
        # Match isolated_exec.ticket's generation key before accepting a
        # grant. Older workspace generations cannot be republished.
        identity = json.loads((ticket / "identity.json").read_bytes())
        key = [str(ticket), identity["projectId"], identity["actorId"],
               str(identity["number"]), identity["workspaceId"]]
        state = ticket / ("isolation-" + hashlib.sha256(json.dumps(key).encode()).hexdigest())
        (EXCHANGE / "generation").write_text(state.name)
    code = supervise(job["args"],job["image"])
    if not 0 <= code <= 255:
        raise RuntimeError("Supervisor terminated without an exit code")
    response = EXCHANGE / "response"
    response.mkdir()
    for name in ("command-result.json", "export-result.json", "build-result.json"):
        if (RUN / name).is_file():
            shutil.copyfile(RUN / name, response / name)
    if state and code == 0 and (RUN / "build-result.json").is_file():
        record = json.loads((RUN / "build-result.json").read_bytes())
        dest = response / state.name
        dest.mkdir()
        if record.get("mode") == "plugin" and not record.get("reused"):
            product = "build-" + record["plugin_sha256"]
            shutil.copytree(state / "plugins" / product, dest / "plugins" / product)
        if (state / "last-success.json").is_file():
            shutil.copyfile(state / "last-success.json", dest / "last-success.json")
    (EXCHANGE / "status").write_text(str(code))


if __name__ == "__main__":
    try:
        main()
    except Exception:
        traceback.print_exc()
        sys.exit(125)
