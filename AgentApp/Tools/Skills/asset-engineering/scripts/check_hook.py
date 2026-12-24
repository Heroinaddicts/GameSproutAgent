"""Print an opt-in Codex hooks.json, or check one explicitly selected local artifact."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shlex
import stat
import sys
import uuid
import wave
from xml.parsers import expat


SCRIPT = Path(__file__).absolute()
VALIDATOR = SCRIPT.with_name("asset.py")
HOST = SCRIPT.parents[2] / "dotnet-engineering/scripts/host_tools.py"
DATA = {".json", ".xml", ".csv", ".tsv", ".wav"}
LIBRARIES = {".lib", ".a"}
EVENTS = ("Stop", "SubagentStop", "PreToolUse")
UNAVAILABLE = "无法核验指定工程文件。请核对项目、检查工具和文件，未核验前不要宣告完成。"
INVALID = "指定工程文件未通过检查。请核对授权范围并修正。无法修正时请报告阻碍，不要宣告完成。"


def binding(project):
    """Keep the approved directory identity and validator versions in the trusted command."""
    if (not project.is_absolute() or project.parent == project or ".." in project.parts
            or (os.name == "nt" and len(project.drive) != 2) or not project.is_dir()
            or project.resolve(strict=True) != project):
        raise ValueError("expected a direct local project directory")
    info = project.lstat()
    if not info.st_ino or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError("unavailable project identity")
    stamp = hashlib.sha256(f"{info.st_dev}:{info.st_ino}".encode())
    for path in (Path(sys.executable), SCRIPT, VALIDATOR, HOST):
        if (not path.is_absolute() or path.is_relative_to(project) or path.resolve(strict=True) != path
                or not path.is_file() or getattr(path.lstat(), "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
                or (path.suffix == ".py" and path.lstat().st_nlink != 1)):
            raise ValueError("validator must be a controlled file outside this project")
        with path.open("rb") as stream:
            stamp.update(hashlib.file_digest(stream, "sha256").digest())
    return stamp.hexdigest()


def check_target(api, target, expected):
    api["check_name"](target, LIBRARIES if expected is not None else DATA)
    if expected is not None and not re.fullmatch("[0-9a-f]{64}", expected):
        raise ValueError("expected an independent SHA256")


def check(api, project, target, expected):
    check_target(api, target, expected)
    data = api["read_asset"](target, LIBRARIES if expected else DATA, root=project)
    if expected:
        # A digest checks identity with an independently verified build only.
        return bool(data) and hashlib.sha256(data).hexdigest() == expected
    try:
        return api["data_check"](target.suffix.lower(), data) is not None
    except (api["Invalid"], json.JSONDecodeError, expat.ExpatError, csv.Error, wave.Error, EOFError, UnicodeError):
        return False


def config(args, api, stamp):
    if not args.session_id or str(uuid.UUID(args.session_id)) != args.session_id:
        raise ValueError("select an existing dedicated root thread")
    check_target(api, args.asset, args.sha256)
    if args.agent_type is not None or args.agent_asset is not None or args.agent_sha256 is not None:
        if (not args.agent_asset or not re.fullmatch("[a-zA-Z][a-zA-Z0-9_-]{0,63}", args.agent_type or "")
                or args.agent_type == "default"):
            raise ValueError("select a dedicated agent role and asset together")
        check_target(api, args.agent_asset, args.agent_sha256)

    def group(event, matcher=None):
        argv = [sys.executable, "-I", "-B", "-S", str(SCRIPT), "run", "--event", event,
                "--binding", stamp, "--project", str(args.project), "--session-id", args.session_id,
                "--asset=" + str(args.asset)]
        if args.sha256:
            argv.extend(["--sha256", args.sha256])
        if args.agent_type:
            argv.extend(["--agent-type", args.agent_type, "--agent-asset=" + str(args.agent_asset)])
            if args.agent_sha256:
                argv.extend(["--agent-sha256", args.agent_sha256])
        if any(re.search(r"[\x00-\x1f\u0085\u2028\u2029]", arg) for arg in argv):
            raise ValueError("invalid argument")
        # Codex invokes its own shell. Keep project values literal, never executable.
        command = shlex.join(argv)
        if os.name == "nt":
            # PowerShell treats typographic quotes as delimiters too.
            if any(re.search(r"[\u2018-\u201f]", arg) for arg in argv):
                raise ValueError("ambiguous PowerShell argument")
            command = "& " + " ".join("'" + arg.replace("'", "''") + "'" for arg in argv)
        handler = {"type": "command", "command": command, "timeout": 10,
                   "statusMessage": "核对指定工程文件",
                   # A Stop infrastructure failure must not repeatedly request inference.
                   "onFailure": "block" if event == "PreToolUse" else "continue"}
        return [{"hooks": [handler], **({"matcher": matcher} if matcher else {})}]

    hooks = {"Stop": group("Stop"), "PreToolUse": group("PreToolUse", "^update_goal$")}
    if args.agent_type:
        hooks["SubagentStop"] = group("SubagentStop", "^" + args.agent_type + "$")
    return {"hooks": hooks}


def refused(event, reason, *, correctable=False):
    if event == "PreToolUse":
        return {"hookSpecificOutput": {"hookEventName": event, "permissionDecision": "deny",
                                       "permissionDecisionReason": reason}}
    if correctable:
        return {"decision": "block", "reason": reason}
    return {"continue": False, "stopReason": reason, "systemMessage": reason}


def run(args, request):
    event = args.event
    if (not isinstance(request, dict) or request.get("hook_event_name") != event
            or not request.get("session_id") or not request.get("turn_id")):
        return refused(event, UNAVAILABLE)
    if request["session_id"] != args.session_id:
        return {}
    if event == "PreToolUse":
        if request.get("tool_name") != "update_goal" or request["tool_input"].get("status") != "complete":
            return {}
    elif type(request.get("stop_hook_active")) is not bool:
        return refused(event, UNAVAILABLE)

    target, expected = args.asset, args.sha256
    if event == "SubagentStop" or request.get("agent_id") or request.get("agent_type"):
        if not args.agent_type or request.get("agent_type") != args.agent_type:
            return {}
        if not request.get("agent_id"):
            return refused(event, UNAVAILABLE)
        target, expected = args.agent_asset, args.agent_sha256
    if (Path(request["cwd"]) != args.project or Path.cwd() != args.project
            or binding(args.project) != args.binding):
        return refused(event, UNAVAILABLE)
    if check(runpy.run_path(str(VALIDATOR)), args.project, target, expected):
        return {}
    # Codex alone decides when to resume. It reports whether a previous stop already blocked.
    return refused(event, INVALID, correctable=request.get("stop_hook_active") is False)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("action", choices=("config", "check", "run"))
    parser.add_argument("--project", type=Path, required=True)
    parser.add_argument("--asset", type=Path, required=True)
    parser.add_argument("--sha256")
    parser.add_argument("--session-id")
    parser.add_argument("--agent-type")
    parser.add_argument("--agent-asset", type=Path)
    parser.add_argument("--agent-sha256")
    parser.add_argument("--binding")
    parser.add_argument("--event", choices=EVENTS)
    args = parser.parse_args()
    try:
        if args.action == "run":
            if not args.event or not args.binding or not args.session_id:
                parser.error("use the command printed by config")
            raw = sys.stdin.buffer.read((8 << 20) + 1)
            if len(raw) > 8 << 20:
                raise ValueError("oversized hook input")
            result = run(args, json.loads(raw))
        else:
            stamp = binding(args.project)
            api = runpy.run_path(str(VALIDATOR))
            if args.action == "check":
                valid = check(api, args.project, args.asset, args.sha256)
                print(json.dumps({"verified": valid}))
                return 0 if valid else 1
            result = config(args, api, stamp)
    except (ValueError, OSError, KeyError, TypeError, AttributeError, RecursionError, OverflowError):
        if args.action != "run":
            print(json.dumps({"verified": False, "diagnostic": UNAVAILABLE}), file=sys.stderr)
            return 2
        result = refused(args.event, UNAVAILABLE)
    print(json.dumps(result, ensure_ascii=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
