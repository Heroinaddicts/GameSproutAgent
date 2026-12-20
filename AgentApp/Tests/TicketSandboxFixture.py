"""Run independent checks of delivered source with the same isolation backend as work orders."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import shutil
import uuid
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


def verification_workspace(profile, project, project_root):
    key = hashlib.sha256(project.encode()).hexdigest()
    ticket = profile / "workspaces" / key / "tickets" / "1"
    ticket.mkdir(parents=True,exist_ok=False)
    workspace = profile / ".agentapp-scratch" / uuid.uuid4().hex / "workspace"
    workspace.mkdir(parents=True,exist_ok=False)
    source = Path(__file__).resolve().parents[1] / "Modules"
    for resource in (source/"ToolRunModule/isolated_exec.py",source/"Shared/DocumentLimits.def"):
        shutil.copyfile(resource,workspace.parent/resource.name)
    identity = {"version":1, "projectId":project, "actorId":"independent-verification", "number":1,
                "projectRoot":native_path(project_root.resolve()).as_posix(),"workspaceId":str(uuid.uuid4()),
                "writableDirectories":["."]}
    (ticket/"identity.json").write_text(json.dumps(identity),encoding="utf-8")
    return workspace


def guest_command(workspace, command, host, timeout=180):
    script = workspace.parent / "isolated_exec.py"
    ticket, = (workspace.parents[2]/"workspaces").glob("*/tickets/1")
    python = ["/usr/bin/python3","-I","-B"]
    if os.name=="nt":
        wsl = Path(os.environ["SystemRoot"]) / "System32/wsl.exe"
        prefix = [str(wsl), "--cd", "/", "--exec"]

        def guest_path(path):
            return subprocess.run([*prefix, "/usr/bin/wslpath", "-a", "-u", str(native_path(path))],
                                  check=True,capture_output=True).stdout.decode().strip()
        python = [*prefix,*python]
    else:
        def guest_path(path):
            return str(path.resolve())
    args = ["--workspace",guest_path(workspace),"--live-view",guest_path(ticket),"--writable",".","--cwd",".",
            "--ticket","1","--timeout",str(timeout),"--","/bin/sh","-c",command]
    if sys.platform=="darwin":
        from MacIsolationFixture import guest
        with guest(host,workspace.parent,args) as child:
            # Retain the ownership pipe while the command is active.
            code = child.wait(timeout=timeout+60)
            return subprocess.CompletedProcess(args,code,child.stdout.read(),child.stderr.read())
    if os.name!="nt" and not sys.platform.startswith("linux"):
        raise RuntimeError("An isolated execution backend is required")
    return subprocess.run([*python,guest_path(script),*args],capture_output=True,timeout=timeout+60)
