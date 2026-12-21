"""Native continuation after failed turns. Input rollout is read-only and never sent to the host.

    python -B CheckNativeContinuation.py --rollout <jsonl> --facts-only
    python -B CheckNativeContinuation.py <AgentAppTestHost> <ZNativeMemoryIsolationView> --scratch <local> [--rollout <jsonl>]

The first two historical refusals are replayed as HTTP terminals. The rejected
proposals were never saved. The final forbidden read is reconstructed. The
recorded work on a question moves to a separate, explicit continuation.
"""
import argparse
from dataclasses import dataclass
import hashlib
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading

from SessionTaskFixture import temporary_directory


@dataclass(frozen=True)
class Step:
    kind: str
    ok: bool
    part: int = 0


def recorded_batches(path):
    """Keep only batch boundaries, native completion categories and part numbers."""
    prior = []
    with path.open("rb") as source:
        for line in source:
            row = json.loads(line)
            data = row["payload"]
            kind = data.get("type")
            if row["type"] == "event_msg":
                if kind == "task_started":
                    started, turn = row["timestamp"], data["turn_id"]
                    batches, calls, outputs, completed, users = [], {}, {}, {}, []
                elif kind == "item_completed":
                    item = data["item"]
                    if item["type"] == "UserMessage":
                        users.append(item["content"][0]["text"])
                    elif item["type"] in ("CommandExecution", "DynamicToolCall"):
                        assert item["id"] not in completed
                        completed[item["id"]] = item
                elif kind == "task_complete":
                    assert turn == data["turn_id"]
                    try:
                        code = json.loads((data.get("error") or {}).get("message", "{}"))["error"]["code"]
                    except (KeyError, ValueError):
                        code = None
                    if (code == "budget_guard" and len(calls) == 62 and len(prior) == 3
                            and prior[0][1] and all(p[2] == "tool_unavailable" and p[3] == 0 for p in prior[1:])):
                        assert prior[-1][4] and len(users) == 1 and not data.get("last_agent_message")
                        assert len({p[0] for p in prior} | {turn}) == 4
                        assert list(calls) == list(outputs) and set(calls) == set(completed)
                        print("Recorded UTC", prior[1][5], prior[2][5], started, row["timestamp"],
                              "tool_unavailable x2 (zero releases), budget_guard")
                        return classify(batches, calls, outputs, completed)
                    prior.append((turn, not data.get("error") and bool(data.get("last_agent_message")),
                                  code, len(calls)+len(outputs)+len(completed), users == ["继续"], started))
                    prior = prior[-3:]
            elif row["type"] == "response_item":
                if kind == "reasoning":
                    batches.append([])
                elif kind == "function_call":
                    key = data["call_id"]
                    assert key not in calls and data["status"] == "completed"
                    calls[key] = json.loads(data["arguments"])
                    if not batches:
                        batches.append([])
                    batches[-1].append(key)
                elif kind == "function_call_output":
                    key = data["call_id"]
                    assert key not in outputs and data["output"]
                    outputs[key] = data["output"]
    raise ValueError("Missing complete failed-turn sequence")


def classify(batches, calls, outputs, completed):
    parts, steps = [], {}
    for key, args in calls.items():
        event = completed[key]
        ok = event["status"] == "completed"
        if event["type"] == "CommandExecution":
            assert ok and event["exit_code"] == 0
            steps[key] = Step("command-receipt", True)
            continue
        assert event["success"] is ok and event["status"] in ("completed", "failed")
        if "part" not in args:
            steps[key] = Step("query", ok)
            continue
        n = len(parts)+1
        receipt = json.loads(outputs[key])
        assert ok and receipt["ok"] and args["path"] == receipt["path"]
        assert args["part"] == n and args["final"] is (n == 10)
        parts.append(args)
        if not args["final"]:
            assert receipt["staged"] and receipt["part"] == n and receipt["next_part"] == n+1
        else:
            assert len({p["path"] for p in parts}) == 1
            assert hashlib.sha256("".join(p["content"] for p in parts).encode()).hexdigest() == receipt["version"]
        steps[key] = Step("part", True, n)
    assert len(parts) == 10 and sum(not x.ok for x in steps.values()) == 1
    assert sum(x.kind == "command-receipt" for x in steps.values()) == 2
    return [[steps[k] for k in group] for group in batches if group]


