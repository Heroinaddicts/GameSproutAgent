"""Launch the real desktop plugins with a private profile and an offline stdio peer."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


MODULES = ("CodexAdapterModule", "ProjectModule", "SessionModule", "ToolRunModule")


def test_host(path):
    host = Path(path).resolve(strict=True)
    if host.stem != "AgentAppTestHost" or not host.is_file():
        raise ValueError("Offscreen tests require AgentAppTestHost")
    app = host.with_name("AgentApp" + host.suffix)
    if app.exists() and host.samefile(app):
        raise ValueError("The production launcher cannot be used as a test host")
    return host


def arguments():
    parser = argparse.ArgumentParser()
    for name in ("agent", "driver", "peer", "scratch"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--exe", type=Path)
    parser.add_argument("--mapped-root", type=Path)
    args = parser.parse_args()
    args.agent = test_host(args.agent)
    args.scratch.mkdir(parents=True, exist_ok=True)
    return args


def run(args, root, server=None, *, env=None, timeout=45):
    """Run a single isolated launch. A second call with the same root tests cold startup."""
    root = Path(root).resolve(strict=True)
    agent = args.agent
    driver = Path(args.driver).resolve(strict=True)
    peer = Path(args.peer).resolve(strict=True)
    if peer.stem != "AgentExecutionProtocolHost":
        raise ValueError("Offscreen tests require the test protocol peer")
    profile = root / "profile"
    profile.mkdir(exist_ok=True)
    home = root / "home"
    home.mkdir(exist_ok=True)
    child = {k: v for k, v in os.environ.items() if k.upper() in {
        "SYSTEMROOT", "WINDIR", "SYSTEMDRIVE", "COMSPEC", "PATHEXT", "PROCESSOR_ARCHITECTURE",
        "PROGRAMFILES", "PROGRAMFILES(X86)", "PROGRAMW6432", "NUMBER_OF_PROCESSORS", "OS", "LANG"}}
    for key in ("HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "XDG_CONFIG_HOME",
                "XDG_DATA_HOME", "XDG_CACHE_HOME", "TMP", "TEMP", "TMPDIR"):
        child[key] = str(home)
    child.update({key: str(value) for key, value in (env or {}).items()})
    child.update(QT_QPA_PLATFORM="offscreen", QT_FORCE_STDERR_LOGGING="1",
                 AGENTAPP_DATA_DIR=str(profile), AGENT_FIXTURE_ROOT=str(root),
                 GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
                 HTTP_PROXY="http://127.0.0.1:9", HTTPS_PROXY="http://127.0.0.1:9", NO_PROXY="127.0.0.1")
    if server is None:
        for key in ("AGENTAPP_CODEX_EXE", "AGENT_PROTOCOL_SCRIPT", "AGENT_PROTOCOL_PYTHON"):
            child.pop(key, None)
        exe = agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
        if not args.exe or not exe.samefile(args.exe):
            raise ValueError("The real-client test must use the packaged app-server")
    else:
        child.update(AGENTAPP_CODEX_EXE=str(peer), AGENT_PROTOCOL_ROOT=str(root),
                     AGENT_PROTOCOL_PYTHON=sys.executable,
                     AGENT_PROTOCOL_SCRIPT=str(Path(server).resolve(strict=True)))
    with tempfile.TemporaryDirectory(dir=root, prefix="plugins-") as staging:
        for kind, names in (("Module", MODULES), ("View", ("SessionUI",))):
            target = Path(staging) / "Logic" / kind
            target.mkdir(parents=True)
            for name in names:
                source = agent.parent / "Logic" / kind / (name + driver.suffix)
                shutil.copy2(source, target)
        shutil.copy2(driver, Path(staging) / "Logic" / "View")
        result = subprocess.run([agent, "--plugin-dir=" + staging], cwd=root, env=child, timeout=timeout,
                                stdin=subprocess.DEVNULL, capture_output=True)
        if result.returncode:
            for stream in (result.stdout, result.stderr):
                sys.stderr.buffer.write(stream[-4096:])
            raise AssertionError(f"{driver.name} host exit {result.returncode}")
        return result
