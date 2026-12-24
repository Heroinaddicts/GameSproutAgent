"""Windows REA admission checks. Only the test's own named events are used."""
import argparse
from contextlib import chdir
import ctypes
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import uuid


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def limits(api):
    class Machine:
        def GetActiveProcessorCount(self, groups):
            assert groups == 0xffff
            return self.cpu

        def GlobalMemoryStatusEx(self, pointer):
            status = pointer._obj
            assert status.length == ctypes.sizeof(status) == 64
            status.total = self.total << 20
            status.available = self.free << 20
            return self.ok

    host = Machine()
    host.ok = True
    for host.cpu, host.total, host.free, expected in (
        (1, 1800, 1280, 1), (5, 32768, 8192, 2), (24, 6143, 4096, 2),
        (32, 65536, 16384, 8), (32, 65536, 2047, 1), (32, 65536, 2048, 2),
        (32, 65536, 1279, 0), (32, 65536, 128, 0),
    ):
        assert api._capacity(host) == expected
    for host.cpu, host.ok in ((0, True), (16, False)):
        try:
            api._capacity(host)
        except OSError:
            continue
        raise AssertionError("System query failure granted capacity")
    assert 0 <= api._capacity(api._kernel()) <= 8


def containment_failure(api):
    from unittest.mock import patch

    # Before the first real lease, force assignment failure. Nothing may be
    # launched, and the failed job and claimed slot must both be closed.
    kernel = api._kernel()
    api._capacity = lambda k: 1
    name = api._SLOTS + "0"
    with (patch.object(api, "_kernel", return_value=kernel),
          patch.object(kernel, "AssignProcessToJobObject", return_value=False),
          patch.object(api, "_release", wraps=api._release) as close):
        try:
            with api.rea_lease(3):
                raise AssertionError("Admitted an uncontained process")
        except OSError:
            pass
        kernel.AssignProcessToJobObject.assert_called_once()
        assert close.call_count == 2
    slot = api._claim(kernel, name)
    assert slot
    api._release(kernel, slot)


def descendant(source, prefix):
    # Only this synthetic backend holds the marker, independent of the
    # runner's stdin. Its stdout keeps the test pipe open until it exits.
    api = load(Path(source))
    kernel = api._kernel()
    marker = api._claim(kernel, prefix + "descendant")
    assert marker
    kernel.WaitForSingleObject.argtypes = (ctypes.c_void_p, ctypes.c_uint32)
    kernel.WaitForSingleObject.restype = ctypes.c_uint32
    print("running", flush=True)
    kernel.WaitForSingleObject(marker, 20000)  # Bounded even if containment fails.
    print("uncontained", flush=True)