def fixture_batches():
    queries = [Step("query", i != 10) for i in range(1, 50)]
    singles = queries[48:] + [Step("command-receipt", True)]*2
    singles += [Step("part", True, i) for i in range(1, 11)]
    singles.insert(5, Step("query", True))
    return [queries[i:i+8] for i in range(0, 48, 8)] + [[step] for step in singles]


def local_plan(project, batches, filename):
    """Turn inert metadata into fresh queries and a single neutral document."""
    plan, content = [], []
    index = 0
    for group in batches:
        calls = []
        for step in group:
            index += 1
            key = f"step_{index}"
            if step.part:
                part = f"Section {step.part}\n"
                content.append(part)
                name = "create_file"
                args = dict(path="@output/"+filename, content=part, part=step.part, final=step.part == 10)
            else:
                fixture = project / (key+".txt")
                if step.ok:
                    with fixture.open("xb") as output:
                        output.write((step.kind+" "+key+"\n").encode())
                name = "read_file"
                args = dict(path=fixture.name, line_count=1)
            calls.append((key, name, args, step.ok))
        plan.append(calls)
    return plan, "".join(content).encode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent", type=Path, nargs="?")
    parser.add_argument("driver", type=Path, nargs="?")
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--rollout", type=Path)
    parser.add_argument("--facts-only", action="store_true")
    args = parser.parse_args()
    if args.facts_only and not args.rollout:
        parser.error("--facts-only requires --rollout")
    batches = recorded_batches(args.rollout) if args.rollout else fixture_batches()
    steps = [step for batch in batches for step in batch]
    print("Recorded" if args.rollout else "Synthetic", "calls", len(steps), "batches", list(map(len, batches)),
          "failed positions", [i for i,s in enumerate(steps,1) if not s.ok],
          "command receipts", [i for i,s in enumerate(steps,1) if s.kind == "command-receipt"],
          "part positions", [i for i,s in enumerate(steps,1) if s.part], flush=True)
    if args.facts_only:
        return
    if not (args.agent and args.driver and args.scratch):
        parser.error("provide agent, driver and --scratch")
    args.scratch.mkdir(parents=True, exist_ok=True)
    with temporary_directory(dir=args.scratch.resolve()) as directory:
        exercise(args.agent.resolve(), args.driver.resolve(), Path(directory), batches)


