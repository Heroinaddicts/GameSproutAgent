"""Prepare a private Microsoft SDK and ILDasm. No installer, registry or NuGet restore."""

import os
from pathlib import Path
import re
import runpy
import shutil
import stat
import tempfile
import zipfile


HERE = Path(__file__).absolute().parent
DEPLOY = runpy.run_path(str(HERE / "deploy.py"))
TREE_DIGEST = runpy.run_path(str(HERE.parent / "Skills/dotnet-engineering/scripts/host_tools.py"))["tree_digest"]

# SHA-256 of the original Microsoft release ZIP and NuGet package bytes.
# The last column pins the complete extracted files using host_tools.tree_digest.
SDK = "10.0.405"
ILDASM = "10.0.16"
WINDOWS = {
    "arm64": (
        "bd6299210afa1a9147ae8c06b4f26e0abde0b86f9dda5810aecab24a7f6ac990",
        "7328338231cf1a252e301d9a0610a9998ad87d7917b891690a00ec88724386b6",
        "c6b667282bc766f23bf40c43df1450f2299dbdbb63047ea753ce5f272aaa4669",
        "782c59f3adf253d278037577ccf8f4f7f38874b9702aab771da3a6b742fdeb63",
    ),
    "x64": (
        "d88229e853e254122027af63a802d62bbc70e3e83779b1a7adfebb00def9c794",
        "af5794f57849d9355bd58967995749fec31b6de0e235ff2ccff8b47fbd5bf6f1",
        "8ce8729f8acad25ec331e810a31fd54761cc76d9c073bcd65bc2cbe4eb4e9eee",
        "f5b3d1c4578829d69934d1c760dddc819b0d455b51a51004d43f9604719d37c3",
    ),
}
# Versions required by sdk/10.0.405/Microsoft.NETCoreSdk.BundledVersions.props.
NET8 = "8.0.34"
REFERENCE_PACKS = (
    ("Microsoft.NETCore.App.Ref", NET8, "accb7df24a176a7f0489ecaaa000bd8c70d535401d6d1af226212792875ec74a"),
    ("Microsoft.AspNetCore.App.Ref", NET8, "2deadd234f1a00ed1aaa16c50a10b96484d86f524b1c150015ff1b86b310f965"),
    ("Microsoft.WindowsDesktop.App.Ref", NET8, "5989566e437b7f1b1d9bb3c3ff4118a6b7306de6e58edff6d342afa9bfe032c0"),
    ("NETStandard.Library.Ref", "2.1.0", "46ea2fcbd10a817685b85af7ce0c397d12944bdc81209e272de1e05efd33c78a"),
)


def _inputs(arch):
    sdk, ildasm, host, _ = WINDOWS[arch]
    name = f"dotnet-sdk-{SDK}-win-{arch}.zip"
    yield name, f"https://builds.dotnet.microsoft.com/dotnet/Sdk/{SDK}/{name}", sdk, "dotnet"
    tool = f"runtime.win-{arch}.Microsoft.NETCore.ILDAsm"
    for package, version, sha in (*REFERENCE_PACKS, (f"Microsoft.NETCore.App.Host.win-{arch}", NET8, host),
                                  (tool, ILDASM, ildasm)):
        name = f"{package.lower()}.{version}.nupkg"
        url = f"https://api.nuget.org/v3-flatcontainer/{package.lower()}/{version}/{name}"
        yield name, url, sha, "ildasm" if package == tool else f"dotnet/packs/{package}/{version}"


def _directory(path, create=False):
    if (not path.is_absolute() or len(path.drive) != 2
            or any(part.endswith((" ", ".")) or ":" in part for part in path.parts[1:])):
        raise ValueError(f"Expected an absolute local directory: {path}")
    if create:
        DEPLOY["prepare_directory"](path)
    else:
        for folder in (*reversed(path.parents), path):
            if not os.path.lexists(folder):
                return False
            DEPLOY["direct"](folder, directory=True)
    return True


def _archives(cache, arch, fetch, stage):
    # Preserve entire packages, including the original license, notices and nuspec.
    # The SDK initializes this empty workload metadata folder on first build.
    # Create it up front. No workload or metadata files are part of this lock.
    directories = {"dotnet/metadata"}
    if stage is not None:
        (stage / "dotnet/metadata").mkdir(parents=True)
    for name, url, sha, prefix in _inputs(arch):
        path = cache / name
        if not os.path.lexists(path):
            if not fetch:
                raise ValueError(f"Missing .NET package: {path}. Supply the pinned file or run Prepare -Fetch")
            DEPLOY["fetch"](path, url, sha)
        with DEPLOY["checked_archive"](path, sha) as data, zipfile.ZipFile(data) as archive:
            for member in archive.infolist():
                if (member.is_dir() or stat.S_ISLNK(member.external_attr >> 16)
                        or member.external_attr & stat.FILE_ATTRIBUTE_REPARSE_POINT
                        or any(not re.fullmatch(r"[a-zA-Z0-9_.+\[\]-]+", part) or part.endswith(".")
                               for part in member.filename.split("/"))):
                    raise ValueError(f"Invalid .NET archive member: {name}")
                relative = Path(prefix) / member.filename
                directories.update(parent.as_posix() for parent in relative.parents)
                if stage is not None:
                    target = stage / relative
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with archive.open(member) as stream, target.open("xb") as output:
                        shutil.copyfileobj(stream, output, 1024 * 1024)
    return directories


def _verify(root, arch, directories):
    # The shared digest covers file names and contents. Also reject hard links,
    # directory redirection and extra empty folders before accepting the tree.
    pending = [root]
    while pending:
        for path in pending.pop().iterdir():
            info = path.lstat()
            if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                raise ValueError(f"Redirected .NET entry: {path}")
            if stat.S_ISDIR(info.st_mode) and path.relative_to(root).as_posix() in directories:
                pending.append(path)
            elif not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                raise ValueError(f"Unexpected .NET entry: {path}")
    if TREE_DIGEST(root) != WINDOWS[arch][3]:
        raise ValueError(f"Unexpected .NET installation contents: {root}")


def prepare_dotnet(packages: Path, arch: str, fetch: bool, prepare: bool, *, root: Path) -> tuple[Path, Path] | None:
    """Check never writes. Only Prepare may publish a new, fully validated installation."""
    if arch not in WINDOWS or (fetch and not prepare):
        raise ValueError("Expected arm64 or x64 and explicit Prepare for .NET downloads")
    cache = packages / "net"
    if root == cache or root in cache.parents or cache in root.parents:
        raise ValueError("Keep .NET package cache and installation separate")
    try:
        installed = _directory(root)
        _directory(cache, create=fetch)
        if installed or not prepare:
            directories = _archives(cache, arch, fetch, None)
            if not installed:
                return None
            _verify(root, arch, directories)
        else:
            _directory(root.parent, create=True)
            with tempfile.TemporaryDirectory(dir=root.parent) as scratch:
                stage = Path(scratch) / root.name
                stage.mkdir()
                directories = _archives(cache, arch, fetch, stage)
                _verify(stage, arch, directories)
                stage.rename(root)
        return root / "dotnet", root / f"ildasm/runtimes/win-{arch}/native/ildasm.exe"
    except (OSError, zipfile.BadZipFile) as exc:
        raise ValueError(f"Cannot prepare .NET for {arch}: {exc}") from exc
