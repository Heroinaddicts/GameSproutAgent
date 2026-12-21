"""Real AgentApp + packaged GameSproutCodex + loopback Responses, with a cold restart."""
import argparse
from http.server import ThreadingHTTPServer
import json
import os
import re
from pathlib import Path
import subprocess
import tempfile
import threading

from SessionTaskFixture import temporary_directory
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

    allowed_ids = {"call_"+k.removesuffix(".txt") for k in CONTENTS} | {"call_report"}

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
            guidance = "export_command" if stage == "target" else "at most one authorized tool call"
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
                    assert item["call_id"] in allowed_ids

        assert session["threadId"] and session["projectId"] == "a"
        return requests, (session["id"], session["threadId"])

    if scenario == "draft":
        prompt = "在 Service/extension 里新增一个 Go 函数并构建"
        (project/"Service/extension").mkdir(parents=True)
        path = "Service/extension/chapter.go"
        text = "".join(chr(0x4e00+i) for i in range(4096))
        stage = call("ticket_stage_text","chinese_stage",path=path,text=text,kind="file")
        stage["arguments"] = json.dumps(dict(path=path,text=text,kind="file"),ensure_ascii=False)
        traces, parts, calls = [], [], [stage]

        def consume(request):
            source = calls[-1]
            output, = [item["output"] for item in request["input"] if item.get("type")=="function_call_output"
                       and item["call_id"]==source["call_id"]]
            raw = output if isinstance(output,str) else output[-1]["text"]
            payload = raw[raw.index("{"):]
            result = json.loads(payload)
            assert result["ok"] and result["path"]==path and result["draft_id"]
            traces.append(result)
            pos = 0
            if source["name"]=="ticket_read_draft":
                assert len(payload.encode())<=10000 and result["kind"]=="file"
                assert result["draft_id"]==traces[0]["draft_id"] and result["length"]==len(text)
                start = json.loads(source["arguments"])["offset"]
                parts.append(result["text"])
                pos=result["next_offset"]
                assert result["text"] and start==sum(map(len,parts[:-1]))
                if pos==-1:
                    assert start+len(result["text"])==len(text)
                    return answer("draft",prompt)
                assert start<pos==start+len(result["text"])<len(text)
            page = call("ticket_read_draft",f"draft_{pos}",path=path,draft_id=result["draft_id"],offset=pos)
            calls.append(page)
            return [page]

        # Stop after staging and reading. Missing actual edits must still fail host acceptance.
        peer.stage,peer.calls,peer.plan = "native-draft",[],[[stage],consume,consume,consume]
        peer.forwarded_correction = False
        child = subprocess.run(command,env=dict(env,AGENT_BATCH_PROMPT=prompt,AGENT_BATCH_EXPECT_FAILURE="1"),
                               cwd=root,capture_output=True,timeout=40)
        log=child.stdout+child.stderr
        (root/"native-draft.log").write_bytes(log)
        assert_private_home(env)
        assert child.returncode==0 and b"Verified terminal refusal" in log, log[-1600:]
        assert not peer.forwarded_correction and not peer.plan and len(traces)==3
        assert [p for p,_ in peer.calls]==["/v1/responses/input_tokens","/v1/responses"]*4
        assert len(parts)==2 and "".join(parts).encode()==text.encode() and not (project/path).exists()
        persisted = records(profile)
        assert sorted(r["id"] for r in persisted)==sorted(c["call_id"] for c in calls),persisted
        assert all(r["status"]=="completed" for r in persisted)
        print("Verified ticket_read_draft next_offset through native Responses",list(map(len,parts)),flush=True)
        return
    if scenario == "chinese":
        # Six 520-character rows fit in a 10,000-byte receipt, seven cannot.
        # Read only what the loopback provider actually receives from the native kernel.
        rows = [chr(0x4e00+i)*520 for i in range(20)]
        payload = "\n".join(rows).encode()
        (project/"chapter.txt").write_bytes(payload)
        positions = (1,7,13,19)
        pages = [call("read_file",f"page_{n}",path="chapter.txt",start_line=n,line_count=100) for n in positions]
        allowed_ids = {page["call_id"] for page in pages}
        requests, _ = run("begin",PROMPT,[[page] for page in pages]+[answer("chapter",PROMPT)])
        pieces = []
        for index,page in enumerate(pages):
            response = requests[index+1]["input"]
            output, = [r["output"] for r in response if r.get("type")=="function_call_output"
                       and r["call_id"]==page["call_id"]]
            text = output if isinstance(output,str) else "".join(item["text"] for item in output)
            assert "tokens truncated" not in text and "…" not in text and "\ufffd" not in text
            matches = re.findall(r"chapter\.txt:(\d+): ([\u4e00-\u9fff]+)",text)
            start = positions[index]
            following = positions[index+1] if index+1<len(pages) else 0
            assert [int(n) for n,line in matches]==list(range(start,following or len(rows)+1)), text[-240:]
            assert re.findall(r"下一页 start_line=(\d+)",text)==([str(following)] if following else [])
            pieces.extend(line for n,line in matches)
        assert "\n".join(pieces).encode()==payload
        print("Reassembled",len(payload),"UTF-8 bytes from",len(pages),"native provider requests",flush=True)
        return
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

    if scenario in ("repeat", "pair"):
        corrected = mixed("again") if scenario=="repeat" else reads("gamma","delta")
        run(scenario, PROMPT, [mixed("first"), corrected], failure=True)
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
    requests, restored = run("resume", FOLLOW, [mixed("blocked"), second[:1], second[1:], [publication], answer("resume", FOLLOW)])
    assert restored == identity, (identity, restored)
    check_usage(profile, [False, False, False, True, False, False, False])
    paired(requests[2], second[:1])
    assert not any(item.get("call_id")==second[1]["call_id"] for item in requests[2]["input"])
    paired(requests[3], second)
    report = project / "Output/report.md"
    assert publication_receipt(requests[4], publication) == report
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
    parser.add_argument("--chinese-pages",action="store_true")
    args = parser.parse_args()
    exe = args.agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    if not exe.is_file():
        parser.error("Missing packaged GameSproutCodex")
    args.scratch.mkdir(parents=True, exist_ok=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            scenarios = ("chinese","draft") if args.chinese_pages else ("resume", "repeat", "pair", "target")
            for scenario in scenarios:
                prefix = scenario + "-"
                if args.keep:
                    root = Path(tempfile.mkdtemp(prefix=prefix, dir=args.scratch.resolve()))
                    print(root, flush=True)
                    exercise(args.agent.resolve(), args.driver.resolve(), exe.resolve(), root, server, scenario)
                else:
                    with temporary_directory(prefix=prefix, dir=args.scratch.resolve()) as directory:
                        exercise(args.agent.resolve(), args.driver.resolve(), exe.resolve(), Path(directory), server, scenario)
        finally:
            server.shutdown()
            worker.join()
