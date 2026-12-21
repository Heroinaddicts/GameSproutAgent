"""Check CTest's actual scheduling plan; optionally audit a complete parallel run."""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def read_plan(args):
    if args.plan:
        return json.loads(args.plan.read_bytes())
    # A nested ctest in the active build can overwrite its parent's Testing logs.
    # Only copy the generated registration. No test command is executed here.
    with tempfile.TemporaryDirectory(dir=args.registration.parent) as temp:
        shutil.copyfile(args.registration, Path(temp) / "CTestTestfile.cmake")
        command = [args.ctest, "--show-only=json-v1"]
        if args.config:
            command.extend(["-C", args.config])
        return json.loads(subprocess.check_output(command, cwd=temp))


def check_plan(tests):
    errors = []
    isolation = "Agent.Execution.TicketNamespace" in tests
    groups = {
        "restart": {"Execution.MissingRolloutRecovery", "Commands.ApprovalWorkingDirectory",
                    "Collaboration.QueuedDispatchRecovery", "Collaboration.CorruptRecovery",
                    "Execution.DetachedSpecConflict", "Collaboration.OutputLimitRecovery",
                    "Collaboration.ReviewRecovery", "Collaboration.DispatchDelivery"},
        "rea": {"Tools.ReaOfficial", "Tools.ReaRuntime", "Tools.ReaDispatch", "Desktop.ReaPreviewRuntime"},
        "isolation": set(),
        "disk": {"Context.ReceiptHistory","Context.BudgetScale"},
        "cpu": {"Tools.ReaOfficial", "Tools.ReaRuntime"},
    }
    if sys.platform=="darwin":
        groups["disk"].add("Context.TaskHistory")
        groups["restart"].update(("Context.TaskHistory","Execution.ProfileExit"))
    if "Agent.Context.NativeToolRecovery" in tests:
        groups["restart"].add("Context.NativeToolRecovery")
        groups["restart"].add("Context.NativeContinuation")
        if sys.platform == "win32":
            groups["restart"].add("Context.NativeStepRecovery")
    if "Agent.Context.NativeCorrection" in tests:
        # This relay fixture uses loopback and an isolated ledger only.
        rejection = tests.get("Agent.Context.ToolRejection")
        if rejection is None or rejection.get("RESOURCE_LOCK") or rejection.get("TIMEOUT") != 60:
            errors.append("Agent.Context.ToolRejection: expected an unlocked 60-second relay test")
    if sys.platform.startswith(("win", "linux", "darwin")):
        groups["isolation"].add("Desktop.ProjectRequirements")
        for live in ("Desktop.LiveTicketRestart", "Desktop.LiveGoEditor"):
            if "Agent." + live in tests:
                groups["isolation"].add(live)
    if isolation:
        if sys.platform=="darwin":
            groups["isolation"].add("Tools.IsolationContracts")
        elif sys.platform=="win32":
            groups["isolation"].add("Tools.InterruptedBuild")
        groups["isolation"].update({
            "Tools.ProjectCommand", "Tools.ExportCommand", "Execution.TicketNamespace",
            "Execution.ProjectProtocol", "Execution.ManagedCommand", "Collaboration.BuiltDeliveryInputs",
            "Workflow.Direct", "Workflow.debug", "Workflow.spec", "Workflow.VerificationOnly",
            "Workflow.VerificationTicket", "Workflow.Acceptance.edits", "Workflow.Acceptance.tests",
        })
        groups["cpu"].update({"Execution.ProjectProtocol", "Execution.TicketNamespace", "Workflow.Direct"})
    for name, flag in (("Agent.Workflow.VerificationOnly", "AGENT_VERIFY_GO=1"),
                       ("Agent.Execution.ProjectProtocol", "AGENT_VERIFY_ISOLATED_EXEC=1")):
        if (flag in tests[name].get("ENVIRONMENT", [])) != isolation:
            errors.append(f"{name}: inconsistent isolation mode")

    def compare(what, actual, expected):
        if actual != expected:
            errors.append(f"{what}: missing={sorted(expected - actual)} extra={sorted(actual - expected)}")

    for group, members in groups.items():
        expected = {"Agent." + name for name in members}
        compare(group + " labels", {n for n, p in tests.items()
                                    if "resource-" + group in p.get("LABELS", [])}, expected)
        if group not in ("disk", "cpu"):
            compare(group + " lock", {n for n, p in tests.items()
                                      if "agent_" + group in p.get("RESOURCE_LOCK", [])}, expected)
    heavy = {"Agent." + name for name in groups["disk"] | groups["cpu"]}
    for name, props in tests.items():
        if props.get("PROCESSORS", 1) != (2 if name in heavy else 1):
            errors.append(f"{name}: unexpected processor weight")
        if "local-qwen" in props.get("LABELS", []) and "local_qwen" not in props.get("RESOURCE_LOCK", []):
            errors.append(f"{name}: lost model lock")
    exclusive = {"Agent.Desktop.UiReplay"}
    if sys.platform == "win32":
        exclusive.update({"Agent.Execution.NativeCommandBatch",
                          "Agent.Execution.NativeCommandBatchMapped"}.intersection(tests))
    compare("exclusive tests", {n for n, p in tests.items() if p.get("RUN_SERIAL")}, exclusive)
    if errors:
        raise ValueError("\n".join(errors))
    print(f"Checked {len(tests)} registrations, isolation={isolation}, "
          + ", ".join(f"{group}={len(names)}" for group, names in groups.items()))


