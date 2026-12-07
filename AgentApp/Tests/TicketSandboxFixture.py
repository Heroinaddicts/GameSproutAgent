"""Run independent checks of delivered source with the same isolation backend as work orders."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys


def native_path(path):
    """Plain absolute path for Qt, Git and WSL's wslpath."""
    path = Path(path)
    if os.name != "nt":
        return path.absolute()
    value = str(path.absolute())
    prefix = "\\\\?\\"
    if value.startswith(prefix + "UNC\\"):
        return Path("\\\\" + value[len(prefix + "UNC\\"):])
    return Path(value.removeprefix(prefix))


def filesystem_path(path):
    """Preserve the complete Windows path even on machines with MAX_PATH enabled."""
    path = native_path(path)
    if os.name != "nt":
        return path
    value = str(path)
    if value.startswith("\\\\"):
        return Path("\\\\?\\UNC\\" + value[2:])
    return Path("\\\\?\\" + value)


def verification_workspace(profile, project):
    key = hashlib.sha256(project.encode()).hexdigest()
    ticket = profile / "workspaces" / key / "tickets" / "1"
    workspace = ticket / "workspace"
    workspace.mkdir(parents=True, exist_ok=False)
    identity = {"version": 1, "projectId": project, "actorId": "independent-verification",
                "number": 1, "writableDirectories": ["."]}
    (ticket / "identity.json").write_text(json.dumps(identity), encoding="utf-8")
    return workspace


def guest_command(workspace, command, timeout=180):
    script = Path(__file__).resolve().parents[1] / "Modules/ToolRunModule/isolated_exec.py"
    python = ["/usr/bin/python3", "-I"]
    if os.name == "nt":
        wsl = Path(os.environ["SystemRoot"]) / "System32/wsl.exe"
        prefix = [str(wsl), "--cd", "/", "--exec"]

        def guest_path(path):
            return subprocess.run([*prefix, "/usr/bin/wslpath", "-a", "-u", str(native_path(path))],
                                  check=True, capture_output=True).stdout.decode().strip()
        python = [*prefix, *python, guest_path(script), "--workspace", guest_path(workspace)]
    elif sys.platform.startswith("linux"):
        python.extend([str(script), "--workspace", str(workspace.resolve())])
    else:
        raise RuntimeError("An isolated Linux execution backend is required")
    return subprocess.run([*python, "--writable", ".", "--cwd", ".", "--ticket", "1", "--timeout", str(timeout),
                           "--", "/bin/sh", "-c", command],
                          capture_output=True, timeout=timeout+60)
