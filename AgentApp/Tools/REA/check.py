"""Offline smoke test of the packaged REA parsers using the desktop test's inert PE."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys


APP = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True
sys.path.insert(0, str(APP / "Tests"))
from ReaInspection import MARKER, sample


def main():
    runtime = APP.parent / "runtime" / "rea"
    node = runtime / "node.exe"
    package = runtime / "node_modules" / "rea-agents"
    runner = (APP / "Modules/ToolRunModule/rea_inspect.mjs").read_text(encoding="utf-8")
    env = {"PATH": str(runtime), "SystemRoot": os.environ["SystemRoot"]}
    flags = ["--permission", f"--allow-fs-read={package}", "--no-addons", "--no-global-search-paths",
             "--disallow-code-generation-from-strings", "--max-old-space-size=192"]
    version = subprocess.check_output([node, *flags, "scripts/rea.mjs", "--version"], cwd=package,
                                      env=env, timeout=15).decode().strip()
    if version != "7.1.0":
        raise AssertionError(f"Unexpected REA CLI version: {version}")

    def inspect(data, view, query="", limit=16):
        header = dict(view=view, query=query, limit=limit, length=len(data))
        packet = json.dumps(header).encode() + b"\n" + data
        reply = subprocess.check_output([node, *flags, "--input-type=module", "--eval", runner],
                                        input=packet, cwd=package, env=env, timeout=15)
        return json.loads(reply)

    fixture = sample()
    for view, expected in (("overview", hashlib.sha256(fixture).hexdigest()),
                           ("imports", "fixture.dll!ExampleImport"), ("exports", "ExampleExport")):
        reply = inspect(fixture, view)
        if reply.get("ok") is not True or not any(expected in item for item in reply["items"]):
            raise AssertionError((view, reply))
        print(view, "OK", expected)
    strings = inspect(fixture, "strings", MARKER.lower(), 1)
    if strings.get("ok") is not True or strings["items"] != [MARKER + " one"] or not strings["truncated"]:
        raise AssertionError(strings)
    print("strings OK, filtered and truncated")
    failure = inspect(b"plain text", "imports")
    if failure.get("ok") is not False or failure.get("code") != "UNSUPPORTED_FORMAT":
        raise AssertionError(failure)
    print("Unsupported import format correctly rejected")


if __name__ == "__main__":
    main()
