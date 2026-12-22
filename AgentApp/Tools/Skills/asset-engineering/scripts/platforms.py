"""Offline platform metadata from the installed REA service. Run in the project root."""
import argparse
import ctypes
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile


SKILLS = Path(__file__).resolve().parents[2]
LIMIT = 32 << 20
APKTOOL_SHA256 = "dbf930b076c6b9be08d57c449cacefc3bdd6b71ebd59b3066fc0e1f5b14f9423"
JADX_SHA256 = "4b9a01c23845c123c217840182d2b5f2c26a7ca20dec3d08810b310fc80a2372"
OPERATIONS = {
    "sqlite": "inspect_sqlite_database", "interface": "decode_interface_builder",
    "apktool": "inspect_apktool_client", "android": "inspect_android_package",
    "plist": "inspect_plist", "assets": "inspect_asset_catalog",
}
# REA 7.1 exposes these only on macOS. No alternative decoder is selected.
UNAVAILABLE = {
    "plist": "REA requires macOS plutil for property list inspection",
    "assets": "REA requires macOS assetutil for asset catalogs",
}


class Unsupported(Exception):
    pass


def installed(name):
    root = Path.cwd().resolve()
    path = SKILLS / "dotnet-engineering/scripts" / (name + ".py")
    if (SKILLS.name != "AgentSkills" or path.is_relative_to(root) or root.is_relative_to(SKILLS)
            or path.resolve(strict=True) != path):
        raise Unsupported("Use the installed skills outside the project")
    for item in (*path.parents, path):
        if item.lstat().st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise Unsupported("Linked skill directories are not supported")
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
        raise Unsupported("Missing isolated REA client")
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def private_parent(runtime):
    value = ctypes.create_unicode_buffer(32768)
    size = ctypes.windll.kernel32.GetTempPathW(len(value), value)
    parent = Path(value.value)
    if (not 0 < size < len(value) or ctypes.windll.kernel32.GetDriveTypeW(parent.anchor) != 3
            or any(parent.is_relative_to(path) for path in (dotnet.ROOT, runtime, SKILLS.parent))):
        raise Unsupported("A separate local temporary directory is required")
    backend.check_directory(parent)
    return parent


def jar(name, expected, files):
    tool = SKILLS.parent / "EngineeringTools" / name / (name + ".jar")
    if tool.is_relative_to(dotnet.ROOT):
        raise Unsupported("Use the installed engineering tools outside the project")
    backend.check_directory(tool.parent)
    content = dotnet.read_input(tool, 64 << 20)
    if hashlib.sha256(content).hexdigest() != expected:
        raise Unsupported("Engineering tool package digest mismatch")
    snapshot = files / tool.name
    snapshot.write_bytes(content)
    return snapshot


def windows_backend(runtime):
    tools = runtime / "rea-windows"
    if tools.is_relative_to(dotnet.ROOT) or dotnet.ROOT.is_relative_to(tools):
        raise Unsupported("The Windows backend must be outside the project")
    return tools


def sqlite_node(runtime):
    # The official SQLite worker runs under REA Windows native process controls.
    # REA 7.1 ships that addon only for x64, including on an ARM64 desktop.
    tools = windows_backend(runtime)
    backend.check_directory(tools)
    executable = tools / "node.exe"
    with backend.checked_file(executable) as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != dotnet.NODE_HASHES["amd64"]:
            raise ValueError
    return executable


def java_backend(runtime, action, home, files, env):
    tools = windows_backend(runtime)
    backend.verify(tools)
    env["JAVA_HOME"] = str(tools / "jdk")
    if action in ("android", "probe"):
        jadx = jar("jadx", JADX_SHA256, files)
        if action == "android":
            env.update(REA_JADX_MCP_JAR=str(jadx), REA_JADX_HEAP_MIB="1024", REA_JADX_ACTIVE_PROCESSOR_COUNT="2")
            return tools
    snapshot = jar("apktool", APKTOOL_SHA256, files)
    # The upstream client accepts a launcher. It gets no project input or caller arguments.
    launcher = home / "version.cmd"
    launcher.write_bytes(
        b'@echo off\r\nsetlocal DisableDelayedExpansion\r\n'
        b'if not "%~1"=="--version" exit /b 2\r\n'
        b'"%JAVA_HOME%\\bin\\java.exe" -XX:-UsePerfData -jar "%APKTOOL_FILE%" --version\r\n')
    env.update(REA_APKTOOL_COMMAND=str(launcher), APKTOOL_FILE=str(snapshot),
               ComSpec=str(dotnet.WINDOWS / "System32/cmd.exe"))
    return tools


