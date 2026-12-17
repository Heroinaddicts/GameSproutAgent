"""Read-only, local evidence reduction for CheckNativeStepRecovery.

Only numbers and booleans leave the extractor. Never carry a provider message,
function argument, native id or filename into the mock execution.
"""
from dataclasses import dataclass
from datetime import datetime
import json


@dataclass(frozen=True)
class Facts:
    main_input: int = 795044
    main_output: int = 3270
    last_total: int = 798314
    active_estimate: int = 799473
    cumulative: int = 134947292
    estimate: int = 1036875
    window: int = 1048576
    reserve: int = 16384
    margin: int = 8
    worker_input: int = 12286
    worker_output: int = 349


def require(condition, reason):
    if not condition:
        raise SystemExit(reason)


def records(path):
    with path.open("rb") as stream:
        for line in stream:
            yield json.loads(line)


def seconds(row):
    return int(datetime.fromisoformat(row["timestamp"].replace("Z", "+00:00")).timestamp())


def failures(path):
    thread, active = None, None
    for row in records(path):
        data = row["payload"]
        kind = data.get("type", "")
        if row["type"] == "session_meta":
            thread = data["id"]
        elif row["type"] == "event_msg":
            if kind == "task_started":
                active = dict(turn=data["turn_id"], start=seconds(row), calls={}, outputs=set(),
                              completed=set(), tokens=[], errors=[], tools=0)
            elif active is None:
                continue
            elif kind == "token_count" and data.get("info"):
                info = data["info"]
                active["tokens"].append((info["last_token_usage"]["total_tokens"],
                                         info["total_token_usage"]["total_tokens"]))
            elif kind == "item_completed":
                item = data["item"]
                if item["type"] in ("CommandExecution", "DynamicToolCall", "McpToolCall", "FunctionCall"):
                    active["tools"] += 1
                if item["type"] == "CommandExecution" and item.get("exit_code") == 0 and item["status"] == "completed":
                    active["completed"].add(item["id"])
            elif kind == "error":
                active["errors"].append(data)
            elif kind == "task_complete":
                if data.get("error") and data["turn_id"] == active["turn"]:
                    active["errors"].append(data["error"])
                    active.update(end=seconds(row), thread=thread)
                    yield active
                active = None
            elif kind == "turn_aborted":
                active = None
        elif active is not None and row["type"] == "response_item":
            if kind.endswith("_call"):
                active["calls"][data.get("call_id")] = data.get("name")
            elif kind.endswith("_call_output"):
                active["outputs"].add(data.get("call_id"))


def select(path, ledger, expected, worker):
    chosen = None
    for turn in failures(path):
        errors = json.dumps(turn["errors"]).lower()
        if worker:
            if "budget_guard" not in errors or turn["calls"] or turn["tools"] or turn["outputs"]:
                continue
        else:
            if "contextwindowexceeded" not in errors.replace("_", "") and "context_length_exceeded" not in errors:
                continue
            if not any(turn["calls"].get(key) == "exec_command" for key in turn["outputs"] & turn["completed"]):
                continue
        # Usage rows carry a task hash, not a native turn id. Require a unique
        # cost row in the turn's time interval with this input/output pair.
        rows = [r for r in ledger if turn["start"] <= r["time_unix"] <= turn["end"]]
        hits = [r for r in rows if (r["input"], r["output"]) == expected]
        if len(hits) != 1:
            continue
        hit = hits[0]
        if worker:
            require(sum(r["task"] == hit["task"] for r in rows) == 1,
                    "Expected exactly one worker generation in the failed turn")
        chosen = (turn, hit)
    require(chosen, "Missing zero-call worker refusal with matching usage" if worker else
            "Missing main overflow with successful command and matching usage")
    return chosen


def extract(main, worker, sessions, usage):
    expected = Facts()
    try:
        agents = json.loads(sessions.read_bytes())["agents"]
        ledger = list(records(usage))
        first, billed = select(main, ledger, (expected.main_input, expected.main_output), False)
        second, rejected = select(worker, ledger, (expected.worker_input, expected.worker_output), True)
        require(first["thread"] and second["thread"] and first["thread"] != second["thread"],
                "Expected distinct main and worker threads")
        for turn, role in ((first, "project_lead"), (second, "component_lead")):
            matches = [r for r in agents.values() if r.get("thread") == turn["thread"] and r.get("role") == role]
            require(len(matches) == 1, "Thread and session role do not agree")
            if turn is first:
                budget = matches[0]["budgetPolicy"]
        # The active-context estimate also accounts for items received
        # since the last provider usage. It is not last_token_usage.
        last_total = billed["input"] + billed["output"]
        require((last_total, expected.cumulative) in first["tokens"],
                "Missing recorded last response and cumulative token_count pair")
        require((budget["window"], budget["reserve"], budget["margin"]) ==
                (expected.window, expected.reserve, expected.margin), "Unexpected recorded budget")
        # Native ContextWindowExceeded may omit the relay's input estimate.
        # Never claim that the rollout contains the rejected request body.
        estimate_recorded = str(expected.estimate) in json.dumps(first["errors"])
        print("exec with exit 0 and paired result; worker budget_guard, zero calls, one usage row;",
              "estimate source:", "native error" if estimate_recorded else "incident measurement")
        return Facts(main_input=billed["input"], main_output=billed["output"], last_total=last_total,
                     window=budget["window"], reserve=budget["reserve"], margin=budget["margin"],
                     worker_input=rejected["input"], worker_output=rejected["output"])
    except (OSError, ValueError, KeyError, AttributeError, TypeError, OverflowError):
        raise SystemExit("Cannot reduce the supplied recovery evidence; no source content printed") from None
