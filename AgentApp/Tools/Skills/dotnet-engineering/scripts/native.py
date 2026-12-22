"""Prepare REA records for selected P/Invoke declarations of an authorized Windows DLL."""
import argparse
import ctypes
from hashlib import sha256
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
import threading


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


def encode(value):
    return json.dumps(value, ensure_ascii=False, allow_nan=False, separators=(",", ":")).encode("utf-8")


class Service:
    """One private stdio session. No caller-supplied RPC, executable, provider or options."""
    def __init__(self, package, tools, files, home):
        windows = str(dotnet.WINDOWS)
        java = tools / "jdk"
        env = dotnet.inspection_environment(str(home))
        env.update(TMPDIR=str(home), SystemDrive=dotnet.WINDOWS.drive,
                   ComSpec=str(dotnet.WINDOWS / "System32/cmd.exe"),
                   PATH=os.pathsep.join([str(java / "bin"), str(dotnet.WINDOWS / "System32"), windows]),
                   JAVA_HOME=str(java), GHIDRA_INSTALL_DIR=str(tools / "ghidra"),
                   REA_MCP_TOOL_FAMILIES="session,managed,native,enhanced")
        command = [tools / "node.exe", "--permission", "--allow-addons", "--allow-child-process",
                   *(f"--allow-fs-read={root}" for root in (package, files, tools, home)),
                   f"--allow-fs-write={home}", "--no-global-search-paths",
                   "--disallow-code-generation-from-strings", "--max-old-space-size=384",
                   package / "scripts/rea.mjs", "mcp"]
        self.seq = 0
        self.process = subprocess.Popen(command, cwd=home, env=env, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                        creationflags=subprocess.CREATE_NO_WINDOW)
        # REA owns the headless process tree in its Windows Job Object.
        self.deadline = threading.Timer(480, self.process.kill)
        self.deadline.start()

    def close(self):
        try:
            self.process.stdin.close()
            self.process.wait(timeout=10)
        finally:
            if self.process.poll() is None:
                self.process.kill()
                self.process.wait()
            self.deadline.cancel()
            self.process.stdout.close()
        if self.process.returncode:
            raise Refused("The isolated REA service did not close normally")

    def request(self, method, params, notify=False):
        self.seq += 1
        packet = dict(jsonrpc="2.0", method=method, params=params)
        if not notify:
            packet["id"] = self.seq
        self.process.stdin.write(encode(packet) + b"\n")
        self.process.stdin.flush()
        if notify:
            return
        remaining = 16 * 1024 * 1024
        while remaining:
            line = self.process.stdout.readline(remaining)
            if not line.endswith(b"\n"):
                raise Refused("REA stopped or exceeded the response limit")
            remaining -= len(line)
            reply = json.loads(line)
            if reply["jsonrpc"] != "2.0":
                raise Refused("Unexpected REA protocol")
            if "id" not in reply and reply.get("method", "").startswith("notifications/"):
                continue
            if reply.get("id") != self.seq or "error" in reply:
                raise Refused("REA rejected the request")
            return reply["result"]
        raise Refused("REA response limit exceeded")

    def initialize(self):
        hello = self.request("initialize", dict(protocolVersion="2025-06-18", capabilities={},
                             clientInfo=dict(name="AgentApp", version="1.0")))
        if (hello["protocolVersion"] != "2025-06-18" or hello["serverInfo"]["name"] != "rea"
                or hello["serverInfo"]["version"] != "7.1.0"):
            raise Refused("Expected the packaged REA 7.1.0 service")
        self.request("notifications/initialized", {}, True)

    def call(self, tool, **arguments):
        reply = self.request("tools/call", dict(name=tool, arguments=arguments))
        if reply.get("isError"):
            raise Refused(f"REA rejected {tool}. Check the static input and backend requirements")
        return reply["structuredContent"]

    def evidence(self, operation, digest=None, **arguments):
        record = self.call(operation, **arguments)
        if (record["operation"] != operation or record["evidence_format"] != 2
                or not re.fullmatch("ev_[a-f0-9]{64}", record["evidence_id"])):
            raise Refused("Expected complete REA Evidence")
        if digest is not None:
            subject = record["subject"]["identity"]
            if subject["kind"] != "file" or subject["sha256"] != digest:
                raise Refused("Unexpected file identity in REA Evidence")
        return record


