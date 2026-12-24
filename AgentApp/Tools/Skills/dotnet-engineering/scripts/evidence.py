"""Collect and check managed evidence using the installed REA 7.1 tools, offline."""
import argparse
import ctypes
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile


OPERATIONS = {
    "bundle": "get_evidence_bundle",
    "compare": "compare_bundles",
    "unknowns": "list_unknowns",
    "resolve": "verify_unknown_resolution",
    "ledger": "build_reconstruction_obligation_ledger",
    "coverage": "evaluate_reconstruction_coverage",
    "verify": "verify_reconstruction",
}


class Refused(Exception):
    """Only constant diagnostics may be shown by the skill."""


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


def unique(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise Refused("Duplicate JSON keys")
    return result


def encode(data):
    return json.dumps(data, ensure_ascii=False, allow_nan=False, separators=(",", ":")).encode("utf-8")


class Inputs:
    """Remember the exact local snapshots used by REA until publication."""
    def __init__(self):
        self.sources = {}

    def read(self, relative, *, assembly=False):
        path = dotnet.data_path(relative, {".dll", ".exe"} if assembly else {".json"})
        backend.check_directory(path.parent)
        limit = dotnet.ASSEMBLY_LIMIT if assembly else dotnet.DOCUMENT_LIMIT
        data = dotnet.read_input(path, limit)
        digest = hashlib.sha256(data).digest()
        if self.sources.setdefault(path, digest) != digest:
            raise Refused("Input changed during verification")
        return data

    def document(self, relative, snapshot=None):
        data = self.read(relative)
        doc = json.loads(data.decode("utf-8"), object_pairs_hook=unique)
        if not isinstance(doc, dict):
            raise Refused("Expected a JSON object")
        if snapshot:
            snapshot.write_bytes(data)
        return doc

    def publish(self, relative, payload):
        for path, digest in self.sources.items():
            backend.check_directory(path.parent)
            if hashlib.sha256(dotnet.read_input(path, dotnet.ASSEMBLY_LIMIT)).digest() != digest:
                raise Refused("Input changed during verification")
        target = output_path(relative)
        with tempfile.TemporaryDirectory(dir=target.parent, prefix=".evidence-") as pending:
            candidate = Path(pending) / "record.json"
            candidate.write_bytes(payload)
            candidate.rename(output_path(relative))  # On Windows rename cannot overwrite a racing writer.


def output_path(relative):
    path = dotnet.data_path(relative, {".json"}, new=True)
    backend.check_directory(path.parent)
    return path


def arguments():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    commands = parser.add_subparsers(dest="action", required=True)
    for name in OPERATIONS:
        command = commands.add_parser(name, allow_abbrev=False)
        if name == "bundle":
            command.add_argument("assembly")
            command.add_argument("--candidate")
        else:
            command.add_argument("bundle")
            if name == "compare":
                command.add_argument("other")
                command.add_argument("--request")
            elif name != "unknowns":
                command.add_argument("--request", required=name != "ledger")
        command.add_argument("--output", required=True)
    return parser.parse_args()


def retained(record):
    return dict(kind="retained-evidence", evidence_id=record["evidence_id"])


def inspect(service, snapshot, data):
    snapshot.write_bytes(data)
    digest = hashlib.sha256(data).hexdigest()
    return service.evidence("inspect_artifact", digest, path=str(snapshot))


def bundle(service, args, inputs, files):
    source = files / "library.dll"
    left = inspect(service, source, inputs.read(args.assembly, assembly=True))
    digest = left["subject"]["identity"]["sha256"]
    options = dict(path=str(source), max_snapshot_bytes=dotnet.ASSEMBLY_LIMIT,
                   max_metadata_representation_bytes=16777216)
    artifact = service.evidence("inspect_managed_artifact", digest, detail="complete", **options)
    members = service.evidence("inspect_managed_members", digest, detail="complete", **options)
    boundaries = service.evidence("inspect_managed_native_boundaries", digest, **options)
    service.evidence("project_managed_application_graph", digest, managed_artifact=retained(artifact),
                     managed_members=retained(members), managed_native_boundaries=retained(boundaries))
    if args.candidate:
        right = inspect(service, files / "candidate.dll", inputs.read(args.candidate, assembly=True))
        service.evidence("compare_artifacts", left=retained(left), right=retained(right))
    return service.call("get_evidence_bundle", detail="complete")["result"]


def require_keys(value, *keys):
    if not isinstance(value, dict) or set(value) != set(keys):
        raise Refused("Use the documented REA request fields without alternate sources")


def session_operation(service, args, inputs, files):
    if args.action == "bundle":
        return bundle(service, args, inputs, files)
    left = files / "left.json"
    inputs.document(args.bundle, left)
    if args.action == "compare":
        right = files / "right.json"
        inputs.document(args.other, right)
        pairs = inputs.document(args.request) if args.request else dict(record_pairs=[])
        require_keys(pairs, "record_pairs")
        return service.evidence("compare_bundles", left_bundle_path=str(left), right_bundle_path=str(right),
                                record_pairs=pairs["record_pairs"])
    # Unknowns and verification refer to the current immutable REA session.
    # Restore the original authenticated bundle, never just the selected records.
    service.call("import_evidence_bundle", path=str(left))
    if args.action == "unknowns":
        return service.call("list_unknowns")["result"]
    request = inputs.document(args.request)
    if args.action == "resolve":
        require_keys(request, "unknown_id")
        return service.call("verify_unknown_resolution", unknown_id=request["unknown_id"])["result"]
    require_keys(request, "specification")
    return service.evidence("verify_reconstruction", specification=request["specification"])


def document_operation(args, inputs, home, env):
    # These official CLI commands validate the complete inline bundle themselves.
    # Even a small bundle exceeds the default MCP argument element budget.
    original = inputs.document(args.bundle)
    if args.action == "ledger":
        request = (inputs.document(args.request) if args.request else
                   dict(reviewed_obligations=[], manifest=dict(bindings=[], contradictions=[])))
        require_keys(request, "reviewed_obligations", "manifest")
        request["evidence_bundle"] = original
    else:
        request = inputs.document(args.request)
        require_keys(request, "coverage", "boundary_id")
        coverage = request["coverage"]
        if not isinstance(coverage, dict) or "evidence_bundle" in coverage:
            raise Refused("Supply coverage separately from the source bundle")
        coverage["evidence_bundle"] = original
    path = home / "request.json"
    path.write_bytes(encode(request))
    operation = OPERATIONS[args.action]
    command = [*dotnet.rea_command(home), operation.replace("_", "-"), path, "--json", "--no-retain"]
    result = json.loads(dotnet.capture_rea(command, home, env))
    if args.action == "ledger":
        if result["operation"] != operation or result["evidence_format"] != 2:
            raise Refused("Expected complete REA ledger evidence")
    elif result["boundary_id"] != request["boundary_id"]:
        raise Refused("Unexpected REA boundary")
    return result


def summary(action, result):
    if action == "bundle":
        return dict(records=len(result["records"]))
    if action == "unknowns":
        return dict(total=result["total"])
    if action == "resolve":
        return dict(valid=result["valid"], truthVerified=result["truthVerified"])
    facts = result if action == "coverage" else result["normalized_result"]
    return dict(status=facts["status"])


def private_parent(runtime):
    value = ctypes.create_unicode_buffer(32768)
    n = ctypes.windll.kernel32.GetTempPathW(len(value), value)
    folder = Path(value.value)
    if (not 0 < n < len(value) or len(folder.drive) != 2 or not folder.is_absolute()
            or ctypes.windll.kernel32.GetDriveTypeW(folder.anchor) != 3
            or folder.is_relative_to(dotnet.ROOT) or folder.is_relative_to(runtime)):
        raise Refused("A separate local temporary directory is required")
    backend.check_directory(folder)
    return folder


def main():
    args = arguments()
    inputs = Inputs()
    output_path(args.output)
    operation = OPERATIONS[args.action]
    with tempfile.TemporaryDirectory(dir=private_parent(Path(__file__).resolve().parents[3]), prefix="rea-") as temp:
        home, files = Path(temp) / "home", Path(temp) / "files"
        home.mkdir()
        files.mkdir()
        env = dotnet.inspection_environment(str(home))
        if args.action in ("ledger", "coverage"):
            result = document_operation(args, inputs, home, env)
        else:
            allowed = {operation}
            if args.action == "bundle":
                allowed.update(("inspect_artifact", "inspect_managed_artifact", "inspect_managed_members",
                                "inspect_managed_native_boundaries", "project_managed_application_graph"))
                if args.candidate:
                    allowed.add("compare_artifacts")
            elif args.action != "compare":
                allowed.add("import_evidence_bundle")
            node, package = dotnet.rea_runtime()
            env["REA_MCP_TOOL_FAMILIES"] = "session,artifact,managed"
            with rea_mcp.Service(node, package, files, home, env=env, allowed=allowed) as service:
                result = session_operation(service, args, inputs, files)
        details = summary(args.action, result)
        payload = encode(result)
        if len(payload) > dotnet.DOCUMENT_LIMIT:
            raise Refused("Complete REA document exceeds the local evidence limit")
    inputs.publish(args.output, payload)
    return dict(ok=True, operation=operation, bytes=len(payload), **details)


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
        print(json.dumps(dict(ok=False, error="Check the local inputs, REA installation and evidence format")))
        sys.exit(1)
