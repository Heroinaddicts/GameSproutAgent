"""Install or check a pinned Windows REA runtime. Offline unless explicitly fetching."""
import argparse
import base64
from contextlib import ExitStack
import hashlib
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import urllib.parse
import urllib.request


HERE = Path(__file__).absolute()
SCRIPT = HERE.parents[1] / "Skills/dotnet-engineering/scripts/backend.py"
spec = importlib.util.spec_from_file_location("backend", SCRIPT)
backend = importlib.util.module_from_spec(spec)
spec.loader.exec_module(backend)
PINS = backend.PINS
ROOT = HERE.parents[3] / PINS["RuntimePath"]
check_node, check_package = backend.check_node, backend.check_package


def node_url(arch):
    return f"https://nodejs.org/dist/v{PINS['WindowsNodeVersion']}/win-{arch}/{PINS['WindowsNode']}"


def packages(arch):
    archive = f"rea-agents-{PINS['Version']}.tgz"
    return (
        (PINS["WindowsNode"], None, node_url(arch), backend.NODE_SHA256[arch]),
        (PINS["PackagePath"], "package", f"https://registry.npmjs.org/rea-agents/-/{archive}",
         base64.b64decode(PINS["ArchiveSha512"], validate=True).hex()),
    )


class OfficialRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        url = urllib.parse.urlsplit(newurl)
        if (url.scheme != "https" or url.netloc != "release-assets.githubusercontent.com"
                or urllib.parse.urlsplit(req.full_url).netloc != "github.com"):
            raise ValueError("Unexpected package redirect")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def check_digest(source, expected):
    algorithm = {64: "sha256", 128: "sha512"}[len(expected)]
    if hashlib.file_digest(source, algorithm).hexdigest() != expected:
        raise ValueError(f"Official package {algorithm} mismatch: {source.name}")
    source.seek(0)


def fetch(url, path, expected):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), OfficialRedirect())
    with tempfile.TemporaryDirectory(dir=path.parent) as scratch:
        candidate = Path(scratch) / path.name
        with opener.open(url, timeout=90) as response, candidate.open("xb") as target:
            shutil.copyfileobj(response, target)
        with backend.checked_file(candidate) as source:
            check_digest(source, expected)
        candidate.rename(path)


def archive_parts(name, prefix):
    parts = name.split("/")
    if parts[0] != prefix:
        raise ValueError(f"Unexpected archive root: {name}")
    for part in parts:
        if (not part or part.endswith((" ", ".")) or re.search(r'[<>:"\\|?*\x00-\x1f]', part)
                or re.fullmatch(r"CON|PRN|AUX|NUL|(?:COM|LPT)[1-9¹²³]", part.split(".")[0].rstrip(), re.I)):
            raise ValueError(f"Unsafe archive path: {name}")
    return parts[1:]


def extract(source, prefix, destination):
    # No npm, shell, lifecycle scripts or path rewriting. Only ordinary entries.
    with tarfile.open(fileobj=source, mode="r|gz") as archive:
        for entry in archive:
            path = destination.joinpath(*archive_parts(entry.name, prefix))
            if entry.isdir():
                path.mkdir(parents=True, exist_ok=True)
            elif entry.isfile() and path != destination:
                path.parent.mkdir(parents=True, exist_ok=True)
                with archive.extractfile(entry) as data, path.open("xb") as output:
                    shutil.copyfileobj(data, output)
            else:
                raise ValueError(f"Unexpected npm entry: {entry.name}")


def prepare(folder, *, create):
    try:
        backend.check_directory(folder)
    except FileNotFoundError:
        if not create:
            raise
        prepare(folder.parent, create=True)
        folder.mkdir()
        backend.check_directory(folder)


def copy_verified(source, destination, entries):
    # Reopen each regular file and verify the complete candidate before publishing.
    def copy(path, target):
        if path.is_dir():
            backend.check_directory(path)
            target.mkdir(parents=True)
            for item in path.iterdir():
                copy(item, target / item.name)
        else:
            with backend.checked_file(path) as stream, target.open("xb") as output:
                shutil.copyfileobj(stream, output)

    for name, *_ in entries:
        copy(source / name, destination / name)


def verified_cli(root, arch):
    node, package = backend.verify_runtime(root, arch)
    # A Windows executable can load adjacent DLLs before Node enforces its
    # permission model. Unrelated files outside the package are not inputs.
    sidecars = {node.name.casefold() + suffix for suffix in (".local", ".manifest")}
    for item in root.iterdir():
        name = item.name.rstrip(" .").casefold()
        if name.endswith(".dll") or name in sidecars:
            raise ValueError(f"Unverified Windows loader input beside {node}")
    return node, package


