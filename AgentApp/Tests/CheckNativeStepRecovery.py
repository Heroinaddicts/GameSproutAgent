"""Replay the two step failures through the bundled kernel and an offline relay.

No rollout commands, user messages, paths or identifiers go to either process.
The isolated shell is a copy of the no-interpreter test host.
"""
import argparse
from http.server import ThreadingHTTPServer
import json
from pathlib import Path
import re
import shutil
import tempfile
import threading
from types import SimpleNamespace
import uuid

from CheckNativeContextOverflow import FULL, native
from CheckNativeToolRecovery import MODULE, Peer, frames, packets, tool_rejection
from OptionalRemoteCountTests import AGENT, encode, relay
from OutputBatchTests import call
from StepRecoveryFacts import Facts, extract


QUESTION = "fixture-original-request"
SUMMARY = "fixture-summary-with-verified-receipt"
RECEIPT = "offline-receipt-verified"
MAIN = ("overflow", "hot", "cold", "empty")
CASES = MAIN + ("correct", "repeat", "forbidden")


def metadata(request):
    return json.loads(request["client_metadata"]["x-codex-turn-metadata"])


def command(key, **extra):
    return call("exec_command", key, cmd="'fixture-receipt-only'", yield_time_ms=10000, **extra)


def answer(text):
    return dict(type="message", role="assistant", status="completed", id="msg_" + text,
                content=[dict(type="output_text", text=text)])


class Steps(Peer):
    def do_POST(self):
        peer = self.server
        if self.path == peer.observer + "/responses":
            # Observe the exact native request, correction header and response
            # before forwarding to the kernel. Do not emulate native retries.
            return super().do_POST()
        if self.headers.get(tool_rejection.HEADER) or not peer.native or len(peer.native) > 9:
            return self.send_error(400)
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        kind = metadata(peer.native[-1])["request_kind"]
        facts = peer.facts
        if self.path == "/v1/responses/input_tokens":
            if peer.followup or kind == "compaction":
                size = 500
            elif peer.worker:
                size = facts.worker_input if not peer.sent else 520
            elif not peer.sent:
                size = facts.main_input
            elif len(peer.sent) == 1 or peer.case in ("hot", "cold"):
                size = facts.estimate
            else:
                size = 530
            peer.counts.append((kind, size, body))
            return self.reply(encode(dict(input_tokens=size)))
        if self.path != "/v1/responses" or not body.get("stream"):
            return self.send_error(400)
        peer.sent.append(body)
        index = len(peer.sent)
        size, output = peer.counts[-1][1], 22
        if kind == "compaction" and peer.case == "empty":
            # A complete Responses stream with no new assistant summary.
            items, output = [], 0
        elif kind == "compaction":
            items = [answer(SUMMARY)]
        elif peer.followup:
            items = [answer("done-" + peer.followup)]
        elif peer.worker:
            if index == 1 or peer.case == "repeat":
                items = [command("denied" + str(index), **({"login": True} if peer.case == "forbidden" else {})),
                         call("update_plan", "plan" + str(index), plan=[dict(step="fixture", status="pending")])]
                output = facts.worker_output
            elif index == 2:
                items = [call("update_plan", "revised", plan=[dict(step="verified-step", status="pending")])]
            elif index == 3:
                items = [command("fixed")]
            else:
                items = [answer("done")]
        elif index == 1:
            items, output = [command("once")], facts.main_output
            if peer.case == "empty":
                # Earlier assistant progress cannot stand in for a checkpoint.
                items.insert(0, dict(answer("pre-command-progress"), phase="commentary"))
        else:
            items = [answer("done")]
        events = frames(*items)
        for event in (events[0], events[-1]):
            event["response"]["id"] = f"resp_{index}"
        peer.reported.append(size + output)
        events[-1]["response"]["usage"] = dict(input_tokens=size, output_tokens=output, total_tokens=peer.reported[-1])
        self.reply(packets(*events), "text/event-stream")


