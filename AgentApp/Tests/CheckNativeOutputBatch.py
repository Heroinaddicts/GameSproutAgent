"""Real AgentApp + packaged GameSproutCodex + loopback Responses, with a cold restart."""
import argparse
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading

from CheckNativeMemoryIsolation import LARGE, Responses, assert_private_home, encode, prepare_driver
from BudgetRelayTests import read_facts
from NativeCorrectionTests import HEADER
from OutputBatchTests import call, frames, packets


PROMPT = "游戏是不是有个捏脸，逆向分析，给我一份非常详细的报告"
FOLLOW = "继续"
CONTENTS = {name + ".txt": "fixture-evidence-" + name for name in ("alpha", "beta", "gamma", "delta")}
REPORT = "# Inventory\n" + "\n".join(CONTENTS.values()) + "\n"
TARGET = "@output/report.md"


def reads(*names):
    return [call("read_file", name, path=name + ".txt", line_count=10) for name in names]


def answer(stage, prompt):
    return [dict(type="message", id="msg_" + stage, role="assistant", status="completed",
                 content=[dict(type="output_text", text="ack-" + prompt)])]


def mixed(stage):
    return [call("read_file", stage + "_read", path="alpha.txt", line_count=10),
            call("create_file", stage + "_write", path="@output/rejected.md", content="never-publish")]


class Peer(Responses):
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        peer = self.server
        peer.forwarded_correction |= HEADER in self.headers
        peer.calls.append((self.path, request))
        if self.path == "/v1/responses/input_tokens":
            return self.reply(encode({"input_tokens": 316}))
        if self.path != "/v1/responses" or not request.get("stream") or not peer.plan:
            return self.send_error(400, "Unexpected inference")
        items = peer.plan.pop(0)
        if callable(items):
            items = items(request)
        events = frames(*items)
        for event in (events[0], events[-1]):
            event["response"]["id"] = f"resp_{peer.stage}_{len(peer.calls)}"
        self.reply(packets(*events), "text/event-stream")


def records(profile):
    return [json.loads(p.read_bytes()) for p in (profile / "project-tool-runs").glob("*/*.json")]


def paired(request, selected):
    ids = [item["call_id"] for item in selected]
    rows = [item for item in request["input"] if item.get("call_id") in ids]
    for kind in ("function_call", "function_call_output"):
        assert [item["call_id"] for item in rows if item["type"] == kind] == ids, (kind, rows)
    for tool in selected:
        output, = [item["output"] for item in rows if item["call_id"] == tool["call_id"]
                   and item["type"] == "function_call_output"]
        path = json.loads(tool["arguments"])["path"]
        assert CONTENTS[path] in str(output), (tool, output)


def check_usage(profile, retries):
    journal = profile / "budget/provider-usage.jsonl"
    usage = [json.loads(line) for line in journal.read_bytes().splitlines()]
    assert [row["retry"] for row in usage] == retries, usage
    assert len({row["request_id"] for row in usage}) == len(retries)
    assert len({row["task"] for row in usage}) == 1, "Cold continuation changed the task budget"
    assert all((r["input"], r["output"]) == (300, 22) for r in usage), usage


def publication_receipt(request, publication):
    output, = [item["output"] for item in request["input"] if item.get("type") == "function_call_output"
               and item.get("call_id") == publication["call_id"]]
    text = output if isinstance(output, str) else output[-1]["text"]
    receipt = json.loads(text[text.index("{"):])
    assert receipt["ok"] is True and receipt["path"] == json.loads(publication["arguments"])["path"], receipt
    return Path(receipt["output_path"])


