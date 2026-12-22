"""Offline source checks. Only compiler inputs are copied to isolated scratch."""
import argparse
import hashlib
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
TYPESCRIPT = "3ae902c92cc44dace175c0e69e13a4b0899f6983c6121d76b9ab8dd5795e7675"
WABT = {
    "wasm-validate": "4939f4bcc66b8b0370685f656c1a33df068f5d1b245b75c94b10c74ffdd946a3",
    "wasm-objdump": "7f9cf21ca410d867261f719e01f2a0f7b5f13eb83abf0efa975a207307069ac8",
    "wasm2wat": "9ccce93d1000e4d3ba7e5c365bd1e3b5d909dea2f72c7511d584f8a8e9108873",
    "wat2wasm": "d5d742cb997c15ecc050fa64296bb72f53d005235e8fac66b14f3549d8567e6d",
}


def installed(base, pattern):
    if os.name != "nt":
        return None
    for item in sorted(base.glob(pattern), reverse=True):
        if item.is_file() and item.resolve() == item:
            return item
    return None


def tools():
    package = Path(__file__).resolve().parents[2]
    deployed = package.parent / "EngineeringTools" if package.name == "AgentSkills" else None
    java = installed(UNITY, "*/Editor/Data/PlaybackEngines/AndroidPlayer/OpenJDK/bin/javac.exe")
    sdk = java.parents[2] / "SDK" if java else None
    return {"python": Path(sys.executable), "node": installed(PROGRAMS / "Microsoft Visual Studio",
            "*/*/MSBuild/Microsoft/VisualStudio/NodeJs/node.exe"),
            "typescript": verified(deployed, "typescript/lib/typescript.js", TYPESCRIPT),
            **{name: verified(deployed, "wabt/bin/" + name + ".exe", digest) for name, digest in WABT.items()},
            "javac": java, "android.jar": installed(sdk, "platforms/android-*/android.jar") if sdk else None,
            "aapt2": installed(sdk, "build-tools/*/aapt2.exe") if sdk else None}