def publish(policy, worker, facts):
    registry = json.loads(policy.read_bytes())
    row = registry["agents"][AGENT]
    role = "component_lead" if worker else "project_lead"
    row.update(role=role, nativeProcesses=dict(binding=uuid.uuid4().hex, turn="", ids=[]),
               budgetPolicy=dict(window=facts.window, reserve=facts.reserve, margin=facts.margin))
    row["pinnedContext"].update(agent_role=role, host_kernel="winnt", shell="powershell",
                                sandbox="danger-full-access", approval_policy="never", native_commands=True,
                                allow_plan=True, task_id="synthetic-step")
    members = registry["projectSessions"][row["project"]]
    actor, = [member for member in members if member["id"] == AGENT]
    actor["role"] = "component" if worker else "project_main"
    if worker:
        lead, = [member for member in members if member["id"] != AGENT]
        lead["role"] = "project_main"
    else:
        # On cold resume the initial publication already removed the peer.
        members[:] = [actor]
    policy.write_bytes(encode(registry))


def paired(req, key):
    rows = [i for i in req["input"] if i.get("call_id") == "call_" + key]
    assert [i["type"] for i in rows] == ["function_call", "function_call_output"]
    assert rows[0]["name"] == "exec_command" and RECEIPT in str(rows[1]["output"])


def completed(result, text):
    assert result["status"] == "completed" and any(item.get("text") == text for item in result["items"])


def check_overflow_usage(peer, turn, notifications):
    # Each rejection has no generation. The kernel may fill the current
    # window to force compaction, but must preserve the actual running cost.
    window = peer.facts.window * 95 // 100
    snapshots = [p["tokenUsage"] for method, p in notifications
                 if method == "thread/tokenUsage/updated" and p["turnId"] == turn]
    values = [(u["last"]["totalTokens"], u["total"]["totalTokens"]) for u in snapshots]
    assert peer.reported[0] == peer.facts.last_total
    fills = [i for i, (last, _) in enumerate(values) if last == window and
             (not i or values[i-1][0] != window)]
    assert len(fills) == peer.codes.count(400), values
    for index, pos in enumerate(fills):
        total = sum(peer.reported[:index + 1])
        assert pos > 0 and snapshots[pos]["modelContextWindow"] == window, values
        assert values[pos-1][1] == values[pos][1] == total, values
        assert (peer.reported[index], total) in values[:pos], values


def check_main(peer, result, compacted, errors):
    failed = peer.case in ("hot", "cold")
    empty = peer.case == "empty"
    expected = [200, 400, 200] if empty else [200, 400, 200, 400 if failed else 200]
    assert peer.codes == expected, peer.codes
    kinds = ["turn", "turn", "compaction"] + ([] if empty else ["turn"])
    assert [kind for kind, _, _ in peer.counts] == kinds
    assert [metadata(req)["request_kind"] for req in peer.native] == kinds
    assert all(metadata(r)["turn_id"] == result["id"] for r in peer.native if metadata(r)["request_kind"] == "turn")
    for status, data in zip(peer.codes, peer.downstream):
        if status == 400:
            assert json.loads(data)["error"]["code"] == "context_length_exceeded"
    assert peer.request_headers == [[]] * len(expected) and not any(peer.receipts)
    # The refused follow-up and the real compaction both see the successful
    # receipt. The compacted step must also keep the original question.
    paired(peer.native[1], "once")
    paired(peer.sent[1], "once")
    assert QUESTION in str(peer.sent[1]["input"])
    if empty:
        assert len(peer.sent) == 2 and "pre-command-progress" in str(peer.sent[1]["input"])
        events = (json.loads(line[6:]) for line in peer.downstream[-1].splitlines() if line.startswith(b"data: {"))
        terminal, = [e["response"] for e in events if e["type"] == "response.completed"]
        assert terminal["status"] == "completed" and terminal["output"] == []
        # Inline compaction and turn finalization can each report the failure.
        assert errors and all(will_retry is False for will_retry in errors), errors
        assert not compacted and result["status"] == "failed" and result["error"]
        return
    assert compacted and errors == ([False] if failed else [])
    for request in (peer.native[3], peer.counts[3][2]):
        assert all(t in str(request["input"]) for t in (SUMMARY, QUESTION))
    assert len(peer.sent) == (2 if failed else 3)
    if failed:
        assert result["status"] == "failed" and result["error"]["codexErrorInfo"] == "contextWindowExceeded"
    else:
        completed(result, "done")
        assert all(t in str(peer.sent[-1]["input"]) for t in (SUMMARY, QUESTION))