def exercise(agent, driver, exe, root, peer, scenario):
    command, env = prepare_driver(agent, driver, exe, root)
    project, profile = root / "a", root / "profile"
    home = profile / "codex"
    home.mkdir()
    project.mkdir()
    for path, content in CONTENTS.items():
        (project / path).write_text(content, encoding="utf-8")
    (home / "config.toml").write_text(
        'check_for_update_on_startup=false\n[analytics]\nenabled=false\n[features]\nplugins=false\n'
        f'[projects.{json.dumps(str(project), ensure_ascii=False)}]\ntrust_level="trusted"\n', encoding="utf-8")
    (profile / "projects.json").write_bytes(encode(dict(version=1, activeProject="a", executionMode="serial",
        projects=[dict(id="a", name="Fixture", path=project.as_posix())])))
    service = dict(id="provider-a", name="Local fixture", model="fixture-a", contextWindow=LARGE, retryLimit=1,
                   baseUrl=f"http://127.0.0.1:{peer.server_port}/v1")
    (profile / "model-services.json").write_bytes(encode(dict(version=2, defaultId=service["id"], profiles=[service])))

    def run(stage, prompt, plan, failure=False):
        peer.stage, peer.calls, peer.plan = stage, [], list(plan)
        peer.forwarded_correction = False
        environment = dict(env, AGENT_BATCH_PROMPT=prompt)
        if failure:
            environment["AGENT_BATCH_EXPECT_FAILURE"] = "1"
        child = subprocess.run(command, env=environment, cwd=root, timeout=40, capture_output=True)
        assert_private_home(env)
        log = child.stdout + child.stderr
        (root / (stage + ".log")).write_bytes(log)
        paths = [p for p, _ in peer.calls]
        print(stage, "exit", child.returncode, "requests", paths, flush=True)
        expected = b"Verified terminal refusal" if failure else b"Memory isolation turns finished"
        assert child.returncode == 0 and expected in log, log[-2000:]
        assert not peer.plan and paths == ["/v1/responses/input_tokens", "/v1/responses"] * len(plan), paths
        assert not peer.forwarded_correction, "A private native correction header reached the provider"
        requests = [r for path, r in peer.calls if path == "/v1/responses"]
        if stage != "begin":
            first, corrected = requests[:2]
            # Authorization is out of band. No invented call or receipt may be
            # appended to the model history to induce its single correction.
            def calls(body):
                return [i for i in body["input"] if i.get("type") in ("function_call","function_call_output")]
            assert calls(corrected) == calls(first)
            assert first["tools"] == corrected["tools"]
            guidance = "export_command" if stage == "target" else "read_file"
            assert any(i.get("role")=="developer" and i not in first["input"] and
                       guidance in str(i) for i in corrected["input"]), "Missing correction guidance"
        session, = json.loads((profile / "sessions.json").read_bytes())["sessions"]
        for body in requests:
            assert prompt in str(body["input"]), (stage, body["input"][-1])
            facts, = [read_facts(item) for item in body["input"] if item.get("role") == "user"
                      and "<agent_runtime_context>" in str(item.get("content"))]
            assert facts["output_only"] and facts["output_parts"] and "output_parts_required" not in facts, facts
            menu = {tool["name"] for tool in body["tools"] if tool["type"]=="function" and not tool.get("namespace")}
            assert {"read_file", "create_file"} <= menu and not menu.intersection({"edit_file", "run_project_command"}), menu
            if stage == "target":
                assert "export_command" in menu and facts["output_writable"] is True, facts
                assert facts["output_filename"] == "核验.txt" and Path(facts["output_directory"]) == project / "Output", facts
        for _, body in peer.calls:
            assert "never-publish" not in str(body) and "rejected.md" not in str(body)
            for item in body["input"]:
                if item.get("type") in ("function_call", "function_call_output"):
                    assert item["call_id"] in {"call_"+k.removesuffix(".txt") for k in CONTENTS} | {"call_report"}

        assert session["threadId"] and session["projectId"] == "a"
        return requests, (session["id"], session["threadId"])

    if scenario == "target":
        prompt = "请把项目文件列表导出为 核验.txt。"
        target = "@output/核验.txt"
        content = "\n".join(sorted(CONTENTS)) + "\n"
        rejected = call("export_command", "bad_target", path=target, command="echo not-run", inputs=[])
        publication = call("create_file", "report", path=target, content=content)
        requests, identity = run("target", prompt, [[rejected], [publication], answer("target", prompt)])
        check_usage(profile, [False, True, False])
        for _, body in peer.calls:
            assert rejected["call_id"] not in str(body) and "echo not-run" not in str(body)
        first, corrected, final = requests
        assert not any(i.get("call_id") for body in (first, corrected) for i in body["input"])
        assert [(i["type"],i["call_id"]) for i in final["input"] if i.get("call_id")] == [
            ("function_call",publication["call_id"]), ("function_call_output",publication["call_id"])]
        report = project / "Output/核验.txt"
        assert publication_receipt(final, publication) == report
        row, = records(profile)
        assert row["id"] == publication["call_id"] and row["name"] == publication["name"], row
        assert row["status"] == "completed" and row["turn"] and (row["session"],row["thread"]) == identity, row
        assert row["args"] == json.loads(publication["arguments"]), row
        assert Path(json.loads(row["output"])["output_path"]) == report
        assert report.read_bytes() == content.encode()
        assert {p for p in project.rglob("*") if p.is_file()} == {report, *(project / name for name in CONTENTS)}
        assert all((project / name).read_bytes() == value.encode() for name, value in CONTENTS.items())
        return

    if scenario == "repeat":
        run("repeat", PROMPT, [mixed("first"), mixed("again")], failure=True)
        check_usage(profile, [False, True])
        assert not records(profile) and not (project / "Output").exists()
        assert not list(project.rglob("*.md"))
        return

    first, second = reads("alpha", "beta"), reads("gamma", "delta")
    requests, identity = run("begin", PROMPT, [first, answer("begin", PROMPT)])
    check_usage(profile, [False, False])
    paired(requests[1], first)
    before = records(profile)
    assert len(before) == 2 and not list(project.rglob("*.md")), before
    publication = call("create_file", "report", path=TARGET, content=REPORT)
    requests, restored = run("resume", FOLLOW, [mixed("blocked"), second, [publication], answer("resume", FOLLOW)])
    assert restored == identity, (identity, restored)
    check_usage(profile, [False, False, False, True, False, False])
    paired(requests[2], second)
    report = project / "Output/report.md"
    assert publication_receipt(requests[3], publication) == report
    rows = records(profile)
    assert len(rows) == 5 and all(row in rows for row in before), "Unexpected side effect or replay"
    indexed = {row["id"]: row for row in rows}
    expected = [*first, *second, publication]
    assert set(indexed) == {item["call_id"] for item in expected}, list(indexed)
    for item in expected:
        row = indexed[item["call_id"]]
        assert row["status"] == "completed" and row["name"] == item["name"], row
        assert (row["session"], row["thread"]) == identity, row
        assert row["args"]["path"] == json.loads(item["arguments"])["path"], row
    turns = [indexed[t["call_id"]]["turn"] for t in expected]
    assert all(turns) and turns[0] == turns[1] != turns[2] == turns[3] == turns[4], turns
    assert report.read_bytes() == REPORT.encode() and list(project.rglob("*.md")) == [report]
    assert all((project / name).read_text(encoding="utf-8") == content for name, content in CONTENTS.items())
    assert Path(json.loads(indexed["call_report"]["output"])["output_path"]) == report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent", type=Path)
    parser.add_argument("driver", type=Path)
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--keep", action="store_true", help="Keep isolated profiles for local debugging")
    args = parser.parse_args()
    exe = args.agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    if not exe.is_file():
        parser.error("Missing packaged GameSproutCodex")
    args.scratch.mkdir(parents=True, exist_ok=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            for scenario in ("resume", "repeat", "target"):
                prefix = scenario + "-"
                if args.keep:
                    root = Path(tempfile.mkdtemp(prefix=prefix, dir=args.scratch.resolve()))
                    print(root, flush=True)
                    exercise(args.agent.resolve(), args.driver.resolve(), exe.resolve(), root, server, scenario)
                else:
                    with tempfile.TemporaryDirectory(prefix=prefix, dir=args.scratch.resolve()) as directory:
                        exercise(args.agent.resolve(), args.driver.resolve(), exe.resolve(), Path(directory), server, scenario)
        finally:
            server.shutdown()
            worker.join()
