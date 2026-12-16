"""Read the host's opt-in process stages, never the tool arguments or output."""
from collections import defaultdict
from dataclasses import dataclass, replace
import os
import re
import tempfile


LINE = re.compile(
    rb"AgentApp tool pid=([1-9]\d*) op=(command|build|export|rea|rea_official) "
    rb"phase=(prepare|wsl_workspace|wsl_script|wsl_ticket|command_start|command_run|"
    rb"rea_start|rea_initialize|rea_input|rea_call|receipt|process_stop|cleanup) "
    rb"event=(begin|output|end|timeout|failed|cancelled) "
    rb"elapsed_ms=(\d+) budget_ms=(\d+) remaining_ms=(-1|\d+) call=([1-9]\d*)")
LIMITS = {"wsl_workspace": 30000, "wsl_ticket": 10000, "wsl_script": 10000,
          "command_start": 10000, "command_run": 210000, "rea_start": 2000}


@dataclass(frozen=True)
class Event:
    key: tuple
    op: str
    phase: str
    event: str
    elapsed: int
    budget: int
    remaining: int


def read(log, offset=0):
    with log.open("rb") as stream:
        stream.seek(offset)
        for line in stream:
            if not line.startswith(b"AgentApp tool ") or not line.endswith(b"\n"):
                continue  # A live writer may still be flushing the last line.
            match = LINE.fullmatch(line.rstrip(b"\r\n"))
            assert match, "Unexpected tool trace format"
            pid, op, phase, event, elapsed, budget, remaining, call = match.groups()
            yield Event((int(pid), int(call)), op.decode(), phase.decode(), event.decode(),
                        int(elapsed), int(budget), int(remaining))


def preserve(log):
    # The test deletes the profile on exit. Preserve only allowlisted fields
    # next to it, with a private, distinct filename for each concurrent run.
    rows = list(read(log))
    with tempfile.NamedTemporaryFile(mode="w", dir=log.parent.parent, prefix="tool-stages-",
                                     suffix=".log", delete=False, encoding="ascii") as out:
        for r in rows:
            print(f"pid={r.key[0]} call={r.key[1]} op={r.op} phase={r.phase} event={r.event}"
                  f" elapsed_ms={r.elapsed} budget_ms={r.budget} remaining_ms={r.remaining}", file=out)
    print("Tool stages:", out.name, "events:", len(rows), flush=True)
    return rows


def validate(rows, operation):
    calls = defaultdict(list)
    for row in rows:
        calls[row.key].append(row)
    ran = set()
    cancellations = 0
    for key, events in calls.items():
        op = events[0].op
        active = {}
        output = False
        remaining = None
        rea_elapsed = 0
        for r in events:
            assert r.op == op, (key, events)
            assert (0 <= r.remaining <= r.budget if r.budget else r.remaining == -1), r
            if r.phase in LIMITS:
                assert r.budget == LIMITS[r.phase], r
            if r.phase.startswith("rea_") and r.event != "begin":
                # Non-overlapping phases report whole milliseconds. Their sum
                # is a lower bound on the shared deadline's consumption.
                rea_elapsed += r.elapsed
            if r.phase in ("rea_input", "rea_initialize", "rea_call"):
                # The deadline starts before launch and spans all RPCs.
                assert r.budget == (25000 if op == "rea_official" else 15000), r
                assert r.remaining + rea_elapsed <= r.budget, (key, events)
                assert remaining is None or r.remaining <= remaining, (key, events)
                remaining = r.remaining
            if r.event == "begin":
                assert r.phase not in active, (key, events)
                active[r.phase] = r
                continue
            assert r.phase in active, (key, events)
            start = active[r.phase]
            assert r.elapsed >= start.elapsed and r.budget == start.budget and r.remaining <= start.remaining, r
            if r.event == "output":
                assert op == "command" and r.phase == "command_run" and not output, (key, events)
                output = True
                continue
            del active[r.phase]
            assert r.event != "timeout", (key, events)
            if r.budget:
                assert r.remaining > 0, ("Missing timeout at deadline", r)
            if r.event == "cancelled":
                assert op == "command" and r.phase == "command_run" and output, events
                cancellations += 1
            if r.phase in ("process_stop", "cleanup"):
                assert r.event == "end", r
        assert not active, (key, active)
        ended = [r.phase for r in events if r.event == "end"]
        if "rea_start" in ended or "command_start" in ended:
            assert ended.count("cleanup") == 1 and ended[-1] == "cleanup", (key, events)
        if "command_start" in ended:
            assert sum(r.phase == "command_run" and r.event == "begin" for r in events) == 1, events
            terminal = "process_stop" if any(r.event == "cancelled" for r in events) else "receipt"
            assert terminal in ended, events
            if os.name == "nt":
                assert ended.count("wsl_workspace") == 1, events
        if "rea_call" in ended:
            assert "rea_start" in ended and ("rea_initialize" if op == "rea_official" else "rea_input") in ended, events
            ran.add(op)
        if "command_run" in ended:
            assert "command_start" in ended, events
            ran.add(op)
    required = {"command", "build", "export"} if operation == "command" else {operation}
    assert required <= ran, ("Missing real tool stages", required - ran)
    assert cancellations == int(operation == "command"), ("Wrong cancelled call count", cancellations)


def verify(rows, operation):
    validate(rows, operation)

    # Corrupt one fact at a time in copies of this run. No extra native
    # operations or timing tolerances are needed for these negative controls.
    def reject(index, replacement=None):
        sample = rows.copy()
        if replacement is None:
            del sample[index]
        else:
            sample[index] = replacement
        try:
            validate(sample, operation)
        except AssertionError:
            return
        raise AssertionError(("Accepted incomplete or contradictory stages", rows[index], replacement))

    def locate(phase, event):
        return next(i for i, r in enumerate(rows) if r.op == operation and r.phase == phase and r.event == event)

    reject(locate("cleanup", "end"))
    finished = locate("command_run" if operation == "command" else "rea_call", "end")
    reject(finished, replace(rows[finished], event="timeout", remaining=0))
    reject(finished, replace(rows[finished], remaining=0))
    reject(finished, replace(rows[finished], event="failed", remaining=0))
    reject(finished)  # A deadline crossing without a terminal event is also invalid.
    if operation == "command":
        cancelled = locate("command_run", "cancelled")
        reject(cancelled)
        reject(cancelled, replace(rows[cancelled], event="end"))
    else:
        # The clock may not have ticked between adjacent events. Give the
        # initial phase one millisecond of work before simulating a reset.
        start = locate("rea_call", "begin")
        row = rows[start]
        previous = next(i for i in reversed(range(start)) if rows[i].key == row.key)
        rows = rows.copy()
        rows[previous] = replace(rows[previous], remaining=min(row.budget - 1, rows[previous].remaining))
        reject(start, replace(row, remaining=row.budget))