def check_worker(peer, result, compacted, errors):
    expected = {"correct": [422, 200, 200, 200], "repeat": [422, 400], "forbidden": [400]}[peer.case]
    assert peer.codes == expected and len(peer.sent) == len(expected), peer.codes
    assert not compacted and not any(errors)
    assert all(metadata(r)["turn_id"] == result["id"] for r in peer.native)
    assert {"exec_command", "update_plan"} <= {tool.get("name") for tool in peer.sent[0]["tools"]}
    if peer.case == "forbidden":
        assert peer.request_headers == [[]] and peer.receipts == [None]
    else:
        issued = peer.receipts[0]
        assert issued and re.fullmatch("[a-f0-9]{64}", issued) and not any(peer.receipts[1:])
        assert peer.request_headers == [[], [issued]] + [[] for _ in expected[2:]]
        assert peer.native[0]["input"] == peer.native[1]["input"]
        assert json.loads(peer.downstream[0])["error"]["code"] == "tool_rejected"
    for marker in ("call_denied", "call_plan"):
        assert marker.encode() not in b"".join(peer.downstream)
        assert marker not in str((peer.native, peer.sent, result))
    if peer.case == "correct":
        for request in peer.sent[2:]:
            plan = [i for i in request["input"] if i.get("call_id") == "call_revised"]
            assert [i["type"] for i in plan] == ["function_call", "function_call_output"]
            assert plan[0]["name"] == "update_plan" and plan[1]["output"]
        assert all(i.get("call_id") != "call_fixed" for i in peer.sent[2]["input"])
        paired(peer.sent[3], "fixed")
        completed(result, "done")
    else:
        assert result["status"] == "failed"


def follow(peer, turn, label, number):
    peer.followup = label
    before = len(peer.codes)
    result, compacted, errors = turn("continue-" + label, number)
    completed(result, "done-" + label)
    assert compacted and not errors and peer.codes[before:] == [200, 200]
    assert [metadata(req)["request_kind"] for req in peer.native[before:]] == ["compaction", "turn"]
    assert "continue-" + label not in str(peer.sent[-2]["input"])
    assert str(peer.sent[-1]["input"]).count("continue-" + label) == 1
    assert SUMMARY in str(peer.sent[-1]["input"])


