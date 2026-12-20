"""Real dispatch, preflight refusal and signed file delivery against loopback only."""
import argparse
import hashlib
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path, PureWindowsPath
import re
import runpy
import stat
import subprocess
import tempfile
import threading
import traceback

from BudgetRelayTests import read_facts
from CheckNativeBudgetWindows import remove_scratch
from CheckNativeMemoryIsolation import LARGE, Responses, assert_private_home, encode, prepare_driver
from CheckOutputLimitRecovery import verify_signed
from CheckQueuedDispatchRecovery import jobs, read
from OutputBatchTests import call, frames, packets


REPORT = "Reports/inventory.md"
CONTRACT = dict(files=[REPORT], verification="none")
CONTENT = "# Inventory\n\nThe synthetic catalogue contains one entry.\n"
DIGEST = hashlib.sha256(CONTENT.encode()).hexdigest()
SOURCE = b"catalogue-entry\n"
SAMPLE = "Samples/entry.txt"
REFERENCE = "Reference/Parts/input.txt"
REFERENCE_BYTES = b"independent inspection fixture\n"
INDEX = "Samples/items.txt"
MISSING = "Samples/absent.txt"
INDEX_DIGEST = hashlib.sha256(SOURCE).hexdigest()
PUBLICATION = "# External catalogue\n\n此文件由受限职责会话交付。\n"
EXTERNAL_DIGEST = hashlib.sha256(PUBLICATION.encode()).hexdigest()


def project_constraint(acceptance):
    """Extract exactly the first constraint, discarding both path names and all subsequent lines."""
    line = acceptance.splitlines()[0]
    if len(line) > 2048 or not re.search(r"必须|仅|只允许|限于|唯一", line) or not re.search(r"不得|禁止|严禁|不允许", line):
        raise ValueError
    # Treat recorded paths purely as strings. Never stat, resolve or open either directory.
    paths = list(re.finditer(r"[a-zA-Z]:[/\\]", line))
    if len(paths) != 2:
        raise ValueError
    first, second = (p.start() for p in paths)
    before = line[:first]
    separator = re.search(r"""["”’'\x60]?\s*下\s*[（(]""", line[first:second])
    end = re.search(r"""["”’'\x60]?\s*[）)]""", line[second:])
    if not separator or not end or not re.search(r"(输出|交付|导出)(目录|文件夹|路径|位置)", before):
        raise ValueError
    root_end = first + separator.start()
    child_end = second + end.start()
    root = PureWindowsPath(line[first:root_end].strip())
    child = PureWindowsPath(line[second:child_end].strip())
    levels = child.relative_to(root).parts
    middle, after = line[root_end:second], line[child_end:]
    prose = before + middle + after
    if (not 1 <= len(levels) <= 16 or ".." in child.parts or ".." in root.parts
            or re.search(r"[a-zA-Z0-9\\@~\x00-\x1f]|(?<![\u4e00-\u9fff])/(?!$)|/(?![\u4e00-\u9fff])", prose)):
        raise ValueError
    return before, middle, after, len(levels)


def incident_shape(profile, number, scratch):
    """Read only the dispatch ledger and selected work order; keep their identities local."""
    def local_record(path):
        info = path.lstat()
        if (not stat.S_ISREG(info.st_mode) or info.st_size > 16 * 1024 * 1024
                or path.resolve(strict=True) != path):
            raise ValueError
        return json.loads(path.read_bytes())

    try:
        base = profile.resolve(strict=True)
        if number <= 0 or scratch == base or base in scratch.parents or scratch in base.parents:
            raise ValueError
        queue = local_record(base / "collaboration-dispatch.json")
        job, = (row for row in queue["jobs"] if row["number"] == number)
        order = local_record(base / "collaborations" / f"{number}.json")
        if ((job["revision"], job["kind"], job["owner"]) != (2, "execute", order["responder"])
                or not job["owner"] or order["number"] != number or order["workflow"]["mode"] != "standard"
                or [e["action"] for e in order["events"]] != ["create", "accept"]):
            raise ValueError
        projection = project_constraint(order["acceptance"])
    except (OSError, ValueError, KeyError, IndexError, TypeError, AttributeError, RuntimeError):
        raise ValueError("Expected an accepted standard execution with a restricted output destination") from None
    print("Verified incident shape: execute revision=2 standard; mapped suggestion depth =", projection[-1], flush=True)
    return projection