def verify_installation(root, arch):
    """Exercise only the verified local REA CLI, before a client watches this tree."""
    import ctypes

    node, package = verified_cli(root, arch)
    system = ctypes.create_unicode_buffer(32768)
    if not 0 < ctypes.windll.kernel32.GetWindowsDirectoryW(system, len(system)) < len(system):
        raise OSError("Cannot locate the Windows directory for the REA version check")
    env = {"SystemRoot": system.value}
    flags = ["--permission", f"--allow-fs-read={package}", "--no-addons", "--no-global-search-paths",
             "--disallow-code-generation-from-strings", "--max-old-space-size=192"]
    # Windows can signal an attribute change on the first launch of a new PE.
    # Keep it inside the installation transaction and recheck the entire tree.
    try:
        version = subprocess.check_output(
            [node, *flags, package / PINS["Script"], "--version"], cwd=package, env=env,
            stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW)
    except subprocess.SubprocessError as exc:
        raise ValueError(f"REA CLI version check failed: {exc}") from exc
    if version.strip() != PINS["Version"].encode("ascii"):
        raise ValueError(f"Expected REA CLI version {PINS['Version']}")
    verified_cli(root, arch)
    return node, package, flags, env


def run(root, entries, unpack, verify, description, *, verify_target=None, verify_published=None):
    parser = argparse.ArgumentParser(description=description, allow_abbrev=False)
    parser.add_argument("--arch", required=True, choices=("arm64", "x64"))
    parser.add_argument("--root", type=Path, default=root)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--packages", type=Path)
    source.add_argument("--from-runtime", type=Path)
    parser.add_argument("--fetch", action="store_true", help="fetch missing official packages only")
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--check-packages", action="store_true")
    action.add_argument("--install", action="store_true")
    action.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("Windows is required")
    if args.fetch and (args.verify or not args.packages):
        parser.error("--fetch requires --packages and cannot be used with --verify")
    if not args.verify and not (args.packages or args.from_runtime):
        parser.error("supply --packages or --from-runtime")
    root = args.root
    if not root.is_absolute() or not root.name:
        parser.error("--root must be an absolute installation directory")
    files = entries(args.arch)
    verify_target = verify_target or verify
    with ExitStack() as stack:
        sources = []
        if args.packages:
            if args.packages.is_relative_to(root) or root.is_relative_to(args.packages):
                parser.error("keep the package cache separate from the installation")
            prepare(args.packages, create=args.fetch)
            for name, prefix, url, digest in files:
                path = args.packages / url.rsplit("/", 1)[1]
                if args.fetch and not os.path.lexists(path):
                    fetch(url, path, digest)
                handle = stack.enter_context(backend.checked_file(path))
                check_digest(handle, digest)
                sources.append((name, prefix, handle))
        if args.from_runtime:
            if root != args.from_runtime and (root.is_relative_to(args.from_runtime)
                                             or args.from_runtime.is_relative_to(root)):
                parser.error("source and destination cannot be nested")
            verify(args.from_runtime, args.arch)
        if args.install and not os.path.lexists(root):
            prepare(root.parent, create=True)
            with tempfile.TemporaryDirectory(prefix=".rea-", dir=root.parent) as work:
                candidate = Path(work) / root.name
                candidate.mkdir()
                if args.from_runtime:
                    copy_verified(args.from_runtime, candidate, files)
                for name, prefix, handle in sources:
                    if prefix:
                        unpack(handle, prefix, candidate / name)
                    else:
                        with (candidate / name).open("xb") as output:
                            shutil.copyfileobj(handle, output)
                stack.close()
                verify_target(candidate, args.arch)
                candidate.rename(root)  # Windows rename cannot overwrite an existing entry.
                if verify_published:
                    # NTFS can deliver deferred directory last-write notifications
                    # on first traversal after publishing a newly populated tree.
                    # Authenticate the final namespace before handing it to the
                    # client's strict change watch. Never relaunch the CLI here.
                    verify_published(root, args.arch)
        elif args.install or args.verify:
            verify_target(root, args.arch)
    target = root if args.install or args.verify else args.from_runtime or args.packages
    print(f"Verified ({args.arch}) {target}")


if __name__ == "__main__":
    try:
        run(ROOT, packages, extract, backend.verify_runtime, __doc__,
            verify_target=verify_installation, verify_published=verified_cli)
    except (OSError, ValueError, tarfile.TarError) as exc:
        raise SystemExit(f"Windows REA: {exc}") from exc
