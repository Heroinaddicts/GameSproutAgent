"""Offline single-file checks. Only compiler inputs are copied to isolated scratch."""
import argparse
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile
from xml.parsers import expat

LIMIT = 16 << 20
EXTENSIONS = {"js": (".js", ".cjs", ".mjs"), "ts": (".ts",), "wasm": (".wasm", ".wat"),
              "python": (".py",), "java": (".java",), "android-java": (".java",), "android-res": (".xml",)}
PROGRAMS = Path("C:/Program Files")
UNITY = PROGRAMS / "Unity/Hub/Editor"
LIB = "resources/app/extensions/node_modules/typescript/lib/typescript.js"


def installed(base, pattern):
    if os.name != "nt":
        return None
    for item in sorted(base.glob(pattern), reverse=True):
        if item.is_file() and item.resolve() == item:
            return item
    return None


def tools():
    package = Path(__file__).resolve().parents[2]
    wabt = package.parent / "EngineeringTools/wabt/bin" if package.name == "AgentSkills" else None
    java = installed(UNITY, "*/Editor/Data/PlaybackEngines/AndroidPlayer/OpenJDK/bin/javac.exe")
    sdk = java.parents[2] / "SDK" if java else None
    return {"python": Path(sys.executable), "node": installed(PROGRAMS / "Microsoft Visual Studio",
            "*/*/MSBuild/Microsoft/VisualStudio/NodeJs/node.exe"),
            "typescript": installed(PROGRAMS / "Microsoft VS Code", "*/" + LIB),
            "wasm-validate": installed(wabt, "wasm-validate.exe") if wabt else None,
            "wat2wasm": installed(wabt, "wat2wasm.exe") if wabt else None,
            "javac": java, "android.jar": installed(sdk, "platforms/android-*/android.jar") if sdk else None,
            "aapt2": installed(sdk, "build-tools/*/aapt2.exe") if sdk else None}


def read_source(path, mode):
    if path.anchor or ":" in str(path) or path.suffix.lower() not in EXTENSIONS[mode]:
        raise ValueError("expected a project-relative file of the selected type")
    current = Path.cwd()
    for part in path.parts:
        if (part.startswith(".") or part.endswith((" ", "."))
                or re.search(r"(^|[-_.])(secrets?|credentials?|private[-_]?key|tokens?)([-_.]|$)", part, re.I)):
            raise ValueError("invalid or private input path")
        current /= part
        info = current.lstat()
        if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise ValueError("linked path")
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or current.resolve() != current:
        raise ValueError("expected a standalone project file")
    with current.open("rb") as stream:
        data = stream.read(LIMIT + 1)
    if len(data) > LIMIT:
        raise ValueError("input exceeds 16 MiB")
    return data


# Compiler host is restricted to the supplied source and installed standard library.
TYPE_CHECK = r"""
const ts = require(COMPILER_PATH);
const text = require('node:fs').readFileSync(0,'utf8');
const options = {target:ts.ScriptTarget.ES2022, module:ts.ModuleKind.ESNext,
    types:[], noEmit:true, noResolve:true, strict:true, skipLibCheck:true};
const host = ts.createCompilerHost(options);
const lib = require('node:path').dirname(COMPILER_PATH);
const path = require('node:path');
const library = p => path.resolve(path.dirname(p)) === lib && /^lib[\w.-]*\.d\.ts$/.test(path.basename(p));
host.fileExists = p => p === 'input.ts' || library(p) && ts.sys.fileExists(p);
host.readFile = p => p === 'input.ts' ? text : library(p) ? ts.sys.readFile(p) : undefined;
host.getSourceFile = (p, version) => {
    const src = host.readFile(p);
    if (src !== undefined) return ts.createSourceFile(p, src, version);
};
const diags = ts.getPreEmitDiagnostics(ts.createProgram(['input.ts'], options, host));
for (const d of diags.slice(0,8)) {
    const pos = d.file && d.file.getLineAndCharacterOfPosition(d.start);
    console.error((pos ? (pos.line+1)+':'+(pos.character+1)+' ' : '') +
        'TS'+d.code+': '+ts.flattenDiagnosticMessageText(d.messageText,' ').slice(0,300));
}
if (diags.length) process.exitCode = 1;
"""