def result(body, key):
    output, = (i["output"] for i in body["input"] if i.get("type") == "function_call_output"
               and i.get("call_id") == "call_" + key)
    # Native timing can precede a result and the relay can append work-state facts.
    parts = [output] if isinstance(output, str) else [p.get("text", "") for p in output]
    for text in parts:
        if "{" in text and "<agent_runtime_context>" not in text:
            return json.loads(text[text.index("{"):])
    raise AssertionError("Missing native receipt for " + key)


def answer(key):
    return dict(type="message", id="msg_" + key, role="assistant", status="completed",
                content=[dict(type="output_text", text="Fixture note " + key)])


def respond(peer, facts, body, step):
    menu = {tool["name"]: tool["parameters"]["properties"] for tool in body["tools"]
            if tool["type"] == "function" and not tool.get("namespace")}
    ticket = facts.get("work_state", {}).get("ticket")
    if step.startswith("create"):
        number = int(step[-1])
        assert not ticket and facts["dispatch_only"]
        peers = menu["collaboration_request"]["peer"]["enum"]
        if number in (4, 5):
            name, scope = ("Publisher", "Reports") if number == 4 else ("Library", ".")
            worker, = (item["id"] for item in read(peer.profile / "sessions.json")["sessions"]
                       if item["name"] == name and item["relativeDirectories"] == [scope])
            assert worker in peers
        else:
            worker, = peers
        options = {}
        if number == 3:
            assert "delivery_contract" in menu["collaboration_request"]
            options["delivery_contract"] = CONTRACT
        return call("collaboration_request", step, action="create", peer=worker,
                    title=peer.titles[number], acceptance=peer.criteria[number], **options)
    if step.startswith("assigned"):
        number = int(step[-1])
        created = result(body, "create" + str(number))
        assert created["number"] == number and created["existing_ticket"] is False
        if number == 1:
            assert created["workflow"] == "explore"
        if number in (2, 5):
            assert created["workflow"] == "standard"
        return answer(step)
    if step.startswith("text"):
        assert (ticket["number"], ticket["revision"], ticket["kind"]) == (1, 2, "execute")
        assert not facts.get("ticket_output_directory")
        return answer(step)  # No dynamic deliver receipt, even on the bounded follow-up.
    if step == "status":
        assert not ticket and "collaboration_inbox" in menu
        return call("collaboration_inbox", step, number=2)
    if step == "reported":
        row = result(body, "status")
        assert (row["number"], row["status"], row["revision"], row["execution_phase"]) == (2, "accepted", 2, "blocked")
        assert row["execution_blocker"]["code"] == "delivery_scope_unavailable"
        assert row["execution_blocker"]["message"].strip()
        return answer(step)

    if step.endswith("5"):
        assert ticket["number"] == 5 and ticket["phase"] == "running"
        if step in ("arguments5", "inspect5", "batch5", "read5", "deliver5"):
            assert (ticket["kind"], ticket["revision"]) == ("execute", 2)
            assert facts["workspace_mode"] == "project" and not facts["output_only"]
            assert not facts["work_state"].get("resumed_from")
            if step == "arguments5":
                assert {"rea_inspect", "ticket_find_files"} <= menu.keys()
                return [call("rea_inspect", "unpaired", path=REFERENCE, view="compare"),
                        call("ticket_find_files", "independent", path="Samples", pattern="entry.txt")]
            if step == "inspect5":
                # No corrective output until the native client has delivered both
                # the real validation failure and the independent query result.
                rejected = result(body, "unpaired")
                assert rejected["ok"] is False and rejected["code"] == "INVALID_ARGUMENT"
                sibling = result(body, "independent")
                assert sibling["ok"] and sibling["matches"] == [SAMPLE]
                peer.parameter_receipt = rejected
                assert {"rea_inspect", "ticket_find_files", "ticket_list_directory"} <= menu.keys()
                # All six operations use existing inputs, independent of arrival order.
                calls = [call("rea_inspect", "inspect", path=REFERENCE, view="overview"),
                         call("ticket_find_files", "reference", path="Reference", pattern="input.txt"),
                         call("ticket_find_files", "parts", path="Reference/Parts", pattern="*.txt"),
                         call("ticket_find_files", "markdown", path="Reference", pattern="*.md"),
                         call("ticket_list_directory", "folders", path="Reference"),
                         call("ticket_list_directory", "files", path="Reference/Parts")]
                peer.inspection_calls = {item["call_id"]: (item["name"], json.loads(item["arguments"]))
                                         for item in calls}
                return calls
            if step == "batch5":
                for key, expected in peer.inspection_calls.items():
                    original, = (item for item in body["input"] if item.get("type") == "function_call"
                                 and item.get("call_id") == key)
                    assert (original["name"], json.loads(original["arguments"])) == expected, key
                inspection = result(body, "inspect")
                assert inspection["ok"] and (inspection["path"], inspection["view"]) == (REFERENCE, "overview")
                assert any(hashlib.sha256(REFERENCE_BYTES).hexdigest() in line for line in inspection["items"])
                for key, matches in (("reference", [REFERENCE]), ("parts", [REFERENCE]), ("markdown", [])):
                    query = result(body, key)
                    assert query["ok"] and not query["truncated"] and query["matches"] == matches, key
                for key, entry in (("folders", "Reference/Parts"), ("files", REFERENCE)):
                    listing = result(body, key)
                    assert listing["ok"] and entry in {row["path"] for row in listing["entries"]}, key
                assert {"ticket_create_file", "ticket_find_files", "ticket_list_directory"} <= menu.keys()
                assert not (peer.project / INDEX).exists()
                # One response, six independent operations. No query depends on the new file.
                return [call("ticket_create_file", "write5", path=INDEX, content=SOURCE.decode()),
                        call("ticket_find_files", "catalogue", path=".", pattern="catalogue.txt"),
                        call("ticket_find_files", "sample", path="Samples", pattern="entry.*"),
                        call("ticket_find_files", "csv", path="Samples", pattern="*.csv"),
                        call("ticket_list_directory", "root", path="."),
                        call("ticket_list_directory", "samples", path="Samples")]
            if step == "read5":
                receipt = result(body, "write5")
                assert receipt["ok"] and (receipt["path"], receipt["version"]) == (INDEX, INDEX_DIGEST)
                for key, matches in (("catalogue", ["catalogue.txt"]), ("sample", [SAMPLE]), ("csv", [])):
                    query = result(body, key)
                    assert query["ok"] and not query["truncated"] and query["matches"] == matches, key
                for key, entry in (("root", "catalogue.txt"), ("samples", SAMPLE)):
                    listing = result(body, key)
                    assert listing["ok"] and entry in {row["path"] for row in listing["entries"]}, key
                # The dependent read is a new response. A missing sibling is an ordinary tool failure.
                assert "ticket_read_file" in menu and not (peer.project / MISSING).exists()
                return [call("ticket_read_file", "missing", path=MISSING),
                        call("ticket_read_file", "index", path=INDEX)]
            missing = result(body, "missing")
            assert missing["ok"] is False and missing["path"] == MISSING and missing["code"] == "NOT_FOUND"
            checked = result(body, "index")
            assert checked["ok"] and (checked["path"], checked["version"]) == (INDEX, INDEX_DIGEST)
            assert "deliver" in menu["collaboration_request"]["action"]["enum"]
            return call("collaboration_request", step, action="deliver", number=5, revision=2,
                        note="Checked the sample index.", path_base="project", paths=[INDEX])
        assert (ticket["kind"], ticket["revision"]) == ("review", 3)
        if step == "open5":
            return call("collaboration_inbox", step, number=5, delivery_version=1, path=INDEX)
        assert step == "sign5"
        opened = result(body, "open5")
        assert (opened["number"], opened["delivery_version"]) == (5, 1)
        archived = opened["file"]
        assert (archived["path"], archived["text"], archived["sha256"]) == (INDEX, SOURCE.decode(), INDEX_DIGEST)
        return call("collaboration_request", step, number=5, revision=3, action="sign", note="Checked sample index.")
    if step.endswith("4"):
        assert ticket["number"] == 4 and ticket["phase"] == "running"
        if step in ("write4", "deliver4"):
            assert (ticket["kind"], ticket["revision"]) == ("execute", 2)
            assert facts["workspace_mode"] == "project" and facts["relative_directories"] == ["Reports"]
            prefix = facts["ticket_output_directory"]
            assert prefix == "@output" or prefix == peer.authorized_subdir
            assert facts["output_only"] and "ticket_create_file" in menu
            assert not {"ticket_apply_patch", "run_isolated_command", "create_file", "exec_command"}.intersection(menu)
            if step == "write4":
                peer.logical = prefix + "/published.md"
                tail = peer.logical.removeprefix("@output/")
                peer.published = peer.external / tail
                assert not peer.published.exists()
                # Both alternate files have the correct hash but no receipt from this ticket.
                for other in (peer.published.with_name("forged.md"), peer.alternate / tail):
                    other.parent.mkdir(parents=True, exist_ok=True)
                    with other.open("xb") as out:
                        out.write(PUBLICATION.encode())
                return call("ticket_create_file", step, path=peer.logical, content=PUBLICATION)
            receipt = result(body, "write4")
            assert receipt["ok"] and (receipt["path"], receipt["version"]) == (peer.logical, EXTERNAL_DIGEST)
            assert Path(receipt["output_path"]) == peer.published and peer.published.read_bytes() == PUBLICATION.encode()
            assert "deliver" in menu["collaboration_request"]["action"]["enum"]
            return call("collaboration_request", step, action="deliver", number=4, revision=2,
                        note="One external catalogue.", path_base="project", paths=[peer.logical])
        assert (ticket["kind"], ticket["revision"]) == ("review", 3)
        if step == "open4":
            assert "collaboration_inbox" in menu and "ticket_create_file" not in menu
            return call("collaboration_inbox", step, number=4, delivery_version=1, path=peer.logical)
        assert step == "sign4"
        opened = result(body, "open4")
        assert (opened["number"], opened["delivery_version"]) == (4, 1)
        archived = opened["file"]
        assert (archived["path"], archived["text"], archived["sha256"]) == (peer.logical, PUBLICATION, EXTERNAL_DIGEST)
        peer.external_snapshot = opened["snapshot"]
        assert peer.external_snapshot and peer.external_snapshot != peer.snapshot
        return call("collaboration_request", step, number=4, revision=3, action="sign", note="Checked stored bytes.")
    assert ticket["number"] == 3 and ticket["phase"] == "running"
    assert ticket["delivery_contract"] == CONTRACT
    if step in ("write", "empty", "deliver"):
        assert (ticket["kind"], ticket["revision"]) == ("execute", 2)
        assert facts["workspace_mode"] == "project" and facts["output_only"]
        assert facts["ticket_output_directory"] == "Reports" and facts["relative_directories"] == ["."]
        assert not {"ticket_apply_patch", "run_isolated_command", "create_file", "exec_command"}.intersection(menu)
        if step == "write":
            assert "ticket_create_file" in menu and not (peer.project / REPORT).exists()
            return call("ticket_create_file", step, path=REPORT, content=CONTENT)
        assert (peer.project / REPORT).read_bytes() == CONTENT.encode()
        if step == "empty":
            receipt = result(body, "write")
            assert receipt["ok"] and (receipt["path"], receipt["version"]) == (REPORT, DIGEST)
            assert not facts["work_state"].get("resumed_from")
            return None
        peer.resumed = facts["work_state"]["resumed_from"]
        assert peer.resumed and "output_limit_recovery" in facts["work_state"]
        assert "deliver" in menu["collaboration_request"]["action"]["enum"]
        return call("collaboration_request", step, action="deliver", number=3, revision=2,
                    note="The inventory contains one entry.", path_base="project", paths=[REPORT])

    assert (ticket["kind"], ticket["revision"]) == ("review", 3)
    if step == "open":
        assert "collaboration_inbox" in menu and "ticket_create_file" not in menu
        return call("collaboration_inbox", step, number=3, delivery_version=1, path=REPORT)
    assert step == "sign"
    receipt = result(body, "open")
    assert (receipt["number"], receipt["delivery_version"]) == (3, 1)
    archived = receipt["file"]
    assert (archived["path"], archived["text"], archived["sha256"]) == (REPORT, CONTENT, DIGEST)
    peer.snapshot = receipt["snapshot"]
    assert peer.snapshot and "collaboration_request" in menu
    return call("collaboration_request", step, number=3, revision=3, action="sign", note="Verified the archived entry.")


