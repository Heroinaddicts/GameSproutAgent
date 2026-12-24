"""Private skill binding for the embedded REA SDK client."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import runpy
import stat
import subprocess
import threading


class Refused(Exception):
    """Never include provider text or local paths in public diagnostics."""


def sibling(name):
    script = Path(__file__).resolve().with_name(name)
    info = script.lstat()
    if (script.is_relative_to(Path.cwd().resolve()) or not stat.S_ISREG(info.st_mode)
            or info.st_nlink != 1 or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise Refused("Use the installed REA client outside the project")
    return script, info


def runner():
    script, info = sibling("rea_mcp.mjs")
    with script.open(encoding="utf-8") as stream:
        if not os.path.samestat(info, os.fstat(stream.fileno())):
            raise Refused("The REA client changed during startup")
        return stream.read()


class Service:
    """One isolated Node process, with a host-selected, immutable operation set."""
    def __init__(self, node, package, files, home, *, env, allowed, backend=None):
        self.allowed = frozenset(allowed)
        self.home = home
        self.env = env
        self.seconds = 480 if backend else 25
        flags = ["--no-addons"]
        if backend:
            # Only native.py stages and verifies this private backend. REA owns
            # its headless provider processes in the native Windows job.
            flags = ["--allow-addons", "--allow-child-process",
                     f"--allow-fs-read={backend}", f"--allow-fs-write={home}"]
        script = runner() + (
            "\nawait reaSession(process.argv[1],process.argv.slice(2),"
            f"{self.seconds * 1000}).catch(()=>{{process.exitCode=1}});")
        self.command = [node, "--permission", *flags,
                        *(f"--allow-fs-read={root}" for root in (package, files, home)),
                        "--no-global-search-paths", "--disallow-code-generation-from-strings",
                        "--max-old-space-size=384" if backend else "--max-old-space-size=192",
                        "--input-type=module", "--eval", script, package, *sorted(self.allowed)]

    def __enter__(self):
        # A retained Evidence session can span many calls. Own one lease
        # until the worker has stopped, including on failed initialization.
        with ExitStack() as stack:
            shared, _ = sibling("backend.py")
            lease = runpy.run_path(str(shared))["rea_lease"]
            remaining = stack.enter_context(lease(self.seconds))
            self.process = subprocess.Popen(self.command, cwd=self.home, env=self.env, stdin=subprocess.PIPE,
                                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                            creationflags=subprocess.CREATE_NO_WINDOW)
            self.deadline = None
            stack.callback(self._close)
            self.deadline = threading.Timer(remaining(), self.process.kill)
            self.deadline.start()
            if self._receive().get("ready") is not True:
                raise Refused("Unable to initialize the packaged REA service")
            self._resources = stack.pop_all()
            return self

    def _close(self):
        try:
            self.process.stdin.close()
            self.process.wait(timeout=10)
        finally:
            if self.deadline is not None:
                self.deadline.cancel()
            if self.process.poll() is None:
                self.process.kill()
                self.process.wait()
            self.process.stdout.close()

    def __exit__(self, exc_type, exc, traceback):
        self._resources.close()
        if exc_type is None and self.process.returncode:
            raise Refused("The isolated REA service did not close normally")

    def _receive(self):
        line = self.process.stdout.readline(16 * 1024 * 1024)
        if not line.endswith(b"\n"):
            raise Refused("REA stopped or exceeded the response limit")
        reply = json.loads(line)
        if not isinstance(reply, dict):
            raise Refused("Unexpected REA response")
        return reply

    def call(self, tool, **arguments):
        if tool not in self.allowed:
            raise Refused("Operation outside this REA session")
        data = json.dumps(dict(name=tool, arguments=arguments), ensure_ascii=False,
                          allow_nan=False, separators=(",", ":")).encode("utf-8")
        self.process.stdin.write(data + b"\n")
        self.process.stdin.flush()
        reply = self._receive()
        if reply.get("retainedError") == "limit":
            raise Refused("REA output limit or unavailable retained delivery. Use a smaller input (8 MiB Evidence cap)")
        if reply.get("retainedError") == "invalid":
            raise Refused("REA could not authenticate the retained result or its page coverage")
        if reply.get("isError") or not isinstance(reply.get("structuredContent"), dict):
            raise Refused("REA rejected the request. Check the static input and backend requirements")
        return reply["structuredContent"]

    def evidence(self, operation, digest=None, **arguments):
        record = self.call(operation, **arguments)
        if (record["operation"] != operation or record["evidence_format"] != 2
                or not re.fullmatch(r"ev_[a-f0-9]{64}", record["evidence_id"])):
            raise Refused("Expected complete REA Evidence")
        if digest is not None:
            subject = record["subject"]["identity"]
            if subject["kind"] != "file" or subject["sha256"] != digest:
                raise Refused("Unexpected file identity in REA Evidence")
        return record
