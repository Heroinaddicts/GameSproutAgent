"""Offline smoke test of the packaged REA parsers using the desktop test's inert PE."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


APP = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True
sys.path.insert(0, str(APP / "Tests"))
from ReaInspection import IL_PAGES, MARKER, managed_sample, sample, verify_il
from ReaManagedChecks import check_rea_managed
from ReaFormatChecks import check_rea_formats
from ReaPackageChecks import check_rea_packages
import ReaDelivery
sys.path.insert(0, str(APP / "Tools/REA"))
import install


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("--root", type=Path, default=install.ROOT)
    parser.add_argument("--arch", required=True, choices=("arm64", "x64"))
    parser.add_argument("--scratch", type=Path, default=APP.parent / "build-tools/rea-check")
    args = parser.parse_args()
    node, package = install.backend.verify_runtime(args.root, args.arch)
    if args.scratch.is_relative_to(args.root):
        parser.error("keep the scratch directory outside the verified runtime")
    install.prepare(args.scratch, create=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as work:
        ReaDelivery.check(args.root, Path(work))
    scripts = APP / "Modules/ToolRunModule"
    base = (scripts / "rea_inspect.mjs").read_text(encoding="utf-8")
    env = {"PATH": str(node.parent), "SystemRoot": os.environ["SystemRoot"]}
    flags = ["--permission", f"--allow-fs-read={package}", "--no-addons", "--no-global-search-paths",
             "--disallow-code-generation-from-strings", "--max-old-space-size=192"]
    version = subprocess.check_output([node, *flags, install.PINS["Script"], "--version"], cwd=package,
                                      env=env, timeout=15).decode().strip()
    if version != install.PINS["Version"]:
        raise AssertionError(f"Unexpected REA CLI version: {version}")

    def inspect(data, view, other=None, *, query="", limit=16, **options):
        runner = base
        if view not in ("overview", "strings"):
            selector = ("il" if view == "il" else "managed" if view in
                        ("assembly","types","fields","references","resources","compare") else "packages" if view == "packages" else "formats")
            runner = (scripts / f"rea_{selector}.mjs").read_text(encoding="utf-8") + "\n" + base
        header = dict(view=view, query=query, limit=limit, length=len(data), **options)
        if other is not None:
            header["other_length"] = len(other)
        packet = json.dumps(header).encode() + b"\n" + data + (other or b"")
        reply = subprocess.check_output([node, *flags, "--input-type=module", "--eval", runner],
                                        input=packet, cwd=package, env=env, timeout=15)
        return json.loads(reply)

    check_rea_managed(inspect)
    check_rea_formats(inspect)
    check_rea_packages(inspect)
    fixture = sample()
    reply = inspect(fixture, "overview")
    expected = hashlib.sha256(fixture).hexdigest()
    if reply.get("ok") is not True or not any(expected in item for item in reply["items"]):
        raise AssertionError(("overview", reply))
    print("overview OK", expected)
    strings = inspect(fixture, "strings", query=MARKER.lower(), limit=1)
    if strings.get("ok") is not True or strings["items"] != [MARKER + " one"] or not strings["truncated"]:
        raise AssertionError(strings)
    print("strings OK, filtered and truncated")
    managed = managed_sample()
    pages = {label: inspect(managed, "il", **options) for label, options in IL_PAGES.items()}
    verify_il(pages)
    branch = inspect(managed_sample(answer=b"\x2b\x00\x1f\x2a\x2a"), "il", method="0x06000001")
    if branch.get("items") != ["IL_0000: br.s IL_0002", "IL_0002: ldc.i4.s 42", "IL_0004: ret"]:
        raise AssertionError(branch)
    print("IL OK, filtered methods, calls, constants, branches and instruction pages")
    malformed = managed_sample(answer=b"\x20\xff\xff")  # ldc.i4 with an incomplete operand
    for data, options, code in ((fixture, {}, "UNSUPPORTED_FORMAT"), (b"plain text", {}, "UNSUPPORTED_FORMAT"),
                                (managed, {"method":"0x06000004"}, "METHOD_NOT_FOUND"),
                                (managed_sample(answer=None), {"method":"0x06000001"}, "NO_METHOD_BODY"),
                                (malformed, {"method":"0x06000001"}, "PARSE_FAILED")):
        result = inspect(data, "il", **options)
        if result.get("ok") is not False or result.get("code") != code:
            raise AssertionError(result)
    print("Non-managed inputs, missing methods, absent and malformed method bodies correctly rejected")


if __name__ == "__main__":
    main()
