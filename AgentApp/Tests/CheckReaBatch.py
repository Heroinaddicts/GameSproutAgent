"""Isolated static interop check. Never run or load the generated DLLs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check(app, base):
    scripts = app.parent / "AgentSkills/dotnet-engineering/scripts"
    cpp = app.parent / "AgentSkills/cpp-engineering/scripts/cpp.py"
    work, home = base / "project", base / "temp"
    work.mkdir()
    home.mkdir()
    env = {k: v for k, v in os.environ.items() if k.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
    env.update({key: str(home) for key in ("TEMP", "TMP", "TMPDIR", "USERPROFILE", "HOME", "APPDATA", "LOCALAPPDATA")})
    env.update(PATH=str(work), NODE_OPTIONS="--require=absent", REA_MCP_MAX_INPUT_ELEMENTS="1")

    def run(*args, ok=True):
        result = subprocess.run(args, cwd=work, env=env, capture_output=True, stdin=subprocess.DEVNULL, timeout=540)
        assert result.returncode == (0 if ok else 1), (Path(args[0]).name, result.returncode, len(result.stderr))
        return result.stdout

    python = [sys.executable, "-I", "-S", "-B"]
    tool = json.loads(run(*python, cpp, "probe"))
    compiler, linker = Path(tool["compiler"]), Path(tool["linker"])
    assert compiler.is_absolute() and compiler.is_file() and compiler.name.lower() == "cl.exe"
    assert linker.is_absolute() and linker.is_file() and linker.name.lower() == "link.exe"
    assert compiler.parent.samefile(linker.parent)
    (work / "Example.c").write_text(
        "__declspec(dllexport) int Increment(int x) {return x+1;}\n"
        "__declspec(dllexport) int Twice(int x) {return x+x;}\n", encoding="ascii")
    run(compiler, "/nologo", "/c", "/Zl", "Example.c")
    run(linker, "/NOLOGO", "/DLL", "/NOENTRY", "/NODEFAULTLIB", "/OUT:Example.dll", "Example.obj")
    (work / "Example.csproj").write_text(
        '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><TargetFramework>net8.0</TargetFramework>'
        '<AssemblyName>Managed</AssemblyName></PropertyGroup></Project>')
    (work / "Interop.cs").write_text(
        'using System.Runtime.InteropServices; public static class Interop {'
        '[DllImport("Example.dll")] public static extern int Increment(int x);'
        '[DllImport("Example.dll")] public static extern int Twice(int x);'
        '[DllImport("Example.dll")] public static extern int Other(int x); }')
    for step in ("restore", "build"):
        run(*python, scripts / "dotnet.py", step, "Example.csproj")
    assembly = "bin/Release/net8.0/Managed.dll"
    ref = dict(assembly=assembly, library="Example.dll", exports=["Increment", "Twice"])
    before = [digest(work / p) for p in (assembly, "Example.dll")]
    plan = work / "pairs.json"
    output = work / "Proof"

    def prepare(data, ok=False):
        plan.write_text(json.dumps(data))
        raw = run(*python, scripts / "native.py", "prepare-batch", "pairs.json", "--batch-size", "1",
                  "--output", "Proof", ok=ok)
        assert not list(home.glob("interop-*")), "Private Windows backend copy left behind"
        assert not list(work.glob(".publish-*")), "Unpublished documents left behind"
        assert not any(p in raw for p in (b"Managed.dll", b"Increment", b"Twice", b"Example.dll", b"Other"))
        reply = json.loads(raw)
        assert reply["ok"] is ok
        return reply

    for pairs in ([ref, ref], [dict(ref, exports=["Increment"] * 2)], [dict(ref, library="../Outside.dll")],
                  [dict(ref, managed_boundaries={})], [dict(ref, exports=["not a name"])]):
        prepare(dict(pairs=pairs))
        assert not output.exists()
    reply = prepare(dict(pairs=[ref]), True)
    assert reply["batches"] == 2 and reply["pairs"] == 1 and reply["pending"]
    index = output / "index.json"
    assert reply["indexSha256"] == digest(index)
    data = json.loads(index.read_bytes())
    assert data["manifestSha256"] == digest(plan)
    pair, = data["pairs"]
    assert pair["pair"] == 1 and [pair["managedSha256"], pair["nativeSha256"]] == before
    assert len(pair["batches"]) == 2 and len(list(output.iterdir())) == 3
    seen = set()
    for number, entry in enumerate(pair["batches"], 1):
        path = output / entry["file"]
        assert path.parent == output and entry["batch"] == number and entry["exportIndexes"] == [number]
        assert entry["sha256"] == digest(path) and entry["bytes"] == path.stat().st_size <= 4 * 1024 * 1024
        assert entry["pending"] and entry["unresolved"] > 0 and entry["accepted"] == 1
        assert re.fullmatch(r"ev_[a-f0-9]{64}", entry["verificationId"])
        seen.add(entry["verificationId"])
        record, = json.loads(path.read_bytes())["native_observations"]
        assert record["operation"] == "analyze_function" and record["subject"]["identity"]["sha256"] == before[1]
        assert record["normalized_result"]["procedure"]["name"] == ref["exports"][number-1]
    assert len(seen) == 2
    saved = {p: digest(p) for p in output.iterdir()}
    prepare(dict(pairs=[ref]))
    assert {p: digest(p) for p in output.iterdir()} == saved
    assert [digest(work / p) for p in (assembly, "Example.dll")] == before
    print("Two independent Windows interop batches verified with unresolved declarations retained", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch, prefix="rea-batch-") as temp:
        check(args.app, Path(temp))