def run(args, root, peer, case, facts):
    root.mkdir()
    shell = root / "powershell.exe"
    shutil.copyfile(args.host, shell)
    peer.case, peer.worker, peer.facts = case, case not in MAIN, facts
    peer.ticket, peer.followup = False, None
    peer.native, peer.sent, peer.counts, peer.reported = [], [], [], []
    peer.request_headers, peer.downstream, peer.codes, peer.receipts = [], [], [], []
    notifications = []
    with relay(MODULE / "budget_guard.py", root, peer, target=FULL, window=FULL, retry_limit=1) as client:
        peer.endpoint, peer.observer = client.endpoint, client.endpoint.path
        driver = SimpleNamespace(policy=client.policy, endpoint=client.endpoint._replace(netloc=f"127.0.0.1:{peer.server_port}"))
        options = dict(receipt_host=shell, notifications=notifications)
        with native(args.exe, root, driver, FULL, **options) as (thread, turn, _):
            publish(client.policy, peer.worker, facts)
            outcome = turn(QUESTION)
            print(case, "native", peer.codes, "counts", [(k, n) for k, n, _ in peer.counts], flush=True)
            assert "exec_command" in {t.get("name") for t in peer.sent[0]["tools"]}
            if peer.worker:
                check_worker(peer, *outcome)
            else:
                check_main(peer, *outcome)
                check_overflow_usage(peer, outcome[0]["id"], notifications)
                if case == "hot":
                    follow(peer, turn, "hot", 4)
        if case == "cold":
            with native(args.exe, root, driver, FULL, thread, **options) as (_, turn, _):
                publish(client.policy, False, facts)
                follow(peer, turn, "cold", 3)
    plans = [p for method, p in notifications if method == "turn/plan/updated"]
    if case == "correct":
        plan, = plans
        assert (plan["threadId"], plan["turnId"]) == (thread, outcome[0]["id"])
        assert plan["plan"] == [dict(step="verified-step", status="pending")]
    else:
        assert not plans
    commands = [p["item"] for method, p in notifications
                if method == "item/completed" and p["item"]["type"] == "commandExecution"]
    log = root / "powershell.exe.calls"
    if case in ("repeat", "forbidden"):
        assert not log.exists() and not commands
    else:
        assert log.read_bytes() == b"+" and len(commands) == 1 and commands[0]["exitCode"] == 0
    checked = [e for e in client.events if e["kind"] == "checked"]
    assert [e["input"] for e in checked] == [n for _, n, _ in peer.counts]
    for e in checked:
        assert (e["effective"], e["reserve"], e["inputLimit"]) == (FULL, facts.reserve, FULL-facts.reserve-facts.margin)
        assert e["rejected"] == (e["input"] == facts.estimate)
    rows = [json.loads(line) for line in client.policy.with_name("provider-usage.jsonl").read_bytes().splitlines()]
    assert len(rows) == len(peer.sent) == len({r["request_id"] for r in rows})
    assert [r["retry"] for r in rows] == [i == 1 and peer.worker for i in range(len(rows))]
    expected = (facts.worker_input, facts.worker_output) if peer.worker else (facts.main_input, facts.main_output)
    assert (rows[0]["input"], rows[0]["output"]) == expected
    print("PASS", case, "inferences", len(rows), "command receipts", len(commands), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("exe", "host", "scratch", "main-rollout", "worker-rollout", "sessions", "usage"):
        parser.add_argument("--" + flag, type=Path)
    parser.add_argument("--case", choices=CASES)
    parser.add_argument("--facts-only", action="store_true")
    args = parser.parse_args()
    sources = (args.main_rollout, args.worker_rollout, args.sessions, args.usage)
    if (any(sources) or args.facts_only) and not all(sources):
        parser.error("Supply both rollouts, --sessions and --usage together")
    facts = extract(*sources) if all(sources) else Facts()
    assert facts.last_total == facts.main_input + facts.main_output
    assert facts.last_total < facts.active_estimate < facts.window * 9 // 10 < facts.cumulative
    assert facts.window - facts.reserve - facts.margin < facts.estimate < facts.window
    print("incident counts + separate estimates" if all(sources) else "synthetic facts", facts, flush=True)
    print("Rejected worker arguments unavailable. exec_command + update_plan is a synthetic reconstruction.", flush=True)
    if args.facts_only:
        return
    if not (args.host and args.exe and args.scratch):
        parser.error("--exe, --host and --scratch required for the native replay")
    args.exe = args.exe.resolve(strict=True)
    args.scratch.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve()) as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Steps) as peer:
        peer.url, peer.api_key = f"http://127.0.0.1:{peer.server_port}/v1", ""
        server = threading.Thread(target=peer.serve_forever, daemon=True)
        server.start()
        try:
            for case in ([args.case] if args.case else CASES):
                run(args, Path(tmp) / case, peer, case, facts)
        finally:
            peer.shutdown()
            server.join()


if __name__ == "__main__":
    main()
