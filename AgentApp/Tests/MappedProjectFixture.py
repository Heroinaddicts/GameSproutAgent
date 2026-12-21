"""Check an explicitly selected Windows volume and each directory component."""
import ctypes
import os
from pathlib import Path
import stat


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
