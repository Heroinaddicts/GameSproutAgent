"""Offline Windows service boundary and real cross-process resource tests."""

import argparse
import _winapi
import contextlib
import hashlib
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time
import uuid

APP = Path(__file__).resolve().parents[3]
sys.dont_write_bytecode = True
sys.path.insert(0, str(APP / "Tests"))
sys.path.insert(0, str(APP / "Tools/Skills/dotnet-engineering/scripts"))
from ReaInspection import sample
import backend


def uid():
    return str(uuid.uuid4())


class Wire:
    """Exercise the private transport, independent of the desktop/MCP fixture."""
    def __init__(self, source, sink, grant=None):
        self.source, self.sink, self.grant = source, sink, grant
        self.messages = queue.Queue()
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        data = b""
        try:
            while chunk := self.source.read(65536):
                data += chunk
                while b"\n" in data:
                    line, data = data.split(b"\n", 1)
                    self.messages.put(json.loads(line))
        except (ValueError, OSError):
            pass
        finally:
            self.messages.put(None)

    def send(self, op, **fields):
        if self.grant:
            fields["grant"] = self.grant
        if op not in ("init", "release", "revoke", "pause", "resume"):
            fields.setdefault("id", uid())
        frame = json.dumps(dict(op=op, **fields), separators=(",", ":")).encode() + b"\n"
        assert self.sink.write(frame) == len(frame)
        self.sink.flush()
        return fields.get("id")

    def read_frame(self):
        msg = self.messages.get(timeout=35)
        assert msg is not None, "REA endpoint closed early"
        return msg

    def result(self, expected, *, running=False, error=None):
        msg = self.read_frame()
        if running:
            assert msg == {"phase": "running", "id": expected}, msg.get("result", {}).get("code")
            msg = self.read_frame()
        assert msg["id"] == expected and msg["ok"] is (error is None), msg.get("result", {}).get("code")
        result = msg["result"]
        if error:
            assert result["code"] == error and result["ok"] is False and result["message"]
        return result

    def inspect(self, args, thread="root", **fields):
        return self.send("inspect", threadId=thread, args=args, **fields)


@contextlib.contextmanager
def service(executable, runtime, data):
    data.mkdir()
    process = subprocess.Popen([executable], stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0,
                               cwd=data, creationflags=subprocess.CREATE_NO_WINDOW,
                               env={"SystemRoot": os.environ["SystemRoot"], "PATH": str(executable.parent)})
    try:
        owner = Wire(process.stdout, process.stdin)
        owner.send("init", data=data.as_posix(), runtime=runtime.as_posix(), trace=False)
        yield owner
    finally:
        process.stdin.close()
        try:
            assert process.wait(timeout=10) == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            process.stdout.close()
    assert not list(data.glob("rea-*")), "Private snapshots survived shutdown"


def resolve(owner, project):
    grant = uid() + uid()
    endpoint = owner.result(owner.send("resolve", project=project.name, root=project.as_posix(), drive="", grant=grant))
    assert endpoint["pipe"].lower().startswith("\\\\.\\pipe\\")
    return endpoint["pipe"], grant


class Duplex:
    # A synchronous ReadFile would block the first WriteFile on the same
    # handle. Match the stdio peer's full-duplex named pipe semantics.
    def __init__(self, pipe):
        self.handle = _winapi.CreateFile(pipe, _winapi.GENERIC_READ | _winapi.GENERIC_WRITE, 0,
                                         0, _winapi.OPEN_EXISTING, _winapi.FILE_FLAG_OVERLAPPED, 0)

    def read(self, size):
        op, _ = _winapi.ReadFile(self.handle, size, True)
        length, status = op.GetOverlappedResult(True)
        return op.getbuffer()[:length] if not status else b""

    def write(self, data):
        op, _ = _winapi.WriteFile(self.handle, data, True)
        length, status = op.GetOverlappedResult(True)
        assert not status
        return length

    def flush(self):
        pass

    def close(self):
        _winapi.CloseHandle(self.handle)


def peer(stack, pipe, grant):
    stream = Duplex(pipe)
    stack.callback(stream.close)
    return Wire(stream, stream, grant)


@contextlib.contextmanager
def hold_all():
    kernel = backend._kernel()
    leases = []
    try:
        count = backend._capacity(kernel)
        assert count > 0
        for index in range(count):
            handle = backend._claim(kernel, backend._SLOTS + str(index))
            assert handle, "Service test must run with no other REA work"
            leases.append(handle)
        print("real resource capacity", count, flush=True)

        def release():
            backend._release(kernel, leases.pop())

        yield release
    finally:
        for handle in leases:
            backend._release(kernel, handle)


