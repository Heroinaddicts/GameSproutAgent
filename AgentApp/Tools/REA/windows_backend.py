"""Create or verify the separate, pinned Windows backend. Offline unless --fetch is given."""
import argparse
from contextlib import ExitStack
import hashlib
import importlib.util
import os
from pathlib import Path
import re
import shutil
import stat
import tempfile
import urllib.parse
import urllib.request
import zipfile


HERE = Path(__file__).absolute()
ROOT = HERE.parents[3] / "runtime/rea-windows"
SCRIPT = HERE.parents[1] / "Skills/dotnet-engineering/scripts/backend.py"
spec = importlib.util.spec_from_file_location("backend", SCRIPT)
backend = importlib.util.module_from_spec(spec)
spec.loader.exec_module(backend)

# Destination, archive prefix, pinned upstream URL, SHA-256 of the complete download.
PACKAGES = (
    ("node.exe", None, "https://nodejs.org/dist/v24.22.3/win-x64/node.exe",
     "86fc4785327db5f5c7558dc6156c543b433c313e813a222e088086222ab4afa6"),
    ("jdk", "jdk-25.0.5.1+2",
     "https://github.com/adoptium/temurin25-binaries/releases/download/"
     "jdk-25.0.5.1%2B2/OpenJDK25U-jdk_x64_windows_hotspot_25.0.5.1_2.zip",
     "849d380ab0a64d9098e7d3a2de28beb73841c3b255c8284f019ccd8748c5eb5b"),
    ("ghidra", "ghidra_12.2_PUBLIC",
     "https://github.com/NationalSecurityAgency/ghidra/releases/download/"
     "Ghidra_12.2_build/ghidra_12.2_PUBLIC_20261016.zip",
     "2c2cd776db3c1f6a097ba418922378ac3649cadd5e844a6f5f088ae628a7be67"),
)


class OfficialRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        url = urllib.parse.urlsplit(newurl)
        if (url.scheme != "https" or url.netloc != "release-assets.githubusercontent.com"
                or urllib.parse.urlsplit(req.full_url).netloc != "github.com"):
            raise ValueError("Unexpected package redirect")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def check_digest(source, expected):
    if hashlib.file_digest(source, "sha256").hexdigest() != expected:
        raise ValueError(f"Package SHA-256 mismatch: {source.name}")
    source.seek(0)


def fetch(url, path, expected):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), OfficialRedirect())
    with tempfile.TemporaryDirectory(dir=path.parent) as scratch:
        candidate = Path(scratch) / path.name
        with opener.open(url, timeout=90) as response, candidate.open("xb") as target:
            shutil.copyfileobj(response, target)
        with backend.checked_file(candidate) as source:
            check_digest(source, expected)
        candidate.rename(path)  # Windows rename never overwrites an existing destination.


def extract(source, prefix, destination):
    # Both distributions have a single explicit root and explicit directory entries.
    # Do not let the ZIP implementation sanitize or silently rename unsafe members.
    with zipfile.ZipFile(source) as archive:
        members = {}
        for entry in archive.infolist():
            name = entry.orig_filename.removesuffix("/")
            parts = name.split("/")
            kind = stat.S_IFDIR if entry.is_dir() else stat.S_IFREG
            if (entry.orig_filename != entry.filename or parts[0] != prefix
                    or stat.S_IFMT(entry.external_attr >> 16) != kind
                    or entry.external_attr & stat.FILE_ATTRIBUTE_REPARSE_POINT
                    or name.casefold() in members):
                raise ValueError(f"Invalid or duplicate archive entry: {name}")
            for part in parts:
                if (not part or part.endswith((" ", ".")) or re.search(r'[<>:"\\|?*\x00-\x1f]', part)
                        or re.fullmatch(r"CON|PRN|AUX|NUL|(?:COM|LPT)[1-9¹²³]", part.split(".")[0].rstrip(), re.I)):
                    raise ValueError(f"Unsafe archive path: {name}")
            members[name.casefold()] = (parts, entry)
        for parts, entry in sorted(members.values()):
            path = destination.joinpath(*parts[1:])
            if entry.is_dir():
                path.mkdir()
            else:
                with archive.open(entry) as data, path.open("xb") as output:
                    shutil.copyfileobj(data, output)


def prepare(folder, *, create):
    try:
        backend.check_directory(folder)
    except FileNotFoundError:
        if not create:
            raise
        folder.mkdir()  # Only create the leaf after checking its ancestors.
        backend.check_directory(folder)


def install(packages, root, *, download=False, publish=True):
    if packages.is_relative_to(root.parent):
        raise ValueError("Keep the package cache outside the runtime directory")
    if publish:
        prepare(root.parent, create=True)
        if os.path.lexists(root):
            raise ValueError(f"Refusing to replace existing installation: {root}")
    prepare(packages, create=download)
    with ExitStack() as stack:
        sources = []
        for name, prefix, url, digest in PACKAGES:
            path = packages / url.rsplit("/", 1)[1]
            if download and not os.path.lexists(path):
                fetch(url, path, digest)
            source = stack.enter_context(backend.checked_file(path))
            check_digest(source, digest)
            sources.append((name, prefix, source))
        if not publish:
            return
        with tempfile.TemporaryDirectory(prefix=".rea-windows-", dir=root.parent) as scratch:
            candidate = Path(scratch) / root.name
            candidate.mkdir()
            for name, prefix, source in sources:
                if prefix:
                    extract(source, prefix, candidate / name)
                else:
                    with (candidate / name).open("xb") as output:
                        shutil.copyfileobj(source, output)
            stack.close()  # Recheck all source identities before publishing.
            backend.verify(candidate)
            candidate.rename(root)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--packages", type=Path, help="absolute local package cache directory")
    parser.add_argument("--fetch", action="store_true", help="fetch missing official packages only")
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--install", action="store_true", help="create a new installation only")
    action.add_argument("--verify", action="store_true", help="verify the installed tree offline")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("Windows is required")
    if args.verify and args.fetch:
        parser.error("--verify is offline")
    if not (args.verify or args.install or args.fetch):
        parser.error("choose --install, --verify or --fetch")
    if not args.verify and not args.packages:
        parser.error("--packages is required to install or fetch")
    if args.packages:
        install(args.packages, ROOT, download=args.fetch, publish=args.install)
    if args.verify:
        backend.verify(ROOT)
    if args.verify or args.install:
        print(f"Verified {ROOT} SHA-256 {backend.TREE_SHA256}")
    else:
        print(f"Verified official packages in {args.packages}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        raise SystemExit(f"Windows backend: {exc}") from exc
