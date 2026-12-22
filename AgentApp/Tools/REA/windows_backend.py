"""Create or verify the separate, pinned Windows backend. Offline unless --fetch is given."""
import importlib.util
from pathlib import Path
import shutil
import stat
import zipfile


HERE = Path(__file__).absolute()
spec = importlib.util.spec_from_file_location("install", HERE.with_name("install.py"))
install = importlib.util.module_from_spec(spec)
spec.loader.exec_module(install)
backend = install.backend
ROOT = install.ROOT.with_name(backend.PINS["BackendPath"])

# The backend is x64 on both supported Windows host architectures.
PACKAGES = (
    (backend.PINS["WindowsNode"], None, install.node_url("x64"), backend.NODE_SHA256["x64"]),
    ("jdk", "jdk-25.0.5.1+2",
     "https://github.com/adoptium/temurin25-binaries/releases/download/"
     "jdk-25.0.5.1%2B2/OpenJDK25U-jdk_x64_windows_hotspot_25.0.5.1_2.zip",
     "849d380ab0a64d9098e7d3a2de28beb73841c3b255c8284f019ccd8748c5eb5b"),
    ("ghidra", "ghidra_12.2_PUBLIC",
     "https://github.com/NationalSecurityAgency/ghidra/releases/download/"
     "Ghidra_12.2_build/ghidra_12.2_PUBLIC_20261016.zip",
     "2c2cd776db3c1f6a097ba418922378ac3649cadd5e844a6f5f088ae628a7be67"),
)


def extract(source, prefix, destination):
    # Both distributions have a single explicit root and explicit directory entries.
    # Do not let the ZIP implementation sanitize or silently rename unsafe members.
    with zipfile.ZipFile(source) as archive:
        members = {}
        for entry in archive.infolist():
            name = entry.orig_filename.removesuffix("/")
            parts = install.archive_parts(name, prefix)
            kind = stat.S_IFDIR if entry.is_dir() else stat.S_IFREG
            if (entry.orig_filename != entry.filename
                    or stat.S_IFMT(entry.external_attr >> 16) != kind
                    or entry.external_attr & stat.FILE_ATTRIBUTE_REPARSE_POINT
                    or name.casefold() in members):
                raise ValueError(f"Invalid or duplicate archive entry: {name}")
            members[name.casefold()] = (parts, entry)
        for parts, entry in sorted(members.values()):
            path = destination.joinpath(*parts)
            if entry.is_dir():
                path.mkdir()
            else:
                with archive.open(entry) as data, path.open("xb") as output:
                    shutil.copyfileobj(data, output)


if __name__ == "__main__":
    try:
        install.run(ROOT, lambda arch: PACKAGES, extract, lambda root, arch: backend.verify(root), __doc__)
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        raise SystemExit(f"Windows backend: {exc}") from exc
