"""Run a project fixture under an explicitly selected Windows mapped directory."""
import ctypes
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import uuid


def checked_path(value, drive_type):
    path = Path(value)
    if (os.name != "nt" or not path.is_absolute() or len(path.drive) != 2 or ".." in path.parts
            or ctypes.windll.kernel32.GetDriveTypeW(path.anchor) != drive_type):
        raise ValueError("Expected a mapped parent and a separate local scratch directory")
    for entry in (*reversed(path.parents), path):
        try:
            info = entry.lstat()
        except FileNotFoundError:
            if drive_type == 3:  # Local scratch is created by CMake.
                break
            raise
        if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT or not stat.S_ISDIR(info.st_mode):
            raise ValueError("Fixture directories must not contain links or reparse points")
    return Path(path.anchor.upper(), *path.parts[1:])


def run(parent, scratch, cmake, script, agent, driver):
    parent = checked_path(parent, 4)  # DRIVE_REMOTE
    scratch = checked_path(scratch, 3)  # DRIVE_FIXED
    if Path(agent).stem != "AgentAppTestHost":
        raise ValueError("The mapped project fixture requires AgentAppTestHost")
    # Create exactly one new child. Never adopt an existing path, even after a failed run.
    work = parent / ("AgentApp-Qt-" + uuid.uuid4().hex)
    work.mkdir()
    identity = work.stat()
    physical = work.resolve(strict=True)
    try:
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen")
        for key in ("AGENT_ASSIGN_LIVE", "AGENTAPP_TEST_MAPPED_OUTPUT", "AGENT_TEST_RELAY_HOOK"):
            env.pop(key, None)
        subprocess.run([cmake, f"-Dagent={agent}", f"-Ddriver={driver}", f"-Dscratch={scratch.as_posix()}",
                        f"-Dmapped_workspace={work.as_posix()}", "-P", script], env=env, check=True)
    finally:
        checked_path(str(work), 4)
        if work.resolve(strict=True) != physical or not os.path.samestat(identity, work.stat()):
            raise RuntimeError("Mapped directory changed during the test. Cleanup refused.")
        shutil.rmtree(work)


if __name__ == "__main__":
    run(*sys.argv[1:])
