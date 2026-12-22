"""Prepare REA records for selected P/Invoke declarations of an authorized Windows DLL."""
import argparse
import ctypes
from hashlib import file_digest, sha256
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


class Refused(Exception):
    """Diagnostics never include paths, provider output or caller-controlled strings."""


def sibling(name):
    path = Path(__file__).resolve().with_name(name + ".py")
    info = path.lstat()
    if (path.is_relative_to(Path.cwd().resolve()) or not stat.S_ISREG(info.st_mode)
            or info.st_nlink != 1 or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise Refused("Use the installed skill outside the project")
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def private_parent(project, runtime):
    # Do not let tempfile probe the project (including a fallback to cwd).
    value = ctypes.create_unicode_buffer(32768)
    n = ctypes.windll.kernel32.GetTempPathW(len(value), value)
    folder = Path(value.value)
    if (not 0 < n < len(value) or not folder.is_absolute() or len(folder.drive) != 2
            or ctypes.windll.kernel32.GetDriveTypeW(folder.anchor) != 3
            or folder.is_relative_to(project) or folder.is_relative_to(runtime)):
        raise Refused("A separate local temporary directory is required")
    backend.check_directory(folder)
    return folder


def stage(source, destination):
    # Ghidra creates .sla.lock files in its installation. Verify the complete
    # private copy before launching anything, including Node and the JVM.
    backend.check_directory(source)
    pending = [source]
    count = size = 0
    while pending:
        folder = pending.pop()
        backend.check_directory(folder)
        target = destination / folder.relative_to(source)
        target.mkdir()
        for child in folder.iterdir():
            count += 1
            info = child.lstat()
            size += info.st_size
            if (count > 8192 or size > 3 * 1024**3
                    or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
                raise Refused("Invalid Windows backend layout")
            if stat.S_ISDIR(info.st_mode):
                pending.append(child)
            else:
                with backend.checked_file(child) as src, (target / child.name).open("xb") as dst:
                    shutil.copyfileobj(src, dst, 1024 * 1024)
    backend.verify(destination)
    # The pinned tree includes Node. Never launch a Windows image from the
    # disposable tree: the image can remain mapped after the worker exits.
    (destination / "node.exe").unlink()
    return source / "node.exe"


def encode(value):
    return json.dumps(value, ensure_ascii=False, allow_nan=False, separators=(",", ":")).encode("utf-8")


def service_for(package, node, tools, files, home):
    if node != package.parents[2] / "rea-windows/node.exe":
        raise Refused("Expected the packaged Windows Node runtime")
    backend.check_directory(node.parent)
    with backend.checked_file(node) as stream:
        if file_digest(stream, "sha256").hexdigest() != dotnet.NODE_HASHES["amd64"]:
            raise Refused("Restore the verified Windows Node runtime")
    java = tools / "jdk"
    env = dotnet.inspection_environment(str(home))
    env.update(TMPDIR=str(home), SystemDrive=dotnet.WINDOWS.drive,
               ComSpec=str(dotnet.WINDOWS / "System32/cmd.exe"),
               PATH=os.pathsep.join([str(java / "bin"), str(dotnet.WINDOWS / "System32"), str(dotnet.WINDOWS)]),
               JAVA_HOME=str(java), GHIDRA_INSTALL_DIR=str(tools / "ghidra"),
               REA_MCP_TOOL_FAMILIES="session,managed,native,enhanced")
    allowed = {"inspect_managed_native_boundaries", "inspect_native_exports", "open_binary",
               "analyze_function", "verify_managed_native_boundaries", "close_binary"}
    return rea_mcp.Service(node, package, files, home, env=env, allowed=allowed, backend=tools)


def retained(record):
    return {"kind": "retained-evidence", "evidence_id": record["evidence_id"]}


def entry_number(value):
    if not isinstance(value, str) or not re.fullmatch(r"(?:0[xX])?[a-fA-F0-9]{1,16}", value):
        raise Refused("Invalid PE export identity")
    return int(value, 16)


def collect(service, assembly, managed_hash, library, native_hash, names, *, emit=None, batch_size=256):
    boundaries = service.evidence("inspect_managed_native_boundaries", managed_hash, path=str(assembly))
    source = boundaries["normalized_result"]
    exports = service.evidence("inspect_native_exports", native_hash, path=str(library), detail="complete")
    inventory = exports["normalized_result"]
    if (source["artifact"]["sha256"] != managed_hash or source["coverage"]["state"] != "complete"
            or inventory["artifact"]["sha256"] != native_hash or inventory["format"] != "pe"
            or inventory["coverage"]["status"] != "complete"):
        raise Refused("Complete PE exports and managed declarations are required")
    scopes = {library.name.casefold(), library.stem.casefold()}
    declared = {item["import_name"] for item in source["pinvoke_imports"]
                if (item["import_scope_name"] or "").casefold() in scopes}
    # Linked aliases can share one entry. Never relabel the provider's record
    # or count a second name as verified merely because the entry is shared.
    direct = {}
    for row in inventory["exports"]:
        if row["name"] is not None:
            if row["name"] in direct:
                raise Refused("Ambiguous PE export name")
            direct[row["name"]] = entry_number(row["address"]) if row["forwarder"] is None else None
    selected = {}
    for index, name in enumerate(names, 1):
        if name not in declared or not direct.get(name):
            raise Refused("Select an exact P/Invoke name directly exported by the specified DLL")
        selected.setdefault(direct[name], []).append(index)
    # Export inventory authorizes the selection. Only the provider's own
    # complete observations can be submitted as verification material.
    records, encoded, positions = [], [], []
    overhead = len(b'{"native_observations":[]}')
    size = overhead

    def finish():
        summary, receipt = verify(service, boundaries, managed_hash, records)
        payload = b'{"native_observations":[' + b",".join(encoded) + b"]}"
        summary["selected"] = len(positions)
        if emit is not None:
            emit(payload, summary, receipt, sorted(positions))
        return payload, summary

    service.call("open_binary", path=str(library), provider_id="ghidra")
    try:
        for entry, indexes in selected.items():
            name = names[indexes[0] - 1]
            record = service.evidence("analyze_function", native_hash, procedure=name, detail="complete")
            procedure = record["normalized_result"]["procedure"]
            if (record["provider"]["id"] != "ghidra" or direct.get(procedure["name"]) != entry
                    or entry_number(procedure["address"]) != entry):
                raise Refused("The selected export could not be confirmed by Ghidra")
            raw = encode(record)
            if len(raw) + overhead > dotnet.DOCUMENT_LIMIT:
                raise Refused("One evidence record exceeds the 4 MiB document limit")
            if records and (len(records) >= batch_size or size + 1 + len(raw) > dotnet.DOCUMENT_LIMIT):
                if emit is None:
                    raise Refused("Select fewer exports per document to fit the 4 MiB limit")
                finish()
                records.clear()
                encoded.clear()
                positions.clear()
                size = overhead
            size += len(raw) + bool(records)
            positions.extend(indexes)
            records.append(record)
            encoded.append(raw)
        return finish()
    finally:
        service.call("close_binary")


def verify(service, boundaries, managed_hash, records):
    verification = service.evidence("verify_managed_native_boundaries",
                                    managed_boundaries=retained(boundaries),
                                    native_observations=[retained(item) for item in records])
    result, params = verification["normalized_result"], verification["parameters"]
    if (params["managed_boundaries_evidence_id"] != boundaries["evidence_id"]
            or params["native_evidence_ids"] != [r["evidence_id"] for r in records]
            or result["managed_boundary"]["artifact_sha256"] != managed_hash
            or result["managed_boundary"]["evidence_id"] != boundaries["evidence_id"]
            or result["native_observations"]["accepted"] != len(records)
            or result["native_observations"]["unsupported"] != 0):
        raise Refused("Incomplete or unrelated managed verification")
    counts = result["summary"]
    fields = ("verified", "inferred", "unresolved", "contradicted", "native_body_unresolved")
    coverage = result["coverage"]["status"]
    if (coverage not in ("partial", "unknown", "complete-within-inputs")
            or not all(type(counts[k]) is int and counts[k] >= 0 for k in fields)):
        raise Refused("Unexpected verification statistics")
    return dict(accepted=len(records), coverage=coverage, **{k: counts[k] for k in fields}), verification["evidence_id"]


def publish(output, relative, payload):
    # Only the publication file is on the destination volume. The engine,
    # copies, caches and scratch directories never enter the project.
    backend.check_directory(output.parent)
    with tempfile.NamedTemporaryFile(dir=output.parent, prefix=".rea-", delete=False) as pending:
        candidate = Path(pending.name)
        identity = os.fstat(pending.fileno())
    try:
        with candidate.open("r+b") as stream:
            if not os.path.samestat(os.fstat(stream.fileno()), identity):
                raise Refused("Publication file changed")
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        backend.check_directory(output.parent)
        if not os.path.samestat(dotnet.standalone(candidate), identity):
            raise Refused("Publication file changed")
        candidate.rename(dotnet.data_path(relative, {".json"}, new=True))  # Windows no-replace.
    finally:
        if os.path.lexists(candidate) and os.path.samestat(candidate.lstat(), identity):
            candidate.unlink()


def check_names(names, maximum):
    if (not isinstance(names, list) or not 1 <= len(names) <= maximum
            or any(not isinstance(x, str) or len(x) > 256
                   or not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*(?:@[0-9]+)?", x) for x in names)
            or len(set(names)) != len(names)):
        raise Refused("Specify distinct C export names using --export")


def prepare(args, package, installed):
    names = args.export
    check_names(names, 256)
    left = dotnet.data_path(args.assembly, {".dll", ".exe"})
    right = dotnet.data_path(args.library, {".dll"})
    output = dotnet.data_path(args.output, {".json"}, new=True)
    for path in (left, right, output):
        backend.check_directory(path.parent)
    managed, native = (dotnet.read_input(p, dotnet.ASSEMBLY_LIMIT) for p in (left, right))
    parent = private_parent(dotnet.ROOT, installed.parent)
    with tempfile.TemporaryDirectory(dir=parent, prefix="rea-") as temp:
        root = Path(temp)
        tools, files, home = root / "bin", root / "input", root / "home"
        node = stage(installed, tools)
        home.mkdir()
        files.mkdir()
        assembly, library = files / "assembly.bin", files / right.name
        assembly.write_bytes(managed)
        library.write_bytes(native)
        with service_for(package, node, tools, files, home) as service:
            payload, summary = collect(service, assembly, sha256(managed).hexdigest(),
                                       library, sha256(native).hexdigest(), names)
    if len(payload) > dotnet.DOCUMENT_LIMIT:
        raise Refused("Select fewer exports per document to fit the 4 MiB limit")
    if any(dotnet.read_input(p, dotnet.ASSEMBLY_LIMIT) != data for p, data in ((left, managed), (right, native))):
        raise Refused("Input changed during verification")
    publish(output, args.output, payload)
    return dict(ok=True, operation="verify_managed_native_boundaries", bytes=len(payload), **summary)


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    sub = parser.add_subparsers(dest="action", required=True)
    sub.add_parser("probe", allow_abbrev=False)
    action = sub.add_parser("prepare", allow_abbrev=False)
    action.add_argument("assembly")
    action.add_argument("--library", required=True)
    action.add_argument("--export", action="append", required=True)
    action.add_argument("--output", required=True)
    batch = sub.add_parser("prepare-batch", allow_abbrev=False)
    batch.add_argument("manifest")
    batch.add_argument("--output", required=True)
    batch.add_argument("--batch-size", type=int, default=16)
    args = parser.parse_args()
    if args.action == "prepare-batch":
        worker = sibling("batch")
        plan = worker.inputs(sys.modules[__name__], args)
    _, package = dotnet.rea_runtime()
    installed = package.parents[2] / "rea-windows"
    if installed.is_relative_to(dotnet.ROOT) or dotnet.ROOT.is_relative_to(installed):
        raise Refused("The Windows backend must be outside the project")
    if args.action == "probe":
        backend.verify(installed)
        return dict(ok=True, installed=True, provider="ghidra", version="12.2", jdk=25, node="x64")
    if args.action == "prepare-batch":
        return worker.prepare(sys.modules[__name__], args, package, installed, plan)
    return prepare(args, package, installed)


if __name__ == "__main__":
    errors = (Refused,)
    try:
        dotnet = sibling("dotnet")
        backend = sibling("backend")
        rea_mcp = sibling("rea_mcp")
        errors += (dotnet.PreparationError, rea_mcp.Refused)
        print(json.dumps(main()))
    except errors as exc:
        print(json.dumps(dict(ok=False, error=str(exc))))
        sys.exit(1)
    except (OSError, ValueError, TypeError, KeyError, AttributeError, RecursionError, subprocess.SubprocessError):
        print(json.dumps(dict(ok=False, error="Check the local files, verified REA and Windows backend packages")))
        sys.exit(1)