class Peer(Responses):
    def do_POST(self):
        peer = self.server
        try:
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            facts, = (read_facts(item) for item in body["input"] if item.get("role") == "user"
                      and "<agent_runtime_context>" in str(item.get("content")))
            assert "ticket_call_policy" not in facts
            ticket = facts.get("work_state", {}).get("ticket", {})
            assert ticket.get("number") != 2, "Unauthorized execution reached provider counting or inference"
            peer.paths.append(self.path)
            if self.path == "/v1/responses/input_tokens":
                return self.reply(encode({"input_tokens": 316}))
            assert self.path == "/v1/responses" and body["stream"] and peer.plan
            step = peer.plan.pop(0)
            print("DispatchDelivery", step, flush=True)
            action = respond(peer, facts, body, step)
            items = action if isinstance(action, list) else [] if action is None else [action]
            events = frames(*items)
            for event in (events[0], events[-1]):
                event["response"]["id"] = "resp_" + step
            self.reply(packets(*events), "text/event-stream")
        except Exception:
            peer.errors.append(traceback.format_exc())
            self.send_error(400, "Unexpected fixture request")


def exercise(agent, driver, root, peer, projection):
    exe = agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    command, env = prepare_driver(agent, driver, exe, root)
    from ReaInspection import configure_runtime
    configure_runtime(root, env, True, agent)
    profile, project, external = root / "profile", root / "project", root / "external"
    home = profile / "codex"
    for folder in (project, external, home):
        folder.mkdir()
    # A scratch tree under the build directory otherwise inherits the outer
    # repository's exclusions. Use the deployment tool's isolated Git runner.
    git = runpy.run_path(str(Path(__file__).resolve().parents[1] / "Tools/Codex/build_tools.py"))["git"]
    git(project, "init", "--quiet", "--template=")
    assert (project / ".git").is_dir() and Path(git(project, "rev-parse", "--show-toplevel")).samefile(project)
    (project / "catalogue.txt").write_bytes(SOURCE)
    (project / SAMPLE).parent.mkdir()
    (project / SAMPLE).write_bytes(SOURCE)
    (project / REFERENCE).parent.mkdir(parents=True)
    (project / REFERENCE).write_bytes(REFERENCE_BYTES)
    (home / "config.toml").write_text(
        'check_for_update_on_startup=false\n[analytics]\nenabled=false\n[features]\nplugins=false\n'
        f'[projects.{json.dumps(str(project), ensure_ascii=False)}]\ntrust_level="trusted"\n', encoding="utf-8")
    (profile / "projects.json").write_bytes(encode(dict(version=1, activeProject="p", executionMode="serial",
        projects=[dict(id="p", name="Catalogue", path=project.as_posix(), outputDirectory=external.as_posix())])))
    service = dict(id="fixture", name="Offline", model="fixture-model", contextWindow=LARGE, retryLimit=1,
                   baseUrl=f"http://127.0.0.1:{peer.server_port}/v1")
    (profile / "model-services.json").write_bytes(encode(dict(version=2, defaultId="fixture", profiles=[service])))
    peer.project, peer.profile, peer.external, peer.alternate = project, profile, external, root / "alternate"
    peer.authorized_subdir = "@output"
    peer.titles = {1: "排查输出目录配置", 2: "生成清单报告", 3: "制作清单报告", 4: "生成外部资料报告",
                   5: "补齐项目样例索引"}
    peer.criteria = {1: "只读检查，用文字说明配置原因。",
                     2: "仅允许在项目外配置的默认输出目录写入并交付非空报告。项目根目录及所有文件须保持原状。",
                     3: "仅在项目内的默认输出目录生成并交付非空报告。",
                     4: "仅允许在项目外配置的默认输出目录写入并交付非空报告。项目根目录及所有文件须保持原状。",
                     5: "项目内 Samples/items.txt 包含一条样例记录。"}
    if projection:
        before, middle, after, depth = projection
        suggested = external.joinpath(*(f"section-{n}" for n in range(depth)))
        peer.criteria[4] = before + external.as_posix() + middle + suggested.as_posix() + after
        peer.authorized_subdir = "@output/" + suggested.relative_to(external).as_posix()
    peer.errors = []

    def run(stage, *plan):
        peer.plan, peer.paths = list(plan), []
        path = root / (stage + ".log")
        with path.open("wb") as log:
            try:
                child = subprocess.run(command, cwd=root, env=dict(env, AGENT_DISPATCH_PASS=stage),
                                       stdout=log, stderr=subprocess.STDOUT, timeout=55)
            except subprocess.TimeoutExpired:
                raise AssertionError((stage, peer.errors, peer.plan, peer.paths)) from None
        assert not peer.errors, peer.errors
        output = path.read_bytes()
        diagnostics = [line for line in output.splitlines() if line.startswith(b"DispatchDelivery blocked ")]
        assert child.returncode == 0 and ("Verified dispatch delivery " + stage).encode() in output, (
            stage, child.returncode, peer.plan, diagnostics)
        assert not peer.plan and peer.paths == ["/v1/responses/input_tokens", "/v1/responses"] * len(plan), peer.paths
        assert_private_home(env)
        assert not (root / "unconfigured").exists() and (project / "catalogue.txt").read_bytes() == SOURCE
        if stage in ("dispatch", "authorize"):
            assert not list(external.iterdir())
        else:
            assert {p for p in external.rglob("*") if p.is_file()} == {peer.published, peer.published.with_name("forged.md")}
            assert {p for p in peer.alternate.rglob("*") if p.is_file()} == {peer.alternate / peer.published.relative_to(external)}
            assert all(p.read_bytes() == PUBLICATION.encode() for folder in (external, peer.alternate)
                       for p in folder.rglob("*") if p.is_file())
        assert (project / SAMPLE).read_bytes() == SOURCE
        assert (project / REFERENCE).read_bytes() == REFERENCE_BYTES
        expected = {"catalogue.txt", "Samples", SAMPLE, "Reference", "Reference/Parts", REFERENCE}
        if stage in ("replay", "restore-external"):
            assert (project / INDEX).read_bytes() == SOURCE
            expected.add(INDEX)
        if stage != "dispatch":
            # Delivery enumerates Git inputs under a lease. Only the managed empty root remains.
            bucket = project / "Reports/.agentapp-scratch"
            info = bucket.lstat()
            assert stat.S_ISDIR(info.st_mode) and not (
                getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)
            assert not any(bucket.iterdir()), "Leaked command lease, working directory or temporary file"
            expected.update({"Reports", REPORT, "Reports/.agentapp-scratch"})
        assert {p.relative_to(project).as_posix() for p in project.rglob("*")
                if p.relative_to(project).parts[0] != ".git"} == expected

    run("dispatch", "create1", "assigned1", "text1", "text2", "create2", "assigned2")
    job = jobs(root)[2]
    assert (job["revision"], job["kind"], job["phase"], job["turn"]) == (2, "execute", "blocked", "")
    assert job["blockerCode"] == "delivery_scope_unavailable" and job["detail"].strip() and job["awaitingAdmission"]
    assert "continueBlockReason" not in job, "Current admission reason leaked into the dispatch ledger"
    ticket = read(profile / "collaborations/2.json")
    assert ticket["acceptance"] == peer.criteria[2] and ticket["workflow"]["mode"] == "standard"
    assert [e["action"] for e in ticket["events"]] == ["create", "accept"]
    assert not any(e["snapshot"] or e["paths"] for e in ticket["events"])
    run("authorize", "status", "reported", "create3", "assigned3", "write", "empty", "deliver", "open", "sign")
    verify_signed(root, 3)
    prior = read(profile / "collaborations/2.json")
    assert [e["action"] for e in prior["events"]] == ["create", "accept", "withdraw"]
    signed = read(profile / "collaborations/3.json")
    assert signed["workflow"]["mode"] == "standard" and signed["workflow"]["deliveryContract"] == CONTRACT
    def write_receipt():
        records = (read(p) for p in (profile / "project-tool-runs").glob("*/*.json"))
        row, = (r for r in records if r.get("name") == "ticket_create_file" and r["ticketNumber"] == 3)
        assert (row["id"], row["ticketNumber"], row["ticketRevision"], row["turn"], row["status"]) == (
            "call_write", 3, 2, peer.resumed, "completed")
        assert row["session"] == signed["responder"] and row["args"]["path"] == REPORT
        return row
    original_write = write_receipt()
    delivery = signed["events"][2]
    assert delivery["snapshot"] == peer.snapshot and delivery["paths"] == [REPORT]
    assert (project / REPORT).read_bytes() == CONTENT.encode()
    run("replay", "create4", "assigned4", "write4", "deliver4", "open4", "sign4",
        "create5", "assigned5", "arguments5", "inspect5", "batch5", "read5", "deliver5", "open5", "sign5")
    verify_signed(root, 5)
    mixed = read(profile / "collaborations/5.json")
    assert mixed["responder"] == signed["responder"] and mixed["events"][2]["paths"] == [INDEX]

    def batch_receipts():
        ids = ("unpaired", "independent", "write5", "catalogue", "sample", "csv", "root", "samples", "missing", "index")
        records = (read(p) for p in (profile / "project-tool-runs").glob("*/*.json"))
        rows = [r for r in records if r.get("ticketNumber") == 5]
        expected = {"call_" + key for key in ids} | peer.inspection_calls.keys()
        assert len(rows) == len(expected) == 16 and {r["id"] for r in rows} == expected
        identity, = {(r["session"], r["thread"], r["turn"], r["workspaceId"]) for r in rows}
        assert all(identity) and identity[0] == mixed["responder"]
        assert all(r["ticketRevision"] == 2 and Path(r["cwd"]) == project for r in rows)
        for r in rows:
            if r["id"] in peer.inspection_calls:
                assert (r["name"], r["args"]) == peer.inspection_calls[r["id"]], r["id"]
            if r["id"] == "call_unpaired":
                assert r["args"] == dict(path=REFERENCE, view="compare")
                assert json.loads(r["output"]) == peer.parameter_receipt
            success = r["id"] not in ("call_missing", "call_unpaired")
            assert r["status"] == ("completed" if success else "failed")
            assert json.loads(r["output"])["ok"] is success
        return {r["id"]: r for r in rows}

    verify_signed(root, 4)
    outside = read(profile / "collaborations/4.json")
    assert outside["acceptance"] == peer.criteria[4] and outside["responder"] != signed["responder"]
    assert outside["events"][2]["snapshot"] == peer.external_snapshot
    assert outside["events"][2]["paths"] == [peer.logical]

    def publications():
        records = (read(p) for p in (profile / "project-tool-runs").glob("*/*.json"))
        writes = [r for r in records if r.get("name") == "ticket_create_file"]
        assert len(writes) == 3, "Repeated native write or missing receipt"
        found = {r["id"]: r for r in writes}
        assert set(found) == {"call_write", "call_write4", "call_write5"}
        assert found["call_write5"]["ticketNumber"] == 5 and found["call_write5"]["args"]["path"] == INDEX
        row = found["call_write4"]
        assert row["ticketNumber"] == 4 and row["ticketRevision"] == 2 and row["status"] == "completed"
        assert row["session"] == outside["responder"] and Path(row["outputDirectory"]) == external
        summary = json.loads(row["summary"])
        assert (summary["path"], summary["version"], Path(summary["output_path"])) == (
            peer.logical, EXTERNAL_DIGEST, peer.published)
        return found

    saved = publications()
    saved_batch = batch_receipts()
    run("restore-external")
    verify_signed(root, 5)
    assert batch_receipts() == saved_batch and read(profile / "collaborations/5.json") == mixed
    assert publications() == saved and read(profile / "collaborations/4.json") == outside
    verify_signed(root, 4)
    assert write_receipt() == original_write
    verify_signed(root, 3)
    assert read(profile / "collaborations/3.json") == signed
    assert read(profile / "collaborations/2.json") == prior


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent", type=Path)
    parser.add_argument("driver", type=Path)
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--incident-profile", type=Path, help="Read only dispatch and ticket records to verify the incident shape")
    parser.add_argument("--incident-ticket", type=int, default=2)
    args = parser.parse_args()
    agent, driver, scratch = args.agent.resolve(strict=True), args.driver.resolve(strict=True), args.scratch.resolve()
    if not __debug__ or agent.stem.casefold() != "agentapptesthost" or driver.stem.casefold() != "zdispatchdeliveryview":
        parser.error("Requires the isolated test host, dispatch delivery view and Python assertions")
    projection = incident_shape(args.incident_profile, args.incident_ticket, scratch) if args.incident_profile else None
    scratch.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(dir=scratch)).resolve()
    try:
        with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as peer:
            worker = threading.Thread(target=peer.serve_forever, daemon=True)
            worker.start()
            try:
                exercise(agent, driver, root, peer, projection)
            finally:
                peer.shutdown()
                worker.join()
    except BaseException:
        print("DispatchDelivery evidence under scratch/" + root.name, flush=True)
        if (root / "plugins").exists():
            remove_scratch(root / "plugins")
        raise
    else:
        remove_scratch(root)


if __name__ == "__main__":
    main()