def retained(record):
    return {"kind": "retained-evidence", "evidence_id": record["evidence_id"]}


def entry_number(value):
    if not isinstance(value, str) or not re.fullmatch(r"(?:0[xX])?[a-fA-F0-9]{1,16}", value):
        raise Refused("Invalid PE export identity")
    return int(value, 16)


def collect(service, assembly, managed_hash, library, native_hash, names):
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
    for name in names:
        if name not in declared or not direct.get(name):
            raise Refused("Select an exact P/Invoke name directly exported by the specified DLL")
        selected.setdefault(direct[name], name)
    # Export inventory authorizes the selection. Only the provider's own
    # complete observations can be submitted as verification material.
    records, encoded = [], []
    total = len(b'{"native_observations":[]}')
    service.call("open_binary", path=str(library), provider_id="ghidra")
    try:
        for entry, name in selected.items():
            record = service.evidence("analyze_function", native_hash, procedure=name, detail="complete")
            procedure = record["normalized_result"]["procedure"]
            if (record["provider"]["id"] != "ghidra" or direct.get(procedure["name"]) != entry
                    or entry_number(procedure["address"]) != entry):
                raise Refused("The selected export could not be confirmed by Ghidra")
            raw = encode(record)
            total += len(raw) + bool(records)
            if total > dotnet.DOCUMENT_LIMIT:
                raise Refused("Select fewer exports per document to fit the 4 MiB limit")
            records.append(record)
            encoded.append(raw)
        verification = service.evidence("verify_managed_native_boundaries",
                                        managed_boundaries=retained(boundaries),
                                        native_observations=[retained(item) for item in records])
    finally:
        service.call("close_binary")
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
    payload = b'{"native_observations":[' + b",".join(encoded) + b"]}"
    return payload, dict(selected=len(names), accepted=len(records), coverage=coverage,
                         **{k: counts[k] for k in fields})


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


def prepare(args, package, installed):
    names = args.export
    if (not 1 <= len(names) <= 256 or len(set(names)) != len(names)
            or any(len(x) > 256 or not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*(?:@[0-9]+)?", x) for x in names)):
        raise Refused("Specify distinct C export names using --export")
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
        stage(installed, tools)
        home.mkdir()
        files.mkdir()
        assembly, library = files / "assembly.bin", files / right.name
        assembly.write_bytes(managed)
        library.write_bytes(native)
        service = Service(package, tools, files, home)
        try:
            service.initialize()
            payload, summary = collect(service, assembly, sha256(managed).hexdigest(),
                                       library, sha256(native).hexdigest(), names)
        finally:
            service.close()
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
    args = parser.parse_args()
    _, package = dotnet.rea_runtime()
    installed = package.parents[2] / "rea-windows"
    if installed.is_relative_to(dotnet.ROOT) or dotnet.ROOT.is_relative_to(installed):
        raise Refused("The Windows backend must be outside the project")
    if args.action == "probe":
        backend.verify(installed)
        return dict(ok=True, installed=True, provider="ghidra", version="12.2", jdk=25, node="x64")
    return prepare(args, package, installed)


if __name__ == "__main__":
    preparation_error = Refused
    try:
        dotnet = sibling("dotnet")
        preparation_error = dotnet.PreparationError
        backend = sibling("backend")
        print(json.dumps(main()))
    except (Refused, preparation_error) as exc:
        print(json.dumps(dict(ok=False, error=str(exc))))
        sys.exit(1)
    except (OSError, ValueError, TypeError, KeyError, AttributeError, RecursionError, subprocess.SubprocessError):
        print(json.dumps(dict(ok=False, error="Check the local files, verified REA and Windows backend packages")))
        sys.exit(1)
