"""Stage the two production REA inputs, or the separate TestHost-only peer."""

import argparse
import hashlib
import os
from pathlib import Path
import stat
import tempfile


ENTRY = Path(__file__).absolute().parents[1] / "Tools/REA/Mcp"
SERVICE = "AgentReaService.exe" if os.name == "nt" else "AgentReaService"


def check(path, directory=False):
    info = path.lstat()
    kind = stat.S_ISDIR if directory else stat.S_ISREG
    if (not path.is_absolute() or ".." in path.parts or not kind(info.st_mode)
            or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
            or not directory and info.st_nlink != 1):
        raise ValueError(f"Expected a direct build path: {path}")
    return info


def read(path):
    before = check(path)
    with path.open("rb") as source:
        if not os.path.samestat(before, os.fstat(source.fileno())):
            raise ValueError(f"File replaced: {path}")
        data = source.read()
    after = check(path)
    if (not data or len(data) != before.st_size or before.st_mtime_ns != after.st_mtime_ns
            or not os.path.samestat(before, after)):
        raise ValueError(f"Empty or unstable build input: {path}")
    return data


def publish(path, data, executable=False):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        temp = Path(stream.name)
        stream.write(data)
    try:
        if executable and os.name != "nt":
            temp.chmod(0o755)
        os.replace(temp, path)
    finally:
        temp.unlink(missing_ok=True)


def define(key, data):
    digest = hashlib.sha256(data).hexdigest()
    return f'#define AGENTAPP_{key}_SHA256 "{digest}"\n'.encode("ascii")


def stage(output, build, fixture, verify):
    if fixture:
        stamp = build / "McpFixtureManifest.h"
        scripts = output / "AgentMcpFixture"
        files = [("MCP_FIXTURE", ENTRY / "fixture.mjs", scripts / "server.mjs")]
    else:
        stamp = build / "ReaManifest.h"
        scripts = output / "AgentReaMcp"
        files = [("REA_SERVICE", build / SERVICE, output / SERVICE),
                 ("REA_MCP", ENTRY / "server.mjs", scripts / "server.mjs")]
    for directory in (build, scripts, ENTRY):
        for folder in (*reversed(directory.parents), directory):
            if not verify and directory != ENTRY and not os.path.lexists(folder):
                folder.mkdir(exist_ok=True)
            check(folder, directory=True)
    if set(os.listdir(scripts)) - {"server.mjs"}:
        raise ValueError(f"Unexpected MCP package contents: {scripts}")
    previous = read(stamp) if os.path.lexists(stamp) else b""
    header = b"#pragma once\n"
    pending = []
    for key, source, target in files:
        data = read(source)
        header += define(key, data)
        current = read(target) if os.path.lexists(target) else None
        if data != current:
            if verify or current is not None and define(key, current) not in previous.splitlines(keepends=True):
                raise ValueError(f"Missing, modified or unowned MCP deployment: {target}")
            pending.append((target, data))
    for target, data in pending:
        publish(target, data, target.name == SERVICE)
    if header != previous:
        if verify:
            raise ValueError(f"Missing or stale MCP build record: {stamp}")
        publish(stamp, header)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--bin", type=Path, required=True)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--fixture", action="store_true")
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    try:
        stage(args.bin, args.build, args.fixture, args.verify)
    except (OSError, ValueError) as error:
        raise SystemExit(f"REA staging failed: {error}")