def check(executable, runtime, root):
    args = dict(path="sample.bin", view="inspect_native_exports", query="ExampleExport")
    project = root / "project"
    project.mkdir()
    target = project / args["path"]
    target.write_bytes(sample())
    with contextlib.ExitStack() as stack:
        owner = stack.enter_context(service(executable, runtime, root / "profile"))
        pipe, grant = resolve(owner, project)
        fake = peer(stack, pipe, uid() + uid())
        fake.result(fake.send("definition"), error="INVALID_WORKSPACE")
        client = peer(stack, pipe, grant)
        schema = client.result(client.send("definition"))
        assert schema["name"] == "rea_inspect" and not schema["inputSchema"]["additionalProperties"]
        client.result(client.send("inspect", args=args), error="INVALID_ARGUMENT")
        client.result(client.inspect(args, root=project.as_posix()), error="INVALID_ARGUMENT")
        client.result(client.inspect(dict(args, path="../outside.bin")), running=True, error="OUT_OF_SCOPE")
        second = stack.enter_context(service(executable, runtime, root / "other"))
        other = peer(stack, *resolve(second, project))
        other.result(other.send("definition"))
        lease = uid()
        with hold_all() as release:
            cohort = uid()
            full = {client.inspect(args, thread="agent-" + str(n % 4), leaseId=cohort) for n in range(32)}
            client.result(client.inspect(args, thread="another"), error="REA_QUEUE_LIMIT")
            assert client.result(client.inspect({"view": "catalog"}), running=True)["view"] == "catalog"
            sibling = root / "sibling"
            sibling.mkdir()
            alt = peer(stack, *resolve(owner, sibling))
            another = alt.inspect(args)
            alt.send("cancel", id=another)
            alt.result(another, error="CANCELLED")
            client.send("release", leaseId=cohort)
            for _ in range(32):
                event = client.read_frame()
                assert event["ok"] is False and event["result"]["code"] == "CANCELLED"
                full.remove(event["id"])
            assert not full
            # Deterministic barriers: metadata and cancellations complete
            # while no backend slot exists. Never infer a phase from a delay.
            queued = client.inspect(args, leaseId=lease)
            released = client.inspect(args, leaseId=uid())
            interrupted = client.inspect(args, thread="child")
            client.send("cancel", id=interrupted)
            client.result(interrupted, error="CANCELLED")
            catalog = client.inspect({"view": "catalog"})
            assert client.result(catalog, running=True)["view"] == "catalog"
            client.send("cancel", id=released)
            client.result(released, error="CANCELLED")
            release()
            page = client.result(queued, running=True)
            assert page["items"] == ["导出 ExampleExport"] and not page["cache_hit"]
            assert page["sha256"] == hashlib.sha256(sample()).hexdigest()
            same = client.inspect(args, leaseId=lease)
            assert client.result(same, running=True)["cache_hit"]
            # The SDK holds the last OS lease for this retained parent.
            assert len(list((root / "profile").glob("rea-*"))) == 1
            started = time.monotonic()
            with backend.rea_lease(10) as remaining:
                assert remaining() > 0
                print("retained slot yielded to engineering", round(time.monotonic() - started, 3), flush=True)
            fresh = client.inspect(args, leaseId=lease)
            assert not client.result(fresh, running=True)["cache_hit"]
            forwarded = other.inspect(args)
            assert not other.result(forwarded, running=True)["cache_hit"]
            cancel_lease = uid()
            with backend.rea_lease(10):
                waiting = client.inspect(args, leaseId=cancel_lease)
                client.send("release", leaseId=cancel_lease)
                client.result(waiting, error="CANCELLED")
                pending = owner.send("preview", project=project.name, root=project.as_posix(), drive="", args=args)
                owner.send("cancel", id=pending)
                owner.result(pending, error="CANCELLED")
        # More than the former fixed worker limit, each with its own real
        # phase, original ID and successful terminal output.
        submitted = {client.inspect(args, thread=uid()) for _ in range(4)}
        started = set()
        while submitted:
            event = client.read_frame()
            key = event["id"]
            assert key in submitted
            if event.get("phase") == "running":
                assert key not in started
                started.add(key)
            else:
                assert key in started and event["ok"] and event["result"]["items"] == page["items"]
                submitted.remove(key)
        owner.send("pause")
        barrier = owner.send("preview", project=project.name, root=project.as_posix(), drive="", args=args)
        owner.result(barrier, error="INVALID_WORKSPACE")
        assert client.read_frame() == {"phase": "paused"}
        client.result(client.inspect(args), error="INVALID_WORKSPACE")
        owner.send("resume")
        _, extra = resolve(owner, project)
        assert client.read_frame() == {"phase": "resumed"}
        client.result(client.inspect({"view": "catalog"}), running=True)
        owner.send("revoke", grant=grant)
        assert client.messages.get(timeout=5) is None
        surviving = peer(stack, pipe, extra)
        assert surviving.result(surviving.inspect(args), running=True)["items"] == page["items"]
        filtered = surviving.result(surviving.inspect(dict(view="strings", path=args["path"], query="ReaFixture one")), running=True)
        assert filtered["sha256"] == page["sha256"] and filtered["items"] == ["ReaFixture one"]
    assert target.read_bytes() == sample()
    print("REA service authorization, retained evidence, cancellation, release and competition OK")


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("--app", required=True, type=Path)
    parser.add_argument("--scratch", required=True, type=Path)
    args = parser.parse_args()
    runtime = next(parent / "runtime/rea" for parent in APP.parents if (parent / "runtime/rea").is_dir())
    assert args.app.is_absolute() and args.scratch.is_absolute()
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as directory:
        check(args.app.with_name("AgentReaService.exe"), runtime, Path(directory))


if __name__ == "__main__":
    main()
