"""Selected static Web analyses with the packaged REA CLI. Never execute project code."""
import argparse
from contextlib import contextmanager
import ctypes
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlsplit


class Refused(Exception):
    """Only bounded, non-project diagnostics are displayed."""


def load(path):
    info = path.lstat()
    if (path.is_relative_to(Path.cwd()) or path.resolve(strict=True) != path
            or not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
            or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise Refused("Use the installed skill outside the project")
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


SCRIPTS = Path(__file__).resolve().parent
JS = {".js", ".cjs", ".mjs", ".jsx"}
TYPES = JS | {".ts", ".tsx", ".mts", ".cts"}
WORKERS = {"inspect_wasm_artifact", "analyze_javascript_application", "trace_web_source_location"}
# From the pinned Headless Shell ZIP, including directories in backend's typed tree format.
CHROMIUM_TREE = "69697437f651edaa18b6ca9df6146c6dd759a7e1e852e6fd44963bcff59a23f1"
RESOLVER = {"id": "chromium-native-module-resolver", "version": "159.0.8154.6"}


def chromium():
    root = SCRIPTS.parents[2] / "EngineeringTools/chromium"
    try:
        if SCRIPTS.parents[1].name != "AgentSkills" or root.is_relative_to(Path.cwd()):
            raise ValueError
        backend.check_directory(root)
        if backend._fingerprint(root) != CHROMIUM_TREE:
            raise ValueError
    except (OSError, ValueError):
        raise Refused("Missing or unverified Chromium. Restore the packaged EngineeringTools/chromium tree") from None
    return root / "chrome-headless-shell.exe"


def wabt():
    # Run the pinned package in place. Windows may retain a mapped executable
    # after its worker exits, so it must never be part of the scratch tree.
    folder = SCRIPTS.parents[2] / "EngineeringTools/wabt/bin"
    try:
        if SCRIPTS.parents[1].name != "AgentSkills" or folder.is_relative_to(Path.cwd()):
            raise ValueError
        backend.check_directory(folder)
        expected = {name + ".exe": digest for name, digest in web.WABT.items()}
        if {item.name for item in folder.iterdir()} != expected.keys():
            raise ValueError
        for name, digest in expected.items():
            with backend.checked_file(folder / name) as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
                    raise ValueError
    except (OSError, ValueError):
        raise Refused("Restore the packaged WABT tools") from None
    return folder


def checked_relative(name):
    path = Path(name)
    if not path.parts or path.anchor or ":" in name or ".." in path.parts:
        raise Refused("Select a project-relative input")
    return path


def unique(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise Refused("Duplicate JSON keys")
    return obj


def encoded(obj):
    return json.dumps(obj, ensure_ascii=False, allow_nan=False, separators=(",", ":")).encode()


def sha(data):
    return hashlib.sha256(data).hexdigest()


def temporary_parent(node):
    buf = ctypes.create_unicode_buffer(32768)
    n = ctypes.windll.kernel32.GetTempPathW(len(buf), buf)
    root = Path(buf.value)
    if (not 0 < n < len(buf) or not root.is_absolute() or len(root.drive) != 2
            or ctypes.windll.kernel32.GetDriveTypeW(root.anchor) != 3
            or root.is_relative_to(Path.cwd()) or root.is_relative_to(node.parent.parent)
            or root.is_relative_to(SCRIPTS.parents[2])):
        raise Refused("Use a separate local scratch directory")
    backend.check_directory(root)
    return root


@contextmanager
def scratch(parent):
    folder = Path(tempfile.mkdtemp(dir=parent, prefix="web-rea-"))
    identity = folder.lstat()
    try:
        yield folder
    finally:
        # Only retry disposal of this invocation's own directory, never the
        # analysis. A persistent lock or a changed directory is a real failure.
        for delay in (0.02, 0.05, 0.1, 0.2, 0.4, 0.8, None):
            try:
                backend.check_directory(folder)
                if not os.path.samestat(identity, folder.lstat()):
                    raise Refused("The temporary analysis directory changed")
                shutil.rmtree(folder)
                break
            except OSError as exc:
                if delay is None or getattr(exc, "winerror", None) not in (5, 32, 33, 145):
                    raise Refused("Could not remove the temporary analysis directory") from None
                time.sleep(delay)


class Analysis:
    def __init__(self, node, package, work):
        self.node, self.package, self.work = node, package, work
        self.env = dotnet.inspection_environment(str(work))
        self.env["TMPDIR"] = str(work)
        self.inputs = {}
        self.total = 0

    def read(self, path, extensions):
        data = web.read_local(path, extensions)
        self.total += len(data)
        if self.total > 64 << 20 or len(self.inputs) >= 256:
            raise Refused("Reduce the selected inputs to at most 256 files and 64 MiB")
        digest = sha(data)
        if self.inputs.setdefault(path, digest) != digest:
            raise Refused("Input changed during analysis")
        return data

    def recheck(self):
        for path, digest in self.inputs.items():
            if sha(web.read_local(path, {path.suffix.lower()})) != digest:
                raise Refused("Input changed during analysis")

    def snapshot(self, path, name, extensions):
        data = self.read(path, extensions)
        target = self.work / name
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as output:
            output.write(data)
        return target

    def command(self, worker=False, browser=None, binaries=None):
        # Only REA's built-in static analysis workers and the pinned WABT
        # provider require the official Windows x64 native control addon.
        flags = ["--allow-addons"] if worker else ["--no-addons"]
        if worker or browser:
            flags.extend(["--allow-child-process", f"--allow-fs-write={self.work}"])
        if binaries:
            flags.append(f"--allow-fs-read={binaries}")
        if browser:
            # Playwright serializes REA's own callbacks with new Function.
            flags.append(f"--allow-fs-read={browser.parent}")
        else:
            flags.append("--disallow-code-generation-from-strings")
        return [self.node, "--permission", *flags, f"--allow-fs-read={self.package}", f"--allow-fs-read={self.work}",
                "--no-global-search-paths", "--max-old-space-size=384"]

    def cli(self, operation, *arguments, browser=None):
        if browser and operation != "trace_web_module_imports":
            raise Refused("A browser is only available for local module resolution")
        binaries = wabt() if operation == "inspect_wasm_artifact" else None
        env = dict(self.env)
        if browser:
            env["REA_BROWSER_EXECUTABLE"] = str(browser)
        if binaries:
            env["REA_WABT_BIN_DIRECTORY"] = str(binaries)
        cmd = [*self.command(operation in WORKERS, browser, binaries), self.package / "scripts/rea.mjs",
               operation.replace("_", "-"), *arguments, "--json", "--no-retain"]
        data = json.loads(dotnet.capture_rea(cmd, self.work, env))
        if binaries:
            wabt()
        if (data.get("operation") != operation or data.get("evidence_format") != 2
                or not re.fullmatch("ev_[0-9a-f]{64}", data.get("evidence_id", ""))
                or not isinstance(data.get("normalized_result"), dict)):
            raise Refused("REA did not return complete Evidence; reduce the selection")
        return data

    def document(self, operation, **inputs):
        request = self.work / "comparison.json"
        request.write_bytes(encoded(inputs))
        return self.cli(operation, request)

    def domain(self, script, data):
        cmd = [*self.command(), "--input-type=module", "--eval", script, self.package]
        with backend.rea_lease(15) as remaining:
            result = subprocess.run(cmd, env=self.env, cwd=self.work, input=data, capture_output=True,
                                    creationflags=subprocess.CREATE_NO_WINDOW, timeout=remaining())
        if result.returncode:
            raise Refused("REA rejected the static input")
        return json.loads(result.stdout)

    def wasm(self, path, name):
        target = self.snapshot(path, name, {".wasm"})
        evidence = self.cli("inspect_wasm_artifact", target)
        facts = evidence["normalized_result"]
        if (facts["artifact"]["sha256"] != self.inputs[path] or facts["runtime_execution"] != "not-performed"
                or facts["network_fetch"] != "not-performed"):
            raise Refused("Unexpected WebAssembly identity or scope")
        return evidence

    def app(self, path, names, side):
        selected = [checked_relative(name) for name in names]
        if len(set(selected)) != len(selected) or not 1 <= len(selected) <= 64:
            raise Refused("Select one to 64 distinct application source paths")
        for item in selected:
            web.check_name(item, JS)
            if item.parts[0].startswith("-"):
                raise Refused("Select explicit JavaScript sources")
        if path.suffix.lower() == ".asar":
            fmt = "asar"
            target = self.snapshot(path, side + ".asar", {".asar"})
        else:
            fmt = "directory"
            target = self.work / side
            for item in selected:
                self.snapshot(path / item, Path(side) / item, JS)
        options = [arg for item in selected for arg in ("--source-path", item.as_posix())]
        return self.cli("analyze_javascript_application", target, "--artifact-format", fmt,
                        "--detail", "complete", *options)

    def trace(self, args):
        manifest = self.snapshot(args.manifest, "capture/manifest.json", {".json"})
        if args.index < 0:
            raise Refused("Choose a zero-based exported script index")
        entry = json.loads(manifest.read_bytes(), object_pairs_hook=unique)["scripts"][args.index]
        content = entry["content"]
        if content["state"] != "exported":
            raise Refused("Selected script content was not exported")
        relative = checked_relative(content["relative_path"])
        member = Path("files") / relative
        source = self.snapshot(args.manifest.parent / member, Path("capture") / member, JS)
        data = source.read_bytes()
        if len(data) != content["bytes"] or sha(data) != content["sha256"]:
            raise Refused("Exported script does not match its manifest")
        if args.action == "imports":
            return self.module_trace(args, manifest, source, data, entry)
        url = urlsplit(args.url)
        if url.scheme not in {"https", "http"} or not url.hostname or url.username is not None or url.password is not None:
            raise Refused("Supply a public URL label for the local source map")
        source_map = self.snapshot(args.map, "source.map", {".map", ".json"})
        return self.cli("trace_web_source_location", manifest, str(args.index), source_map,
                        args.url, str(args.line), str(args.column), "--detail", "complete")

    def module_trace(self, args, manifest, source, data, entry):
        options = []
        if args.importer_url is not None:
            options.extend(["--importer-url", args.importer_url])
        if (args.import_map_path is None) != (args.import_map_base_url is None):
            raise Refused("Supply both --import-map-path and --import-map-base-url")
        if args.import_map_path:
            mapping = self.snapshot(args.import_map_path, "import-map.json", {".json"})
            options.extend(["--import-map-path", mapping, "--import-map-base-url", args.import_map_base_url])
        literal = self.domain(LITERAL_IMPORTS, encoded([data.decode("utf-8"), str(source)]))
        browser = chromium() if literal else None
        record = self.cli("trace_web_module_imports", manifest, str(args.index), *options, browser=browser)
        result = record["normalized_result"]
        basis = "caller-selected" if args.importer_url is not None else "reported-source-url"
        mapped = result["import_map"]
        if (result["source"]["sha256"] != sha(data) or result["source"]["script_index"] != args.index
                or result["manifest"]["sha256"] != self.inputs[args.manifest]
                or result["importer"] != {"basis": basis, "url": args.importer_url or entry["url"]}
                or (mapped is None) != (args.import_map_path is None)
                or (mapped and (mapped["sha256"] != self.inputs[args.import_map_path]
                                or mapped["base_url"] != args.import_map_base_url))
                or any(item["execution"] != "unknown" for item in result["imports"])):
            raise Refused("Unexpected REA module trace identity or scope")
        raw = record["raw_result"]
        if browser:
            if (result["engine"] != RESOLVER or raw["engine"] != RESOLVER or Path(raw["executable_path"]) != browser
                    or [req["resource_type"] for req in raw["requests"] if req["effect"] != "blocked"]
                    != ["document", "script"]
                    or any(req["effect"] not in {"fulfilled", "blocked"} for req in raw["requests"])):
                raise Refused("Cannot confirm local-only Chromium resolution")
        elif result["engine"] is not None or raw is not None:
            raise Refused("Unexpected resolver for non-literal imports")
        return record

    def reference(self, args):
        if args.graph:
            return json.loads(self.read(args.graph, {".json"}), object_pairs_hook=unique)
        # REA's directory importer needs O_NOFOLLOW, unavailable on Windows.
        # Commit only the explicitly read file inventory via the official graph owner.
        entries = []
        for name in sorted(args.reference):
            path = checked_relative(name)
            data = self.read(path, TYPES)
            entries.append(dict(path=path.as_posix(), kind="file", sha256=sha(data), size=len(data),
                                language="TypeScript" if path.suffix.lower() not in JS else "JavaScript",
                                classifications=["source"], content_state="hashed", limitations=[]))
        return self.domain(REFERENCE, encoded(entries))


DOMAIN = r"""
import { pathToFileURL } from 'node:url';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
const domain = name => import(pathToFileURL(join(process.argv[1], 'dist/domain', name)).href);
const input = JSON.parse(readFileSync(0,'utf8'));
"""

# Use REA's own syntax collector before the CLI could request its Chromium resolver.
LITERAL_IMPORTS = DOMAIN + r"""
const {collectWebModuleImports} = await domain('webModuleImports.js');
const syntax = collectWebModuleImports(...input);
process.stdout.write(JSON.stringify(syntax.imports.some(item => item.specifier !== null)));
"""

REFERENCE = DOMAIN + r"""
const {createHistoricalSourceGraph, historicalSourceIndexes} = await domain('referenceSourceGraph.js');
const entries = input;
const result = createHistoricalSourceGraph({
    schema:'HistoricalSourceGraph', authority:'historical-reference', root_alias:'$REFERENCE_ROOT',
    inventory_state:'partial', entries, ...historicalSourceIndexes(entries),
    relationships:[], parse_failures:[], exclusions:[], vcs:null,
    provenance:{importer:'AgentApp',importer_version:null,caller:'web-engineering'},
    limitations:['Only explicitly selected file digests. No repository, dependency or execution history.']
});
process.stdout.write(JSON.stringify(result));
"""


def analyze(task, args):
    if args.action == "wasm":
        return task.wasm(args.left, "selected.wasm")
    if args.action == "interfaces":
        return task.document("compare_wasm_interfaces", left=task.wasm(args.left, "left.wasm"),
                             right=task.wasm(args.right, "right.wasm"), scope=args.scope)
    if args.action == "captures":
        left = task.snapshot(args.left, "before.json", {".json"})
        right = task.snapshot(args.right, "after.json", {".json"})
        return task.cli("compare_web_captures", left, right)
    if args.action in {"location", "imports"}:
        return task.trace(args)
    left = task.app(args.left, args.source, "left")
    if args.action == "app":
        return left
    if args.action == "source":
        return task.document("compare_source_to_bundle", application=left, reference=task.reference(args))
    right = task.app(args.right, args.other_source or args.source, "right")
    if args.action == "versions":
        return task.document("compare_application_versions", left=left, right=right)
    return task.document("compare_javascript_export_shapes", left=left, right=right,
                         left_module_path=checked_relative(args.module).as_posix(), left_export_name=args.export,
                         right_module_path=checked_relative(args.other_module or args.module).as_posix(),
                         right_export_name=args.other_export or args.export)


def summarize(record):
    op = record["operation"]
    result = record["normalized_result"]
    report = dict(ok=True, operation=op, limitations=len(result.get("limitations", [])))
    if op == "inspect_wasm_artifact":
        report.update(validation=result["validation"], interface=result["interface"]["state"],
                      imports=len(result["imports"]), exports=len(result["exports"]), sections=len(result["sections"]),
                      runtime_execution=result["runtime_execution"], network_fetch=result["network_fetch"])
    elif op == "analyze_javascript_application":
        graph = result["graph"]
        report.update(coverage=graph["coverage"]["status"], nodes=len(graph["nodes"]), edges=len(graph["edges"]),
                      windows=result["summary"]["browser_windows"], selected=len(result["source_selection"]["requested_paths"]))
    elif op == "trace_web_source_location":
        report.update(execution=result["execution"], authenticity=result["source_authenticity"],
                      matches=[dict(state=m["state"], line=(m.get("original_position") or {}).get("line"),
                                    column=(m.get("original_position") or {}).get("column")) for m in result["matches"][:16]],
                      total=len(result["matches"]))
    elif op == "trace_web_module_imports":
        requests = (record["raw_result"] or {}).get("requests", [])
        report.update(total=len(result["imports"]), parser=result["parser"]["state"],
                      engine=result["engine"], basis=result["importer"]["basis"],
                      map_sha256=result["import_map"] and result["import_map"]["sha256"],
                      requests={k: sum(req["effect"] == k for req in requests) for k in ("fulfilled", "blocked")},
                      imports=[])
        for item in result["imports"][:32]:
            matches = item["captured_candidates"]
            report["imports"].append(dict(kind=item["kind"], state=item["resolution"]["state"],
                line=item["start"]["line"], column=item["start"]["column"], execution=item["execution"],
                matched=len(matches), candidates=[dict(index=c["script_index"], match=c["match"]) for c in matches[:8]]))
    elif op == "compare_web_captures":
        report.update(status=result["overall_status"],
                      dimensions={k: v["status"] for k, v in result["dimensions"].items()})
    else:
        coverage = result["coverage"]
        report.update(summary=result["summary"], coverage=coverage if isinstance(coverage, str) else coverage["status"])
        if op == "compare_source_to_bundle":
            report["reference"] = coverage["reference_inventory_state"]
        if op == "compare_wasm_interfaces":
            report["scope"] = result["scope"]
    return report


def arguments():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    commands = parser.add_subparsers(dest="action", required=True)
    for action in ("wasm", "interfaces", "app", "versions", "exports", "source", "captures", "location", "imports"):
        p = commands.add_parser(action, allow_abbrev=False)
        if action in {"location", "imports"}:
            p.add_argument("manifest", type=Path)
            p.add_argument("--index", type=int, required=True)
            if action == "location":
                p.add_argument("--map", type=Path, required=True)
                p.add_argument("--url", required=True)
                p.add_argument("--line", type=int, required=True)
                p.add_argument("--column", type=int, required=True)
            else:
                p.add_argument("--importer-url")
                p.add_argument("--import-map-path", type=Path)
                p.add_argument("--import-map-base-url")
            continue
        p.add_argument("left", type=Path)
        if action in {"interfaces", "versions", "exports", "captures"}:
            p.add_argument("right", type=Path)
        if action == "interfaces":
            p.add_argument("--scope", choices=("imports", "exports", "both"), required=True)
        if action in {"app", "versions", "exports", "source"}:
            p.add_argument("--source", action="append", required=True)
        if action in {"versions", "exports"}:
            p.add_argument("--other-source", action="append")
        if action == "exports":
            p.add_argument("--module", required=True)
            p.add_argument("--export", required=True)
            p.add_argument("--other-module")
            p.add_argument("--other-export")
        if action == "source":
            group = p.add_mutually_exclusive_group(required=True)
            group.add_argument("--reference", action="append")
            group.add_argument("--graph", type=Path)
    return parser.parse_args()


def main():
    args = arguments()
    _, package = dotnet.rea_runtime()
    # The official Windows worker controls are x64, including on ARM64.
    node = package.parents[2] / backend.PINS["BackendPath"] / backend.PINS["WindowsNode"]
    if node.is_relative_to(Path.cwd()):
        raise Refused("Use the private Windows runtime outside the project")
    backend.check_directory(node.parent)
    backend.check_node(node, "x64")
    with scratch(temporary_parent(node)) as folder:
        task = Analysis(node, package, folder)
        record = analyze(task, args)
        task.recheck()
        return summarize(record)


if __name__ == "__main__":
    errors = (Refused,)
    try:
        web = load(SCRIPTS / "web.py")
        shared = SCRIPTS.parents[1] / "dotnet-engineering/scripts"
        dotnet = load(shared / "dotnet.py")
        backend = load(shared / "backend.py")
        errors += (dotnet.PreparationError,)
        print(json.dumps(main()))
    except errors as exc:
        print(json.dumps(dict(ok=False, diagnostic=str(exc))))
        sys.exit(1)
    except (OSError, ValueError, KeyError, IndexError, AttributeError, TypeError, RecursionError, subprocess.SubprocessError):
        print(json.dumps(dict(ok=False, diagnostic="Check the authorized static inputs, runtime and REA limits")))
        sys.exit(1)