def check(mode, path, data, chain, work):
    def need(name):
        if not chain[name]:
            raise ValueError("missing controlled tool: " + name)
        return chain[name]

    if mode == "python":
        compile(data.decode("utf-8-sig"), path.name, "exec", dont_inherit=True)
        return "CPython"
    output = work / "compiled"
    payload = None
    env = {"SystemRoot": "C:\\Windows", "TEMP": str(work), "TMP": str(work), "USERPROFILE": str(work)}

    def invoke(argv, content=None):
        proc = subprocess.run(argv, input=content or b"", cwd=work, env=env, capture_output=True, timeout=40)
        if proc.returncode:
            lines = (proc.stderr or proc.stdout).decode("utf-8", "replace").replace(str(work), "<scratch>").splitlines()
            if mode == "js":
                lines = [line for line in lines if line.startswith(("[stdin]", "SyntaxError", "node:"))]
            raise SyntaxError(argv[0].name + ": " + ("\n".join(lines[:8])[:1200] or f"exit {proc.returncode}"))

    if mode == "wasm":
        validator = need("wasm-validate")
        binary = work / "module.wasm"
        if path.suffix.lower() == ".wat":
            source = work / "module.wat"
            source.write_bytes(data)
            invoke([need("wat2wasm"), source, "-o", binary])
        else:
            binary.write_bytes(data)
        invoke([validator, binary])
        return validator.name
    if mode in ("js", "ts"):
        args = [need("node"), "--no-addons", "--no-global-search-paths", "--permission"]
        payload = data
        if mode == "js":
            kind = "module" if path.suffix.lower() == ".mjs" else "commonjs"
            args += ["--check", "--input-type=" + kind]
        else:
            lib = need("typescript")
            args += ["--allow-fs-read=" + str(lib.parent), "-e",
                     TYPE_CHECK.replace("COMPILER_PATH", json.dumps(str(lib)))]
    elif mode == "android-res":
        if (path.parent.parent.name != "res" or not re.fullmatch(r"[a-z]+(?:-[\w+]+)*", path.parent.name)
                or not re.fullmatch(r"[a-z][a-z0-9_]*\.xml", path.name)):
            raise ValueError("expected res/<type[-qualifiers]>/<resource>.xml")
        parser = expat.ParserCreate()

        def reject(*_):
            raise ValueError("DTD is not allowed")

        parser.StartDoctypeDeclHandler = reject
        parser.Parse(data, True)
        copy = work / "res" / path.parent.name / path.name
        copy.parent.mkdir(parents=True)
        copy.write_bytes(data)
        output.mkdir()
        args = [need("aapt2"), "compile", "-o", output, copy]
    else:
        copy = work / path.name
        copy.write_bytes(data)
        output.mkdir()
        args = [need("javac"), "-J-XX:-UsePerfData", "-J-Duser.home=" + str(work),
                "-J-Djava.io.tmpdir=" + str(work), "-proc:none", "-implicit:none", "-XDrawDiagnostics",
                "-encoding", "UTF-8", "-classpath", output, "-sourcepath", output, "-d", output]
        if mode == "android-java":
            args += ["-source", "8", "-target", "8", "-bootclasspath", need("android.jar")]
        args.append(copy)

    invoke(args, payload)
    if output.exists() and not any(output.rglob("*.flat" if mode == "android-res" else "*.class")):
        raise ValueError("compiler produced no artifact")
    return args[0].name


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("mode", choices=["probe", *EXTENSIONS])
    parser.add_argument("file", nargs="?", type=Path)
    args = parser.parse_args()
    chain = tools()
    if args.mode == "probe":
        if args.file:
            parser.error("probe takes no input file")
        print(json.dumps(chain, default=str))
        return 0
    if not args.file:
        parser.error("supply a check and a project-relative file")
    try:
        data = read_source(args.file, args.mode)
        if Path(tempfile.gettempdir()).resolve().is_relative_to(Path.cwd()):
            raise ValueError("scratch must be outside the project")
        with tempfile.TemporaryDirectory(prefix="web-check-") as scratch:
            tool = check(args.mode, args.file, data, chain, Path(scratch))
        result = {"ok": True, "check": args.mode, "tool": tool}
        code = 0
    except (SyntaxError, expat.ExpatError, UnicodeError) as exc:
        result = {"ok": False, "diagnostic": str(exc), "line": getattr(exc, "lineno", None)}
        code = 1
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        result = {"ok": False, "diagnostic": "compiler timeout" if isinstance(exc, subprocess.TimeoutExpired) else str(exc)}
        code = 2
    print(json.dumps(result))
    return code


if __name__ == "__main__":
    sys.exit(main())
