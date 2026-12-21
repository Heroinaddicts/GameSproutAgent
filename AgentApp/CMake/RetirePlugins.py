"""Remove named retired first-party binaries only from a default CMake build."""
import argparse
import filecmp
import os
from pathlib import Path
import stat

RETIRED = {
    "Module": ("AgentRunModule", "AgentTaskModule", "ApprovalModule", "ChangeSetModule",
               "CollaborationModule", "ContextBudgetModule", "ProjectExecutionModule"),
    "View": ("AgentInspectorUI", "ApprovalUI", "CollaborationUI", "HierarchyUI", "ProjectUI"),
}


def checked(path, directory):
    try:
        attrs = path.lstat()
    except FileNotFoundError:
        return False
    if (stat.S_ISLNK(attrs.st_mode)
            or (os.name == "nt" and attrs.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT)
            or not (stat.S_ISDIR(attrs.st_mode) if directory else
                    stat.S_ISREG(attrs.st_mode) and attrs.st_nlink == 1)
            or path.resolve(strict=True) != path):
        raise SystemExit(f"Unsafe AgentApp build product: {path}")
    return True


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("build", type=Path)
    parser.add_argument("config")
    parser.add_argument("output", type=Path)
    parser.add_argument("--qt-core", type=Path)
    args = parser.parse_args()
    output = args.output
    if (not args.build.is_absolute() or args.build.parent == args.build
            or Path(args.config).name != args.config or ".." in output.parts
            or output != args.build / "bin" / args.config):
        raise SystemExit(f"Unexpected AgentApp build output: {output}")
    if not all(checked(folder, True) for folder in reversed(output.parents)) or not checked(output, True):
        return

    pending = []
    logic = output / "Logic"
    if checked(logic, True):
        for kind, names in RETIRED.items():
            folder = logic / kind
            if checked(folder, True):
                for name in names:
                    for ext in (".dll", ".dylib", ".so"):
                        path = folder / (name + ext)
                        if checked(path, False):
                            pending.append(path)
    host = output / "GameSproutCommandHost"
    if os.name == "nt" and checked(host, True):
        shim = host / "powershell.exe"
        if checked(shim, False):
            data = shim.read_bytes()
            if data.startswith(b"MZ") and "AgentAppCommandHost".encode("utf-16le") in data:
                pending.append(shim)
        core = host / "Qt6Core.dll"
        if (checked(core, False) and args.qt_core and args.qt_core.name == core.name
                and filecmp.cmp(core, args.qt_core, shallow=False)):
            pending.append(core)
    for path in pending:
        path.unlink()


if __name__ == "__main__":
    main()