def check_timeline(tests, log, jobs):
    if jobs < 1:
        raise ValueError("Supply the positive -j value used for this log")
    # Filtered CTest plans omit excluded names but keep original test numbers
    # in progress lines. Launch order depends on scheduling, not registration.
    by_number = {}
    by_name = {}
    active = {}
    finished = set()
    peak = 0
    raw = log.read_bytes()
    encoding = "utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
    for line in raw.decode(encoding, errors="replace").splitlines():
        start = re.fullmatch(r"\s*Start\s+(\d+):\s+(\S+)\s*", line)
        # Failed, timed out and skipped tests also have a scheduler completion.
        # Count the numbered closing record, independently of the suite verdict.
        end = re.fullmatch(r"\s*(\d+)/(\d+)\s+Test\s+#(\d+):\s+(\S+)\s+.+\s+[\d.]+\s+sec\s*", line)
        if end:
            ordinal, total, index = map(int, end.groups()[:3])
            if (total != len(tests) or ordinal != len(finished) + 1 or
                    active.get(index) != end[4] or by_name.get(end[4]) != index):
                raise ValueError(f"unmatched completion: {line}")
            del active[index]
            finished.add(index)
            continue
        if not start:
            continue
        index, name = int(start[1]), start[2]
        if index < 1 or name not in tests or name in by_name or index in by_number:
            raise ValueError(f"unexpected or duplicate start: {line}")
        by_number[index] = name
        by_name[name] = index
        props = tests[name]
        for other in active.values():
            overlap = set(props.get("RESOURCE_LOCK", [])) & set(tests[other].get("RESOURCE_LOCK", []))
            if overlap or props.get("RUN_SERIAL") or tests[other].get("RUN_SERIAL"):
                raise ValueError(f"{name} overlaps {other}: {overlap}")
        active[index] = name
        peak = max(peak, len(active))
        if sum(min(jobs, tests[n].get("PROCESSORS", 1)) for n in active.values()) > jobs:
            raise ValueError(f"exceeded -j{jobs}: {list(active.values())}")
    missing = [name for name in tests if by_name.get(name) not in finished]
    if missing or peak < min(2, jobs):
        raise ValueError(f"incomplete or serial log: missing={missing}, peak={peak}")
    if [by_number[i] for i in sorted(by_number)] != list(tests):
        raise ValueError("test number order differs from the selected CTest plan")
    print(f"Observed {len(finished)} complete tests, peak={peak} within -j{jobs}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--registration", type=Path)
    source.add_argument("--plan", type=Path, help="ctest --show-only=json-v1 output")
    parser.add_argument("--config")
    parser.add_argument("--ctest", default="ctest")
    parser.add_argument("--log", type=Path, help="non-verbose parallel CTest output")
    parser.add_argument("--jobs", type=int)
    args = parser.parse_args()
    if bool(args.log) != bool(args.jobs):
        parser.error("--log and --jobs must be provided together")
    rows = read_plan(args)["tests"]
    tests = {row["name"]: {p["name"]: p["value"] for p in row["properties"]} for row in rows}
    if len(tests) != len(rows):
        parser.error("duplicate test name in plan")
    check_plan(tests)
    if args.log:
        check_timeline(tests, args.log, args.jobs)
