"""Install or verify the private Windows REA runtime. Uses only the Python standard library."""
import argparse
import base64
import hashlib
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import tempfile
import urllib.request


ROOT = Path(__file__).resolve().parents[3] / "runtime" / "rea"
NODE_VERSION = "24.22.3"
NODE_SHA256 = {
    "arm64": "172e320db179ce416fc012b96b9917dacfb442beb081de57c4deaed7b5a24644",
    "x64": "86fc4785327db5f5c7558dc6156c543b433c313e813a222e088086222ab4afa6",
}
REA_VERSION = "7.1.0"
REA_SHA512 = base64.b64decode(
    "hUVnKHWF5V2E6S8qFzNsCb80Zy4agVynuv1+4ZzHV0Wt8vVZx2M3OESjrOKORLi5fPYysCnWhAoz4mh+obBkFg=="
)
# Derived from the complete registry archive, including all 44 bundled dependencies.
TREE_SHA256 = "3b03b875d4cd9879ed6f76426ab97099353ea4f4bcf4fa66776a993776a26386"


def require_entry(path, directory):
    info = path.lstat()
    if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError(f"Unexpected reparse point: {path}")
    if directory:
        if not stat.S_ISDIR(info.st_mode):
            raise ValueError(f"Expected a directory: {path}")
    elif not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
        raise ValueError(f"Expected an ordinary unlinked file: {path}")


def check_package(package):
    tree = hashlib.sha256()

    def visit(folder):
        require_entry(folder, True)
        for path in sorted(folder.iterdir(), key=lambda p: p.name):
            if stat.S_ISDIR(path.lstat().st_mode):
                visit(path)
            else:
                require_entry(path, False)
                tree.update(path.relative_to(package).as_posix().encode() + b"\0")
                tree.update(hashlib.sha256(path.read_bytes()).digest())

    visit(package)
    if tree.hexdigest() != TREE_SHA256:
        raise ValueError(f"Unexpected REA package contents: {package}")


def check_node(executable, arch):
    require_entry(executable, False)
    if hashlib.sha256(executable.read_bytes()).hexdigest() != NODE_SHA256[arch]:
        raise ValueError(f"Unexpected Node executable: {executable}")


def download(url, output):
    print(f"Fetching {url}", flush=True)
    with urllib.request.urlopen(url, timeout=90) as response, output.open("xb") as target:
        if response.url != url:
            raise ValueError("Unexpected redirect")
        shutil.copyfileobj(response, target)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify", action="store_true", help="offline integrity check only")
    args = parser.parse_args()
    arch = {"amd64": "x64", "x86_64": "x64", "arm64": "arm64", "aarch64": "arm64"}.get(platform.machine().lower())
    if os.name != "nt" or arch is None:
        raise SystemExit("This installer supports Windows ARM64 and x64.")
    for folder in (ROOT.parent, ROOT, ROOT / "node_modules"):
        if not args.verify and not os.path.lexists(folder):
            folder.mkdir()
        require_entry(folder, True)

    node = ROOT / "node.exe"
    package = ROOT / "node_modules" / "rea-agents"
    if args.verify or os.path.lexists(node):
        check_node(node, arch)
    else:
        with tempfile.TemporaryDirectory(dir=ROOT) as work:
            candidate = Path(work) / "node.exe"
            download(f"https://nodejs.org/dist/v{NODE_VERSION}/win-{arch}/node.exe", candidate)
            check_node(candidate, arch)
            candidate.rename(node)

    if args.verify or os.path.lexists(package):
        check_package(package)
    else:
        with tempfile.TemporaryDirectory(dir=ROOT) as work:
            archive = Path(work) / "rea.tgz"
            download(f"https://registry.npmjs.org/rea-agents/-/rea-agents-{REA_VERSION}.tgz", archive)
            if hashlib.sha512(archive.read_bytes()).digest() != REA_SHA512:
                raise ValueError("REA archive does not match pinned npm integrity")
            # The official package includes its dependencies. No lifecycle scripts or setup.
            tar = Path(os.environ["SystemRoot"]) / "System32" / "tar.exe"
            subprocess.run([tar, "-xf", archive], cwd=work, check=True)
            candidate = Path(work) / "package"
            check_package(candidate)
            candidate.rename(package)
    print(f"Verified Node {NODE_VERSION} ({arch}) and rea-agents {REA_VERSION} in {ROOT}")


if __name__ == "__main__":
    main()
