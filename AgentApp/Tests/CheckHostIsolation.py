"""Inspect the two built launchers and reject a plugin override before loading any module."""
import mmap
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


INJECTIONS = {"AGENTAPP_DATA_DIR", "AGENTAPP_CODEX_EXE", "AGENTAPP_PYTHON", "AGENTAPP_REA_ROOT",
              "AGENT_TEST_RELAY_HOOK", "AGENTAPP_STARTUP_TRACE", "AGENTAPP_UI_TIMING", "AGENTAPP_TOOL_TRACE"}


def markers(path):
    with path.open("rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as binary:
        return {key for key in INJECTIONS if any(binary.find(key.encode(codec)) >= 0
                                                for codec in ("ascii", "utf-16-le"))}


def check(app, host):
    assert app.parent == host.parent and not app.samefile(host)
    assert markers(host) == INJECTIONS, "Missing test-only bootstrap"
    assert not markers(app), "Test bootstrap linked into the production application"
    # Copy only the launcher. Even a regression that silently ignores --plugin-dir
    # cannot start the project plugins or open a real profile.
    with tempfile.TemporaryDirectory(prefix="launcher-isolation-") as folder:
        root = Path(folder)
        launcher = shutil.copy2(app, root / app.name)
        denied = root / "test plugins"
        denied.mkdir()
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", HOME=folder, USERPROFILE=folder,
                   APPDATA=folder, LOCALAPPDATA=folder, XDG_DATA_HOME=folder, XDG_CONFIG_HOME=folder)
        env.update({name: str(root / "unused") for name in INJECTIONS})
        for variable in ("PATH", "QT_PLUGIN_PATH", "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH"):
            env[variable] = os.pathsep.join(filter(None, [str(app.parent), env.get(variable)]))
        result = subprocess.run([launcher, "--smoke-test", f"--plugin-dir={denied}"], cwd=root,
                                capture_output=True, env=env, timeout=10)
        assert result.returncode == 1 and b"--plugin-dir" in result.stderr and b"AgentAppTestHost" in result.stderr, (
            result.returncode, result.stderr[-500:])
        assert not (root / "unused").exists()
    print("Verified separate test bootstrap and production refusal of an alternate plugin root")


if __name__ == "__main__":
    check(*(Path(arg).resolve(strict=True) for arg in sys.argv[1:]))