def exercise(agent, driver, root, batches):
    from BudgetRelayTests import read_facts
    from CheckNativeArgumentRecovery import verify_terminal
    from CheckNativeMemoryIsolation import assert_private_home, encode, prepare_driver
    from CheckNativeOutputBatch import Peer, answer, call, records
    from CheckNativeTurnFailure import COUNT, GENERATE, context_values
    from CheckNativeWindowsCommand import setup
    from NativeCorrectionTests import guard
    from NativeToolsFixture import host_state

    class Provider(Peer):
        def do_POST(self):
            if self.path == GENERATE:
                server = self.server
                if server.binding is None:
                    server.binding = host_state(root/"profile", "budget/sessions.json")["agents"][actor]["pinnedContext"]
                if server.stage in ("failure", "failure-again"):
                    # Inject only the archived terminal class. No plausible original
                    # rejected call or permission to execute it exists on disk.
                    request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                    server.calls.append((self.path, request))
                    data = encode(dict(error=dict(type="invalid_request_error", code="tool_unavailable",
                                                  message="Offline refusal")))
                    self.send_response(400)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                    return
            super().do_POST()

    thread_id = None
    previous_failure = {}
    turns = {}
    charges = {}

    def usage():
        journal = profile / "budget/provider-usage.jsonl"
        return [json.loads(line) for line in journal.read_bytes().splitlines()]

    def run(stage, prompt, plan, failure=False):
        nonlocal thread_id
        peer.stage, peer.plan, peer.calls = stage, list(plan), []
        peer.binding, peer.forwarded_correction = None, False
        settings = dict(env, AGENT_BATCH_PROMPT=prompt, **previous_failure)
        if failure:
            settings["AGENT_BATCH_EXPECT_FAILURE"] = "1"
        child = subprocess.run(command, cwd=root, env=settings, capture_output=True, timeout=40)
        assert_private_home(env)
        print(stage, "exit", child.returncode, "requests", len(peer.calls)//2, flush=True)
        marker = b"Verified terminal refusal" if failure else b"Memory isolation turns finished"
        assert child.returncode == 0 and marker in child.stderr+child.stdout, (stage, (child.stderr+child.stdout)[-1600:])
        assert not peer.plan and not peer.forwarded_correction
        assert [p for p,_ in peer.calls] == [COUNT, GENERATE]*(1 if failure else len(plan))
        session, = json.loads((profile/"sessions.json").read_bytes())["sessions"]
        thread_id = thread_id or session["threadId"]
        assert thread_id and session["id"] == actor and session["threadId"] == thread_id
        saved, = (profile/"codex/sessions").glob("*/*/*/rollout-*-"+thread_id+".jsonl")
        with saved.open("rb") as source:
            endings = [r["payload"] for r in map(json.loads,source)
                       if r["type"] == "event_msg" and r["payload"]["type"] == "task_complete"]
        last = endings[-1]
        assert last["turn_id"] and last["turn_id"] not in turns.values()
        turns[stage] = last["turn_id"]
        assert [e["turn_id"] for e in endings] == list(turns.values())
        if failure:
            assert not last.get("last_agent_message") and last["error"]["message"]
            previous_failure.update(AGENT_BATCH_PREVIOUS_FAILURE=last["turn_id"],
                                    AGENT_BATCH_PREVIOUS_ERROR=last["error"]["message"])
        else:
            assert not last.get("error") and last["last_agent_message"] == "ack-"+prompt
            previous_failure.clear()
        rows = usage()
        new = rows[sum(map(len,charges.values())):]
        assert len(new) == len(peer.calls)//2, (stage, "unexpected charge count", len(new))
        assert {r["task"] for r in new} == {guard.task_usage.identity(peer.binding)}, stage
        charges[stage] = new
        requests = [body for path,body in peer.calls if path == GENERATE]
        body = requests[0]
        facts, = [read_facts(i) for i in body["input"] if i.get("role") == "user"
                  and "<agent_runtime_context>" in str(i["content"])]
        menu = {item["name"] for item in body.get("tools",[]) if item["type"] == "function"}
        assert prompt in str(body["input"])
        return requests, facts, menu, peer.binding

    exe = agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    command, env = prepare_driver(agent, driver, exe, root)
    with ThreadingHTTPServer(("127.0.0.1",0), Provider) as peer:
        project, profile, actor = setup(root, peer, retry_limit=1)
        worker = threading.Thread(target=peer.serve_forever, daemon=True)
        worker.start()
        try:
            prompt = "请导出报告到 initial.md。"
            initial = call("create_file","initial",path="@output/initial.md",content="Initial report\n")
            run("initial", prompt, [[initial], answer("initial",prompt)])
            output = project / "Output"
            assert (output/"initial.md").read_bytes() == b"Initial report\n"
            baseline = records(profile)
            assert len(baseline) == 1 and baseline[0]["id"] == initial["call_id"]

            goal = "还有基础图形的排列规律也要分析出来，资料不全时请还原示例。"
            _, facts, menu, binding = run("failure", goal, [], failure=True)
            assert facts["project_commands"] and not facts.get("output_only") and "create_file" in menu
            task = binding["task_id"]
            original = turns["failure"]
            _, facts, menu, binding = run("failure-again", "继续", [], failure=True)
            assert task and binding["task_id"] == task and facts["project_commands"] and "create_file" in menu
            assert binding["continued_from_turn"] == original
            refused = turns["failure-again"]
            question = "为什么刚才又停下了？"
            # Two identical, independent user submissions. Neither question
            # may become the interrupted task or claim its correction budget.
            tasks = {task}
            for stage in ("why", "why-again"):
                requests, facts, menu, binding = run(stage, question, [answer(stage,question)])
                assert binding["explanation_only"] and not binding.get("continued_from_turn")
                assert binding.get("task_id") and binding["task_id"] not in tasks, stage
                tasks.add(binding["task_id"])
                assert not requests[0].get("tools") and not menu
                assert not any(facts.get(k) for k in ("native_commands","project_commands","output_writable","allow_plan"))
                if stage == "why":
                    outcomes = list(context_values(requests[0], "previous_turn_outcome"))
                    assert outcomes and outcomes[-1]["status"] == "failed" and outcomes[-1]["tool_receipts"] == 0
                    assert outcomes[-1]["turn_id"] == refused and outcomes[-1]["thread_id"] == thread_id
                assert records(profile) == baseline and list(output.iterdir()) == [output/"initial.md"]
            assert len({charges[s][0]["task"] for s in ("failure", "why", "why-again")}) == 3

            # The unsafe historical operations are never issued. Their positions
            # become local lookups of neutral receipt markers, including the two
            # commands. Every publication here is new fixture text only.
            groups, content = local_plan(project, batches, "summary.md")
            plan = [[call(name,key,**args) for key,name,args,_ in group] for group in groups]
            expected = {"call_"+key:ok for group in groups for key,_,_,ok in group}
            denied = call("read_file","reconstructed",path="@output/summary.md",line_count=1)
            prompt = "继续"
            print("Reconstructed final out-of-scope read after explicit continuation. Historical commands executed 0.",
                  flush=True)
            plan += [[denied], answer("corrected",prompt)]
            requests, facts, menu, binding = run("resume", prompt, plan)
            assert binding["task_id"] == task and not binding.get("explanation_only")
            assert binding["continued_from_turn"] == refused
            assert refused not in (original, turns["why"], turns["why-again"])
            assert charges["failure"][0]["task"] == charges["failure-again"][0]["task"] == charges["resume"][0]["task"]
            assert facts["output_parts"] and facts["project_commands"] and {"read_file","create_file"} <= menu
            before, corrected = requests[-2:]
            def history(body):
                return [i for i in body["input"] if i.get("type") in ("function_call","function_call_output")]
            assert history(before) == history(corrected) and before["tools"] == corrected["tools"]
            assert any(i.get("role") == "developer" and i not in before["input"] for i in corrected["input"])
            for kind in ("function_call","function_call_output"):
                assert [i["call_id"] for i in history(corrected)
                        if i["type"] == kind and i["call_id"] in expected] == list(expected)
            assert denied["call_id"] not in str(peer.calls)
            rows = records(profile)
            assert all(row in rows for row in baseline) and not any(r["id"] == denied["call_id"] for r in rows)
            current = [row for row in rows if row["id"] in expected]
            turn, = {row["turn"] for row in current}
            assert turn and all((r["thread"],r["session"]) == (thread_id,actor) for r in current)
            verify_terminal(profile/"codex",thread_id,turn,expected,"ack-"+prompt)
            assert (output/"summary.md").read_bytes() == content
            assert (output/"initial.md").read_bytes() == b"Initial report\n"
            assert {p.name for p in output.iterdir()} == {"initial.md","summary.md"}
            ledger = usage()
            assert [u["retry"] for u in ledger] == [False]*(len(ledger)-1)+[True]
            assert len({u["request_id"] for u in ledger}) == len(ledger) >= len(plan)
            print("PASS last failed attempt, separate budgets for both questions, restored task, "
                  "62 paired receipts, 10 parts, one native correction")
        finally:
            peer.shutdown()
            worker.join()


if __name__ == "__main__":
    main()