def child(source, prefix):
    api = load(Path(source))
    api._SLOTS = prefix
    api._capacity = lambda kernel: 1
    with api.rea_lease(10):
        entry = "import runpy,sys;runpy.run_path(sys.argv[1])['descendant'](*sys.argv[2:])"
        backend = subprocess.Popen([sys.executable, "-I", "-B", "-S", "-c", entry,
                                    str(Path(__file__).resolve()), source, prefix],
                                   stdin=subprocess.DEVNULL, stdout=sys.stdout,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        if sys.stdin.readline().strip() == "abandon":
            os._exit(17)  # Simulate this isolated client's abrupt exit.
        backend.kill()
        backend.wait()


def contention(api, work):
    # No desktop or project grant. Do not contend with unrelated test trees.
    assert api._SLOTS == "Local\\GameSprout.AgentApp.Rea.v1."
    api._SLOTS += "test." + uuid.uuid4().hex + "."
    containment_failure(api)
    kernel = api._kernel()
    first = api._SLOTS + "0"
    marker = api._SLOTS + "wait"
    backend = api._SLOTS + "descendant"

    def assert_free(name):
        free = api._claim(kernel, name)
        assert free
        api._release(kernel, free)

    entry = "import runpy,sys;runpy.run_path(sys.argv[1])['child'](*sys.argv[2:])"
    cmd = [sys.executable, "-I", "-B", "-S", "-c", entry, str(Path(__file__).resolve()), api.__file__, api._SLOTS]
    env = dict(TEMP=str(work), TMP=str(work), HOME=str(work), USERPROFILE=str(work))
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                          env=env, cwd=work, creationflags=subprocess.CREATE_NO_WINDOW) as holder:
        try:
            assert holder.stdout.readline().strip() == "running"
            assert api._claim(kernel, backend) is None
            assert api._claim(kernel, first) is None
            api._capacity = lambda k: 2
            with api.rea_lease(3):
                assert api._claim(kernel, api._SLOTS + "1") is None
            api._capacity = lambda k: 1
            try:
                with api.rea_lease(0.12):
                    raise AssertionError("A waiting client entered an occupied slot")
            except TimeoutError:
                pass
            assert api._claim(kernel, first) is None
            assert_free(marker)
        finally:
            output, _ = holder.communicate("abandon\n", timeout=10)
            assert not output, output
        assert holder.returncode == 17
    assert_free(backend)
    assert_free(first)
    # Observe a second waiter sharing the signal and withdrawing without
    # clearing our own handle. The signal must be gone before execution.
    def pressure(k):
        yield 0
        assert api._claim(k, marker) is None
        other = api._claim(k, marker, shared=True)
        assert other
        api._release(k, other)
        assert api._claim(k, marker) is None
        yield 1

    samples = pressure(kernel)
    api._capacity = lambda k: next(samples)
    try:
        with api.rea_lease(3) as remaining:
            assert_free(marker)
            assert 0 < remaining() < 3 and api._claim(kernel, first) is None
            raise InterruptedError("cancelled")
    except InterruptedError:
        pass
    # Interrupt during the wait, before any child has been created.
    def interrupted():
        yield 0
        assert api._claim(kernel, marker) is None
        raise KeyboardInterrupt

    samples = interrupted()
    try:
        with api.rea_lease(3):
            raise AssertionError("Cancellation was ignored")
    except KeyboardInterrupt:
        pass
    assert_free(marker)
    api._capacity = lambda k: 1
    with api.rea_lease(3):
        assert api._claim(kernel, first) is None
        assert_free(marker)
    assert_free(first)


def launch_failures(api, scripts, work):
    from unittest.mock import patch

    # Inject a missing executable at the process boundary, not a synthetic
    # analysis result. Check occupancy while starting and release on error.
    dotnet = load(scripts / "dotnet.py")
    sdk = load(scripts / "rea_mcp.py")
    web = load(scripts.parents[1] / "web-engineering/scripts/rea_web.py")
    web.dotnet, web.backend = dotnet, api
    kernel = api._kernel()
    slot = api._SLOTS + "0"
    missing = work / "absent.exe"

    def fail_start(command, **kwargs):
        assert command[0] == missing and api._claim(kernel, slot) is None
        raise FileNotFoundError

    def shared(path):
        assert Path(path) == scripts / "backend.py"
        return vars(api)

    def open_sdk():
        with sdk.Service(missing, work, work, work, env={}, allowed=set()):
            raise AssertionError("SDK started without executable")

    task = web.Analysis(missing, work, work)
    with (chdir(work), patch.object(sdk.runpy, "run_path", shared),
          patch.object(dotnet, "rebuild_skill", lambda name: api),
          patch.object(subprocess, "Popen", side_effect=fail_start) as start):
        for run in (open_sdk, lambda: dotnet.capture_rea([missing], work, {}),
                    lambda: task.cli("trace_web_module_imports"), lambda: task.domain("", b"")):
            start.reset_mock()
            try:
                run()
            except FileNotFoundError:
                start.assert_called_once()
            else:
                raise AssertionError("Startup failure was suppressed")
            free = api._claim(kernel, slot)
            assert free
            api._release(kernel, free)


def verify(scripts, work):
    api = load(scripts / "backend.py")
    limits(api)
    contention(api, work)
    launch_failures(api, scripts, work)
    print("REA Windows capacity, contention, deadline, pressure, process-tree cleanup and launch failures verified")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as temp:
        verify(args.app.resolve(strict=True).parent / "AgentSkills/dotnet-engineering/scripts", Path(temp))