def verified(folder, relative, digest):
    if not folder or folder.is_relative_to(Path.cwd()):
        return None
    path = folder / relative
    try:
        info = path.lstat()
        if (path.resolve(strict=True) != path or not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
            return None
        with path.open("rb") as stream:
            if os.path.samestat(info, os.fstat(stream.fileno())) and hashlib.file_digest(stream, "sha256").hexdigest() == digest:
                return path
    except OSError:
        return None


def check_name(path, extensions):
    if path.anchor or ":" in str(path) or path.suffix.lower() not in extensions:
        raise ValueError("expected a project-relative file of the selected type")
    for part in path.parts:
        if (part.startswith(".") or part.endswith((" ", "."))
                or re.search(r"(^|[-_.])(secrets?|credentials?|private[-_]?key|tokens?|passwords?|auth|wallet|keystore|node_modules)([-_.]|$)", part, re.I)
                or re.fullmatch(r"(?i:con|prn|aux|nul|com[1-9]|lpt[1-9])", part.split(".")[0].rstrip())):
            raise ValueError("invalid or private input path")


def read_local(path, extensions):
    check_name(path, extensions)
    current = Path.cwd()
    for part in path.parts:
        current /= part
        info = current.lstat()
        if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise ValueError("linked path")
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or current.resolve() != current:
        raise ValueError("expected a standalone project file")
    with current.open("rb") as stream:
        if not os.path.samestat(info, os.fstat(stream.fileno())):
            raise ValueError("selected input changed")
        data = stream.read(LIMIT + 1)
    if len(data) > LIMIT:
        raise ValueError("input exceeds 16 MiB")
    after = current.lstat()
    if (not os.path.samestat(after, info) or after.st_nlink != 1 or after.st_mtime_ns != info.st_mtime_ns
            or len(data) != info.st_size):
        raise ValueError("selected input changed")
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


PROJECT_CHECK = r"""
const ts = require(process.argv[1]);
const path = require('node:path');
const root = path.resolve('project');
const config = path.join(root, 'tsconfig.json');
const read = ts.readConfigFile(config, ts.sys.readFile);
const raw = read.config || {};
const opts = raw.compilerOptions || {};
if (raw.extends || raw.references || opts.plugins || opts.noCheck || opts.generateTrace ||
    opts.generateCpuProfile || opts.emitDeclarationOnly) throw Error('unsupported configuration');
const parsed = ts.parseJsonConfigFileContent(raw, ts.sys, root, {
    noEmit:true, noCheck:false, incremental:false, composite:false
}, config);
const files = parsed.fileNames;
const inside = p => !path.relative(root, p).startsWith('..') && !path.isAbsolute(path.relative(root,p));
if (!files.every(inside)) throw Error('outside input');
const errors = [read.error, ...parsed.errors].filter(Boolean);
if (!errors.length && files.length) {
    const program = ts.createProgram(files, parsed.options);
    errors.push(...ts.getPreEmitDiagnostics(program));
}
if (!files.length && !errors.length) throw Error('empty project');
const diagnostics = errors.slice(0,16).map(d => {
    const p = d.file && d.start !== undefined && d.file.getLineAndCharacterOfPosition(d.start);
    const file = d.file && inside(d.file.fileName) && path.relative(root,d.file.fileName).split(path.sep).join('/');
    return {code:'TS'+d.code, ...(file && {file}), ...(p && {line:p.line+1,column:p.character+1})};
});
process.stdout.write(JSON.stringify({version:ts.version, files:files.length, count:errors.length, diagnostics}));
"""


def project_check(config, chain, work):
    if config.name != "tsconfig.json" or not chain["node"] or not chain["typescript"]:
        raise ValueError("requires tsconfig.json, controlled Node and packaged TypeScript")
    read_local(config, {".json"})
    tree = work / "project"
    tree.mkdir()
    pending = [config.parent]
    size = count = 0
    # Copy ordinary JSON with the sources. TypeScript resolves the actual imports
    # according to tsconfig (including resolveJsonModule), without a custom resolver.
    extensions = {".ts", ".tsx", ".mts", ".cts", ".js", ".mjs", ".cjs", ".jsx", ".json"}
    while pending:
        directory = pending.pop()
        for entry in directory.iterdir():
            count += 1
            if count > 4096 or len(entry.parts) > 40:
                raise ValueError("TypeScript project selection too large")
            if entry.name.startswith(".") or entry.name.lower() == "node_modules":
                continue
            info = entry.lstat()
            if stat.S_ISLNK(info.st_mode) or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                raise ValueError("linked project entry")
            if stat.S_ISDIR(info.st_mode):
                pending.append(entry)
            elif entry.suffix.lower() in extensions:
                data = read_local(entry, extensions)
                size += len(data)
                if size > 64 << 20:
                    raise ValueError("TypeScript inputs exceed 64 MiB")
                copy = tree / entry.relative_to(config.parent)
                copy.parent.mkdir(parents=True, exist_ok=True)
                copy.write_bytes(data)
    compiler = chain["typescript"]
    cmd = [chain["node"], "--permission", "--no-addons", "--no-global-search-paths",
           "--disallow-code-generation-from-strings", "--max-old-space-size=512",
           "--allow-fs-read=" + str(tree), "--allow-fs-read=" + str(compiler.parent),
           "--eval", PROJECT_CHECK, compiler]
    proc = subprocess.run(cmd, cwd=work, env={"SystemRoot": "C:\\Windows", "USERPROFILE": str(work)},
                          stdin=subprocess.DEVNULL, capture_output=True, timeout=40)
    if proc.returncode:
        raise ValueError("TypeScript project could not be checked with isolated inputs and no plugins")
    report = json.loads(proc.stdout)
    return dict(ok=report["count"] == 0, check="ts-project", tool="TypeScript", noEmit=True, **report)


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
    parser.add_argument("mode", choices=["probe", "ts-project", *EXTENSIONS])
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
        if Path(tempfile.gettempdir()).resolve().is_relative_to(Path.cwd()):
            raise ValueError("scratch must be outside the project")
        with tempfile.TemporaryDirectory(prefix="web-check-") as scratch:
            if args.mode == "ts-project":
                result = project_check(args.file, chain, Path(scratch))
                print(json.dumps(result))
                return 0 if result["ok"] else 1
            data = read_local(args.file, EXTENSIONS[args.mode])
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