def android_summary(service, operation, snapshot, digest):
    # Native detail=summary returns an inspect_analysis_view linked to retained package evidence.
    record = service.call(operation, path=str(snapshot), detail="summary")
    view = record["normalized_result"]
    identity = record["subject"]["identity"]
    summary = view["summary"]
    if (record["operation"] != "inspect_analysis_view" or record["evidence_format"] != 2
            or not re.fullmatch(r"ev_[a-f0-9]{64}", record["evidence_id"])
            or view["parent_operation"] != operation or view["kind"] != "summary"
            or not re.fullmatch(r"[a-f0-9]{64}", view["parent_digest"])
            or view["parent_evidence_id"] != "ev_" + view["parent_digest"]
            or identity["kind"] != "file" or identity["sha256"] != digest or view["artifact"]["sha256"] != digest
            or view["coverage"]["status"] != "complete-within-view"
            or summary["engine"]["artifact_sha256"] != JADX_SHA256
            or summary["manifest"]["status"] != "complete" or summary["components"]["status"] != "complete"
            or summary["signature_verification"] != "not_performed"):
        raise ValueError
    return dict(classes=summary["class_count"], resources=summary["resource_count"],
                permissions=len(summary["permissions"]), components=summary["components"]["matching_components"],
                signature_verification="not_performed")


def database(value, files):
    path = dotnet.data_path(value, {".db", ".sqlite", ".sqlite3"})
    backend.check_directory(path.parent)

    def standalone():
        if any(os.path.lexists(str(path) + suffix) for suffix in ("-wal", "-shm", "-journal")):
            raise Unsupported("Provide a closed standalone SQLite export without sidecars")

    standalone()
    content = dotnet.read_input(path, LIMIT)
    standalone()
    snapshot = files / "source.db"
    snapshot.write_bytes(content)
    return snapshot, hashlib.sha256(content).hexdigest()


def bundle(value, files):
    source = dotnet.data_path(value, {".app"})
    backend.check_directory(source)
    output = files / "Input.app"
    pending, remaining, visited = [source], LIMIT, 0
    # Never copy bundle executables, unrelated resources or linked files. Preserve resource layout.
    while pending:
        folder = pending.pop()
        before = folder.lstat()
        backend.check_directory(folder)
        for item in folder.iterdir():
            visited += 1
            info = item.lstat()
            relative = item.relative_to(source)
            if (visited > 4096 or len(relative.parts) > 16
                    or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
                raise ValueError
            if stat.S_ISDIR(info.st_mode):
                pending.append(item)
            elif (item.name.lower() == "info.plist" or item.suffix.lower() == ".nib"):
                original = dotnet.data_path(str(item.relative_to(dotnet.ROOT)), {".plist", ".nib"})
                data = dotnet.read_input(original, remaining)
                remaining -= len(data)
                dest = output / relative
                dest.parent.mkdir(parents=True, exist_ok=True)
                with dest.open("xb") as stream:
                    stream.write(data)
        after = folder.lstat()
        if not os.path.samestat(before, after) or before.st_mtime_ns != after.st_mtime_ns:
            raise ValueError
    return output


def collect(action, value, directory, node, package):
    files, home = directory / "input", directory / "home"
    files.mkdir()
    home.mkdir()
    env = dotnet.inspection_environment(str(home))
    env.update(TMPDIR=str(home), REA_MCP_TOOL_FAMILIES="session,artifact,apktool,android")
    operation = OPERATIONS["apktool" if action == "probe" else action]
    allowed = {operation}
    worker = None
    if action in ("apktool", "android", "probe"):
        if action == "android":
            apk = dotnet.data_path(value, {".apk"})
            backend.check_directory(apk.parent)
            content = dotnet.read_input(apk, LIMIT)
            snapshot = files / "Input.apk"
            snapshot.write_bytes(content)
            digest = hashlib.sha256(content).hexdigest()
        try:
            tools = java_backend(package.parents[2], action, home, files, env)
        except (ValueError, OSError):
            raise Unsupported("Check the verified x64 Node, JDK 25 and packaged Android tools") from None
        node, worker = tools / "node.exe", tools
    elif action == "sqlite":
        snapshot, digest = database(value, files)
        try:
            node = sqlite_node(package.parents[2])
        except (OSError, ValueError):
            raise Unsupported("SQLite requires the verified x64 Node for REA Windows native controls") from None
        worker = home
    elif action == "interface":
        snapshot = bundle(value, files)
        allowed.add("open_bundle_resources")
    else:
        raise Unsupported(UNAVAILABLE[action])
    with rea_mcp.Service(node, package, files, home, env=env, allowed=allowed, backend=worker) as service:
        if action == "android":
            return android_summary(service, operation, snapshot, digest)
        if action == "sqlite":
            result = service.evidence(operation, digest, path=str(snapshot),
                                      schema_scope="inventory")["normalized_result"]
            schema = result["schema"]
            if (result["rows"] is not None or result["wal"] is not None
                    or result["artifact"]["sha256"] != digest or schema["scope"] != "inventory"
                    or schema["completeness"] != "complete"):
                raise ValueError
            return {key: len(schema[key]) for key in ("tables", "indexes", "views", "triggers")}
        if action == "interface":
            context = service.call("open_bundle_resources", path=str(snapshot))["result"]
            result = service.evidence(operation)["normalized_result"]
            if (Path(context["canonical_path"]) != snapshot or context != result["resource_root"]
                    or context["executable_sha256"] is not None):
                raise ValueError
            docs = result["documents"]
            if not docs:
                raise ValueError
            return dict(documents=len(docs), objects=sum(d["object_count"] for d in docs),
                        connections=sum(d["connection_count"] for d in docs),
                        complete_hierarchies=sum(d["hierarchy_complete"] is True for d in docs))
        client = service.evidence(operation)["normalized_result"]["client"]
        if (Path(client["command"]) != Path(env["REA_APKTOOL_COMMAND"])
                or client["apktool_version"] != "3.0.3"):
            raise ValueError
        return dict(version=client["apktool_version"])


def run():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    commands = parser.add_subparsers(dest="action", required=True)
    for action in (*OPERATIONS, "probe"):
        command = commands.add_parser(action)
        if action not in ("probe", "apktool"):
            command.add_argument("path")
    args = parser.parse_args()
    if os.name != "nt":
        raise Unsupported("Requires the verified Windows AgentApp runtime")
    if args.action in UNAVAILABLE:
        raise Unsupported(UNAVAILABLE[args.action])
    global dotnet, backend, rea_mcp
    try:
        backend = installed("backend")
        dotnet = installed("dotnet")
        rea_mcp = installed("rea_mcp")
        backend.check_directory(dotnet.ROOT)
        if ctypes.windll.kernel32.GetDriveTypeW(dotnet.ROOT.anchor) != 3:
            raise Unsupported("Use a local project snapshot")
        node, package = dotnet.rea_runtime()
        parent = private_parent(package.parents[2])
    except (OSError, ImportError, ValueError, KeyError):
        raise Unsupported("Check the installed REA 7.1 runtime, skills and local project root") from None
    with tempfile.TemporaryDirectory(dir=parent, prefix="rea-platform-") as directory:
        action = args.action
        try:
            result = collect(action, getattr(args, "path", None), Path(directory), node, package)
        except (ValueError, OSError, rea_mcp.Refused, subprocess.SubprocessError) as exc:
            if action in ("apktool", "probe"):
                raise Unsupported("Check the verified Windows JDK 25 and packaged Apktool 3.0.3") from exc
            if isinstance(exc, dotnet.PreparationError):
                raise Unsupported("Use an ordinary project-relative input without links, up to 32 MiB") from exc
            raise ValueError from exc
        if action == "probe":
            return dict(ok=True, rea="7.1.0", apktool=result["version"],
                        supported=[key for key in OPERATIONS if key not in UNAVAILABLE],
                        unavailable=UNAVAILABLE)
        return dict(ok=True, operation=OPERATIONS[action], **result)


if __name__ == "__main__":
    try:
        print(json.dumps(run(), ensure_ascii=True))
    except Unsupported as exc:
        print(json.dumps(dict(ok=False, reason=str(exc))))
        raise SystemExit(2)
    except (OSError, ValueError, TypeError, KeyError, AttributeError, subprocess.SubprocessError):
        print(json.dumps(dict(ok=False, reason="REA could not verify the static input or returned incomplete evidence")))
        raise SystemExit(1)
