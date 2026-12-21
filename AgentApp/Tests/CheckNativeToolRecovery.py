"""Exercise native ticket batches and rejected calls via the bundled app-server and loopback Responses."""
import argparse
from collections import Counter
import http.client
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
from time import monotonic_ns
from types import SimpleNamespace
from urllib.parse import urlsplit

from CheckNativeContextOverflow import LARGE, Responses, ThreadingHTTPServer, native
from OptionalRemoteCountTests import AGENT, MODEL, Relay, encode
from TicketSandboxFixture import filesystem_path, native_path
from TicketWorkStateTests import ReceiptManifest, digest, fixture_path, inspection_tool, save
from TicketBatchFacts import extract


APP = Path(__file__).resolve().parents[1]
MODULE = APP / "Modules/ContextBudgetModule"
sys.path.insert(0, str(MODULE))
import budget_guard as guard_module
import tool_rejection
from BudgetRelayTests import ticket_call_policy, workflow_summary


PRIVATE = "fixture-only-rejected-parameter"
UNKNOWN = "fixture_unknown_reader"
ORPHAN = "fixture-orphan-delta"
KEY = "call_fixture"
# Native inbox items are fc_ followed by hex digits. Keep our whole
# rejection marker distinguishable even when that digest begins with bad.
REJECTED_ITEM = "fc_bad_fixture_private"
USAGE = dict(input_tokens=300, output_tokens=22, total_tokens=322)
CALL = dict(type="function_call", name=UNKNOWN, status="completed", id=REJECTED_ITEM, call_id=KEY,
            arguments=json.dumps({"path": PRIVATE}))
ANSWER = dict(type="message", id="msg_reply", role="assistant", status="completed",
              content=[dict(type="output_text", text="fixture recovered")])
INCIDENTS = {"ticket_inbox_command": Counter(run_isolated_command=1,ticket_find_files=3,ticket_list_directory=2),
             "ticket_inbox_inspect": Counter(rea_inspect=1,ticket_find_files=3,ticket_list_directory=2)}
BATCHES = {"ticket_batch_144": (1, 4, 4), "ticket_batch_18": (1, 8),
           "ticket_batch_command": (1, 4, 4), "ticket_batch_conflict": (1, 4, 4),
           **dict.fromkeys(INCIDENTS, ()), "ticket_inbox_failure": ()}

# As in CheckOptionalCountUsage, keep the logical provider and the actual
# relay policy. Only the physical transport is routed to the loopback peer.
LOOPBACK = """
import http.client, runpy, socket, sys
target = ("127.0.0.1", int(sys.argv.pop(1)))
def offline(event, args):
    if event == "socket.connect" and args[1] != target:
        raise PermissionError("unexpected connection")
    if event in ("socket.getaddrinfo", "socket.gethostbyname") and args[0] != target[0]:
        raise PermissionError("unexpected lookup")
sys.addaudithook(offline)
socket.getfqdn = lambda *args: "localhost"
class FixtureHTTPSConnection(http.client.HTTPConnection):
    default_port = 443
    def connect(self):
        if (self.host, self.port) != ("api.deepseek.com", 443) or self._tunnel_host:
            raise ConnectionRefusedError("unexpected origin")
        self.sock = socket.create_connection(target, self.timeout)
http.client.HTTPSConnection = FixtureHTTPSConnection
sys.argv.pop(0)
runpy.run_path(sys.argv[0], run_name="__main__")
"""


class TicketBatch:
    """Real native dispatch to a minimal offline host operating only on a fresh workspace."""

    PROBE = "from pathlib import Path; print(Path('source-0.txt').read_text().strip())"

    def __init__(self, profile, case):
        self.manifest = ReceiptManifest(profile, "fixture", AGENT, 1, 2, "fixture-snapshot")
        private = self.manifest.path.parent
        self.workspace = profile / "fixture-project"
        save(private / "identity.json", dict(projectId="fixture", actorId=AGENT, number=1, workspaceId="fixture-snapshot",
                                             projectRoot=str(self.workspace)))
        fixture_path(self.workspace).mkdir()
        self.runs = profile / "project-tool-runs" / digest(AGENT.encode())
        self.results = {}
        self.failed = set()
        self.inbox_id = None
        self.dispatch = None
        self.ticket = profile / "collaborations/1.json"
        if case!="ticket_compact" and not BATCHES[case]:
            self.dispatch = dict(version=1,event_id="fixture",project="fixture",number=1,revision=2,
                                 kind="execute",requester="parent",responder=AGENT,delivery_version=0)
        prefix = []
        text = dict(type="string")

        def tool(name, required, **fields):
            schema = dict(type="object", properties=dict(public_note=dict(type="string",
                          maxLength=guard_module.DOC["NoteUnits"]), **fields), required=required, additionalProperties=False)
            return dict(name=name, description=name, inputSchema=schema)

        page = dict(type="integer", minimum=1)
        self.tools = [tool("ticket_read_file", ["path"], path=text,
                           start_line=dict(type="integer", minimum=1, maximum=8*1024*1024), line_count=page)]
        if self.dispatch:
            self.tools.append(tool("collaboration_inbox", [], number=dict(type="integer",minimum=1)))

        def call(name, key, **args):
            return dict(type="function_call", status="completed", id="fc_" + key, name=name,
                        call_id="call_" + key, arguments=json.dumps(args))

        for i in range(10):
            path = f"source-{i}.txt"
            fixture_path(self.workspace / path).write_bytes(f"evidence-{i}\n".encode())
            prefix.append(call("ticket_read_file", str(i), path=path))
        read = prefix.pop()
        create = call("ticket_create_file", "create", path="result.txt", content="fixture-result")
        if self.dispatch:
            prefix.clear()
        if not self.dispatch and case != "ticket_batch_command":
            self.tools.append(tool("ticket_create_file", ["path"], path=text, content=text, draft_id=text))
        if self.dispatch or case in ("ticket_batch_command", "ticket_batch_conflict"):
            fixture_path(self.workspace / "docs").mkdir()
            self.tools.extend([
                tool("ticket_find_files", ["pattern"], path=text, pattern=text, limit=dict(page,default=100,maximum=200)),
                tool("ticket_list_directory", [], path=text, limit=page,
                     offset=dict(type="integer", minimum=0, maximum=2**31-201))])
            mixed = [*(call("ticket_find_files", f"find_{i}", path=".", pattern=pattern)
                       for i, pattern in enumerate(("source-*.txt", "*.md", "*.json"))),
                     call("ticket_list_directory", "root", path="."),
                     call("ticket_list_directory", "docs", path="docs")]
            if case in ("ticket_inbox_inspect","ticket_inbox_failure"):
                from ReaInspection import sample
                spec = inspection_tool()
                self.tools.append(dict(name=spec["name"],description="Inspect data",inputSchema=spec["parameters"]))
                # Only synthetic PE data. No installed program or library is opened or loaded.
                self.sample = sample()
                fixture_path(self.workspace / "docs/sample.dll").write_bytes(self.sample)
                path = "docs/missing.dll" if case == "ticket_inbox_failure" else "docs/sample.dll"
                mixed.insert(2,call(spec["name"],"inspect",path=path))
            else:
                self.tools.append(tool("run_isolated_command", ["command"], cwd=text,
                                       command=dict(type="string",minLength=1,maxLength=guard_module.DOC["CommandUnits"])))
                mixed.insert(0,call("run_isolated_command","command",cwd=".",command=f'python -I -B -c "{self.PROBE}"'))
            if case in INCIDENTS:
                assert Counter(item["name"] for item in mixed) == INCIDENTS[case]
        else:
            mixed = [read, create] if case == "ticket_batch_144" else [create, read]
        if case=="ticket_compact":
            # The grant is a single real exclusive create. Replaying it is an error,
            # even under a newly proposed call ID.
            self.proposals = [[create], [dict(ANSWER, id="msg_checkpoint", content=[
                dict(type="output_text", text="compact-ticket-checkpoint")])], [ANSWER]]
            self.expected = {create["call_id"]:create}
            self.rejected = None
            return
        self.proposals = []
        for size in BATCHES[case]:
            start = sum(map(len, self.proposals))
            self.proposals.append(prefix[start:start+size])
        assert sum(BATCHES[case]) == len(prefix) == (0 if self.dispatch else 9)
        self.rejected = None
        if case == "ticket_batch_conflict":
            # Two workspace operations cannot share the grant. Nothing from this
            # proposal may execute, including any of the five valid queries.
            self.rejected = len(self.proposals)
            self.proposals.append([*mixed, create])
            mixed = [dict(create, id="fc_selected", call_id="call_selected")]
        self.proposals.append(mixed)
        follow = [read] if case == "ticket_inbox_failure" else []
        if follow:
            self.proposals.append(follow)
        self.proposals.append([ANSWER])
        self.expected = {item["call_id"]: item for item in [*prefix, *mixed, *follow]}
        assert len(self.expected) == len(prefix) + len(mixed) + len(follow)

    def receive_inbox(self, params):
        assert self.dispatch and not self.results and self.inbox_id is None
        args = params["arguments"]
        assert args == {"number":self.dispatch["number"]}
        ticket = json.loads(self.ticket.read_bytes())
        assert all(ticket[k] == self.dispatch[k] for k in ("project","requester","responder","number"))
        assert len(ticket["events"]) == self.dispatch["revision"] and ticket["events"][-1]["action"] == "accept"
        binding = [ticket["project"],AGENT,params["threadId"],self.dispatch["event_id"],len(ticket["events"]),args]
        key = "call_" + digest(json.dumps(binding,separators=(",",":")).encode())[:32]
        assert params["callId"] == key
        self.inbox_id = key
        self.expected = {key:dict(name=params["tool"],arguments=json.dumps(args)),**self.expected}
        result = {k:ticket[k] for k in ("number","requester","responder","title","acceptance")}
        result.update(status="accepted",revision=len(ticket["events"]),execution_kind="execute",execution_phase="running")
        self.results[key] = result
        return True,result

    def execute(self, params):
        key, name, args = params["callId"], params["tool"], params["arguments"]
        if name == "collaboration_inbox":
            return self.receive_inbox(params)
        assert not self.dispatch or self.inbox_id
        assert key in self.expected and key not in self.results, ("unexpected or repeated native dispatch", key)
        item = self.expected[key]
        assert (name, args) == (item["name"], json.loads(item["arguments"]))
        path = fixture_path(self.workspace / args.get("path", "."))
        if name == "ticket_read_file":
            data = path.read_bytes()
            result = dict(ok=True, path=args["path"], version=digest(data), next_line=0,
                          lines=[dict(number=1, text=data.decode().strip(), truncated=False)])
        elif name == "ticket_find_files":
            result = dict(ok=True, path=args["path"], matches=sorted(p.name for p in path.glob(args["pattern"])),
                          truncated=False)
            assert len(result["matches"]) == (10 if key == "call_find_0" else 0)
        elif name == "ticket_list_directory":
            entries = [dict(path=p.name, type="directory" if p.is_dir() else "file") for p in sorted(path.iterdir())]
            assert len(entries) == (11 if key == "call_root" else int(hasattr(self,"sample")))
            result = dict(ok=True, path=args["path"], entries=entries, next_offset=-1, truncated=False)
        elif name == "rea_inspect":
            try:
                data = path.read_bytes()
            except FileNotFoundError:
                self.failed.add(key)
                result = dict(ok=False,code="NOT_FOUND",path=args["path"])
            else:
                assert data == self.sample
                result = dict(ok=True,view="overview",path=args["path"],bytes=len(data),sha256=digest(data))
        elif name == "run_isolated_command":
            # No shell or model-supplied command is evaluated. Run only the
            # exact fixture probe under this test's interpreter in its own cwd.
            child = subprocess.run([sys.executable, "-I", "-B", "-c", self.PROBE], cwd=path,
                                   capture_output=True, text=True, check=True,
                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            assert child.stdout.strip() == "evidence-0" and not child.stderr
            result = dict(ok=True, exit_code=child.returncode, stdout=child.stdout)
        else:
            assert name == "ticket_create_file"
            with path.open("xb") as output:
                output.write(args["content"].encode())
            result = dict(ok=True, status="added", path=args["path"], version=digest(path.read_bytes()))
        self.results[key] = result
        row = dict(session=AGENT, thread=params["threadId"], turn=params["turnId"], id=key, name=name,
                   args=args, ticketNumber=1, ticketRevision=2, workspaceId="fixture-snapshot",
                   cwd=str(self.workspace), ticketDirectory=str(self.manifest.path.parent), startedMs=len(self.results),
                   status="failed" if key in self.failed else "completed", output=json.dumps(result))
        if name == "run_isolated_command":
            row["workspaceChanged"] = False
        receipt = self.runs / (digest("\0".join(row[k] for k in ("thread", "turn", "id")).encode()) + ".json")
        save(receipt, row)
        self.manifest.add(receipt)
        return key not in self.failed,result

    def check_history(self, request, keys, *, provider):
        records = request["input"]
        if self.dispatch and not provider:
            event, = [i for i in records if guard_module.collaboration_event(i)]
            assert json.loads(event["output"]) == self.dispatch
            records = [i for i in records if i is not event]
        calls = [item for item in records if item.get("type") == "function_call"]
        outputs = [item for item in records if item.get("type") == "function_call_output"]
        assert [item["call_id"] for item in calls] == keys
        assert [item["call_id"] for item in outputs] == keys
        for key, call, receipt in zip(keys, calls, outputs):
            original = self.expected[key]
            assert call["name"] == original["name"] and json.loads(call["arguments"]) == json.loads(original["arguments"])
            # The relay may append a separate work-state part to the last tool output.
            output = receipt["output"]
            actual = json.loads(output if isinstance(output, str) else output[0]["text"])
            expected = self.results[key]
            if provider and "lines" in expected and "observed_range" in actual:
                expected = dict(expected, lines=[[1, expected["lines"][0]["text"]]],
                                observed_range=[1, 1], truncated_lines=[])
            assert actual == expected, (key, actual, expected)

    def check_delivery(self, peer, checked, notices, thread, turn):
        assert self.results.keys() == self.expected.keys()
        # The host inbox is native tool history, not a billed inference or a workspace operation.
        inbox = int(bool(self.dispatch))
        assert len(self.manifest.entries) == len(self.expected) - inbox
        assert len(checked) == len(self.proposals) + inbox
        keys = []
        if self.dispatch:
            assert self.inbox_id and checked[0]["hostTool"] == "collaboration_inbox"
            self.check_history(peer.native[0], [], provider=False)
        for step, proposal in enumerate(self.proposals):
            native_request, upstream = peer.native[step+inbox], peer.inferences[step]
            native_keys = [self.inbox_id,*keys] if inbox else keys
            self.check_history(native_request, native_keys, provider=False)
            self.check_history(upstream, keys, provider=True)
            if inbox:
                # Host receipts are projected as data, never as a fictitious provider call.
                receipt, = [i["output"] for i in native_request["input"] if i.get("type") == "function_call_output"
                            and i.get("call_id") == self.inbox_id]
                assert sum(part.get("text","").endswith(json.dumps(receipt,ensure_ascii=False))
                           for item in upstream["input"] if item.get("role") == "user"
                           for part in item["content"] if isinstance(part,dict)) == 1
            row = checked[step+inbox]
            assert (row["number"], row["revision"], row["kind"]) == (1, 2, "execute")
            lookups = sum(self.expected[k]["name"] in guard_module.ticket_module.DISCOVERY_TOOLS
                          for k in keys if k not in self.failed)
            assert row["recentLookupScopes"]["assigned"] == lookups, (step, row)
            if step != self.rejected:
                keys.extend(item["call_id"] for item in proposal if item["type"] == "function_call")
        if inbox:
            keys.insert(0,self.inbox_id)
        assert keys == list(self.expected)
        # The native scheduler can start independent lookups in any order.
        for event, status in (("item/started", "inProgress"), ("item/completed", "completed")):
            tools = [p for kind,p in notices if kind == event and p["item"]["type"] == "dynamicToolCall"]
            assert sorted(p["item"]["id"] for p in tools) == sorted(keys), (event, len(tools))
            for p in tools:
                item = p["item"]
                original = self.expected[item["id"]]
                failed = item["id"] in self.failed and event == "item/completed"
                assert (p["threadId"], p["turnId"], item["status"]) == (thread, turn, "failed" if failed else status)
                assert item["tool"] == original["name"] and item["arguments"] == json.loads(original["arguments"])
                if event == "item/completed":
                    assert item["success"] is (not failed)
                    content, = item["contentItems"]
                    assert json.loads(content["text"]) == self.results[item["id"]]


def packets(*events):
    return b"".join(b"data: " + encode(e) + b"\n\n" for e in events)


def invalid_start(raw, case):
    if case == "conflicting_event":
        return b"event: error\n" + raw
    if case == "duplicate_field":
        return raw.replace(b'data: {', b'data: {"type":"error",', 1)
    return raw


def frames(*items):
    return [dict(type="response.created", response={"id": "resp_fixture"}),
            *(dict(type="response.output_item.done", item=item, output_index=i)
              for i, item in enumerate(items)),
            dict(type="response.completed", response=dict(id="resp_fixture", status="completed",
                                                           output=items, usage=USAGE))]


def eligible(raw,req,*,batch=False):
    try:
        return tool_rejection.eligible(guard_module.BufferedStream(raw),req,batch=batch)
    except ValueError:
        return False


def check_frames():
    req = dict(stream=True, tools=[], input=[])
    begin, done, end = frames(CALL)
    added = dict(type="response.output_item.added", item=dict(CALL, arguments="", status="in_progress"))
    delta = dict(type="response.function_call_arguments.delta", item_id=REJECTED_ITEM, delta=CALL["arguments"])
    args = dict(type="response.function_call_arguments.done", item_id=REJECTED_ITEM, arguments=CALL["arguments"])
    raw = packets(begin, added, delta, args, done, end)
    assert eligible(raw, req)
    for bad in (invalid_start(raw, "conflicting_event"), invalid_start(raw, "duplicate_field"),
                packets(begin, done), raw[:-1], raw + packets(done), packets(begin, done, done, end),
                packets(begin, begin, done, end), packets(begin, done, dict(end, item=CALL)),
                packets(begin, done, dict(end, response=dict(end["response"], id="conflict"))),
                packets(begin, added, dict(delta, delta="{}"), args, done, end),
                packets(begin, added, dict(args, item_id="other"), done, end),
                packets(begin, dict(done, item=dict(CALL, name="another")), end),
                packets(begin, dict(type="error"), done, end),
                packets(begin, dict(type="response.cancelled"), done, end),
                packets(*frames(CALL, dict(CALL, call_id="other"))),
                packets(*frames(dict(CALL, error={"code":"permission_denied"}))),
                packets(*frames(dict(CALL, arguments="{"))),
                packets(*frames(dict(CALL, arguments='{"x":1,"x":2}'))),
                packets(*frames(dict(CALL, status="incomplete"))),
                packets(*frames(dict(CALL, call_id=None)))):
        assert not eligible(bad,req), bad
    assert not eligible(raw,dict(req,input=[dict(call_id=KEY)]))
    assert not eligible(raw,dict(req,stream=False))
    print("PASS strict rejection envelope, no replay or parameter disclosure", flush=True)


class Peer(Responses):
    def do_POST(self):
        peer = self.server
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        request = json.loads(raw)
        headers = self.headers.get_all(tool_rejection.HEADER,[])
        if self.path == peer.observer + "/responses":
            peer.request_headers.append(headers)
            # Forward the original bytes. The dispatch record must be pinned
            # to Codex's actual turn ID before the relay opens its snapshot.
            peer.native.append(request)
            if peer.ticket and len(peer.native) == 1:
                ticket = dict(number=1, project="fixture", title="Fixture review", acceptance="Check the receipt",
                              workflowSummary=workflow_summary(2), requester="parent", responder=AGENT, events=[{"action":"create"}, {"action":"accept"}])
                job = dict(owner=AGENT, kind="execute", number=1, revision=2, phase="running",
                           eventId="fixture", turn=request["client_metadata"]["turn_id"])
                (peer.profile / "collaborations").mkdir()
                (peer.profile / "collaborations/1.json").write_bytes(encode(ticket))
                (peer.profile / "collaboration-dispatch.json").write_bytes(encode(dict(version=1, turns=[], jobs=[job])))
            conn = http.client.HTTPConnection("127.0.0.1", peer.endpoint.port, timeout=10)
            try:
                conn.request("POST", peer.endpoint.path + "/responses", raw, dict(self.headers))
                with conn.getresponse() as response:
                    data = response.read()
                    peer.downstream.append(data)
                    peer.codes.append(response.status)
                    issued = response.getheader(tool_rejection.HEADER)
                    peer.receipts.append(issued)
                    self.send_response(response.status)
                    if issued:
                        self.send_header(tool_rejection.HEADER,issued)
                    self.send_header("Content-Type", response.getheader("Content-Type", "application/json"))
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
            finally:
                conn.close()
            return
        assert not headers
        assert b'"ticket_call_policy"' not in raw
        if self.path == "/v1/responses/input_tokens":
            if peer.case=="compact":
                # Count all three refusals in the real relay. No synthetic Codex
                # error, compaction or final provider request is injected.
                peer.counts.append((len(peer.native),request))
                if len(peer.native) in (2,3,4):
                    return self.reply(encode(dict(input_tokens=LARGE+1)))
            return self.reply(encode(dict(input_tokens=300)))
        if self.path != "/v1/responses":
            return self.send_error(404)
        peer.inferences.append(request)
        n = len(peer.inferences)
        if getattr(peer, "batch", None):
            if n > len(peer.batch.proposals):
                return self.send_error(400, "unexpected extra generation")
            events = frames(*peer.batch.proposals[n-1])
            if ((peer.case == "inbox_inspect" and n == 1)
                    or (peer.case == "batch_conflict" and n-1 == peer.batch.rejected)):
                # Only the terminal snapshot changes. Keep the actual item.done calls intact.
                snapshot = []
                for original in events[-1]["response"]["output"]:
                    item = original.copy()
                    item.pop("id")
                    args = json.loads(item["arguments"])
                    item["arguments"] = json.dumps(dict(reversed(args.items())),separators=(",",":"))
                    snapshot.append(item)
                events[-1]["response"]["output"] = snapshot
            for event in (events[0], events[-1]):
                event["response"]["id"] = f"resp_step_{n}"
            return self.reply(packets(*events), "text/event-stream")
        if n > 2:
            return self.send_error(400, "unexpected extra generation")
        if peer.case == "spoof":
            self.send_response(422)
            self.send_header(tool_rejection.HEADER,"a"*64)
            self.send_header("Content-Length","0")
            self.end_headers()
            return
        if peer.case == "permission":
            return self.send_error(403, "fixture permission denied")
        events = frames(dict(CALL, call_id="call_again") if n == 2 else CALL)
        if n == 2 and peer.case != "repeat":
            events = frames(ANSWER)
        elif peer.case == "truncated":
            events.pop()
        elif peer.case == "missing_done":
            item = events.pop(1)
            assert item["type"]=="response.output_item.done"
            assert events[-1]["type"]=="response.completed" and events[-1]["response"]["output"]==(item["item"],)
        elif peer.case == "mixed":
            events = frames(CALL, dict(CALL, name="read_file", call_id="call_read", id="fc_read"))
        elif peer.case == "identity":
            events[1]["response_id"] = "other"
        elif peer.case == "malformed":
            events[1]["item"] = dict(CALL, arguments="{}")
        elif peer.case == "duplicate":
            events.insert(1, events[1])
        elif peer.case == "orphan_delta":
            # No response.output_item.added for this delta. Releasing it before
            # rejecting the following call used to leave the native turn pending.
            events.insert(1, dict(type="response.output_text.delta", delta=ORPHAN))
        elif peer.case == "released":
            text = dict(ANSWER, content=[dict(type="output_text", text="starting")])
            events = frames(text, CALL)
            events[1:1] = [dict(type="response.output_item.added", output_index=0,
                                item=dict(text, status="in_progress", content=[])),
                           dict(type="response.output_text.delta", item_id=text["id"], output_index=0,
                                content_index=0, delta="starting")]
        elif peer.case == "capped":
            events[-1] = dict(type="response.incomplete", response=dict(status="incomplete", output=[CALL],
                               usage=USAGE, incomplete_details=dict(reason="max_output_tokens")))
        elif peer.case == "cancelled":
            events[-1] = dict(type="response.failed", response=dict(status="cancelled", output=[]))
        self.reply(invalid_start(packets(*events), peer.case), "text/event-stream")


def old_ticket_history():
    # An unrelated closed pair before the user's real assignment. Leave enough
    # obsolete history to shorten twice without dropping current evidence.
    return [dict(type="message",role="user",content=[dict(type="input_text",text="other-order-question")]),
            dict(type="function_call",name="ticket_read_file",call_id="call_other_order",
                 arguments=json.dumps(dict(path="other.txt"))),
            dict(type="function_call_output",call_id="call_other_order",output="other-order-secret"+"x"*2048),
            dict(type="message",role="assistant",content=[dict(type="output_text",text="other-order-answer")])]


def check_compaction(peer, thread, result, compacted, errors, notices):
    meta = [json.loads(r["client_metadata"]["x-codex-turn-metadata"]) for r in peer.native]
    kinds = [m["request_kind"] for m in meta]
    def trace(stage,number,body):
        items=body["input"]
        calls=[(i,item["type"],item["call_id"]) for i,item in enumerate(items) if item.get("call_id")]
        roles=[(i,item["role"],"summary" if "compact-ticket-checkpoint" in str(item) else
                "current" if "Inspect the fixture workspace" in str(item) else "other",
                sorted((item.get("internal_chat_message_metadata_passthrough") or {}).keys()))
               for i,item in enumerate(items) if item.get("role")=="user"]
        origins=[sorted((item.get("internal_chat_message_metadata_passthrough") or {}).keys())
                 for item in items if item.get("call_id")=="call_create"]
        print("X16",stage,number,kinds[number-1],"users",roles,"calls",calls,"origin_fields",origins,
              "old_secret","other-order-secret" in str(body),"result_digest",digest(b"fixture-result") in str(body),
              flush=True)
    for number,request in enumerate(peer.native,1):
        trace("native",number,request)
    for number,request in peer.counts:
        trace("count",number,request)
    for number,request in zip((i for i,code in enumerate(peer.codes,1) if code==200),peer.inferences):
        trace("provider",number,request)
    print("Native isolated compaction",kinds,peer.codes,"provider",len(peer.inferences),
          "status",result["status"],"calls",list(peer.batch.results),flush=True)
    assert kinds==["turn","turn","compaction","compaction","compaction","turn"]
    assert all(m["thread_id"]==thread and m["turn_id"]==result["id"] for m in meta)
    assert peer.codes==[200,400,400,400,200,200] and compacted and not errors, peer.codes
    assert [n for n,_ in peer.counts]==list(range(1,7)), [n for n,_ in peer.counts]
    assert all(b"context_length_exceeded" in peer.downstream[i] for i in (1,2,3))
    assert result["status"]=="completed" and result["items"][-1]["text"]=="fixture recovered"
    unrelated=("other-order-question","other-order-answer","other-order-secret","call_other_order")
    assert len(peer.inferences)==3 and all(token in str(peer.native[0]["input"]) for token in unrelated)
    assert all("call_other_order" in str(request["input"]) for request in peer.native[2:5])
    key="call_create"
    assert list(peer.batch.results)==[key] and len(peer.batch.manifest.entries)==1
    assert fixture_path(peer.batch.workspace/"result.txt").read_bytes()==b"fixture-result"
    original,=fixture_path(peer.batch.runs).glob("*.json")
    receipt=json.loads(original.read_bytes())
    assert (receipt["thread"],receipt["turn"],receipt["id"],receipt["status"])==(thread,result["id"],key,"completed")
    assert json.loads(receipt["output"])==peer.batch.results[key]
    assert json.loads(fixture_path(peer.batch.manifest.path).read_bytes())["items"]==[
        dict(id=original.stem,sha256=digest(original.read_bytes()))]
    charges=[json.loads(line) for line in (peer.profile/"budget/provider-usage.jsonl").read_bytes().splitlines()]
    assert len(charges)==len({row["request_id"] for row in charges})==3
    assert len({row["task"] for row in charges})==1
    assert all((row["input"],row["output"],row["retry"])==(300,22,False) for row in charges)
    for method in ("item/started","item/completed"):
        item,=[params for name,params in notices if name==method and params["item"]["type"]=="dynamicToolCall"]
        assert (item["threadId"],item["turnId"],item["item"]["id"])==(thread,result["id"],key)
        if method=="item/completed":
            assert item["item"]["success"] and item["item"]["status"]=="completed"
            content,=item["item"]["contentItems"]
            assert json.loads(content["text"])==peer.batch.results[key]
    for raw in peer.native[1:]:
        pair=[item for item in raw["input"] if item.get("call_id")==key]
        assert [item["type"] for item in pair]==["function_call","function_call_output"]
        peer.batch.check_history({"input":pair},[key],provider=False)
        for item in pair:
            identity=item.get("internal_chat_message_metadata_passthrough") or {}
            assert identity.get("thread_id",thread)==thread and identity.get("turn_id",result["id"])==result["id"]
    # An input can be rejected before generation. Inspect the provider-bound
    # count for each retry, then the accepted summary and the final inference.
    for channel,requests in (("count",peer.counts),("provider",zip((1,5,6),peer.inferences))):
        for number,request in requests:
            where=(channel,number,kinds[number-1])
            assert all(token not in str(request) for token in unrelated),where
            assert [item["type"] for item in request["input"] if item.get("call_id")==key]==(
                [] if number==1 else ["function_call","function_call_output"]),where
            try:
                peer.batch.check_history(request,[] if number==1 else [key],provider=True)
            except AssertionError as error:
                raise AssertionError(("Incorrect isolated tool history",where)) from error
    for request in (peer.native[-1],peer.inferences[-1]):
        items=request["input"]
        summary, = [i for i,row in enumerate(items) if row.get("role")=="user" and "compact-ticket-checkpoint" in str(row)]
        call, receipt = [i for i,row in enumerate(items) if row.get("call_id")==key]
        assert summary<call<receipt
    print("PASS isolated compaction with one current execution",flush=True)


def check_case(exe, guard, root, peer, case, run_start):
    started = previous = monotonic_ns()

    def progress(phase):
        nonlocal previous
        now = monotonic_ns()
        print(f"NativeToolRecovery case={case} phase={phase} step_ms={(now-previous)//1_000_000} "
              f"case_ms={(now-started)//1_000_000} run_ms={(now-run_start)//1_000_000}", flush=True)
        previous = now

    progress("start")
    peer.ticket = case.startswith("ticket")
    peer.case, peer.native, peer.inferences = case.removeprefix("ticket_"), [], []
    peer.downstream, peer.receipts, peer.request_headers, peer.codes = [], [], [], []
    peer.profile = root / "profile"
    peer.counts = []
    peer.batch = TicketBatch(peer.profile, case) if case in BATCHES or case=="ticket_compact" else None
    policy = peer.profile / "budget/sessions.json"
    policy.parent.mkdir(parents=True)
    role = "project_lead" if case == "main" else "component_lead"
    facts = dict(agent_id=AGENT, session_id=AGENT, agent_role=role, project_id="fixture", task_id="local-test",
                 host_os="fixture", shell="fixture", isolated_work_order=peer.ticket, isolated_executor=peer.ticket)
    if peer.ticket:
        grants = ticket_call_policy()
        registered = peer.batch.tools if peer.batch else ()
        facts.update(relative_directories=["."],
                     ticket_call_policy={t["name"]:grants[t["name"]] for t in registered})
    row = dict(role=role, target=LARGE, budgetPolicy=dict(window=LARGE,reserve=4096,margin=8), thread="starting", project="fixture", pinnedContext=facts)
    policy.write_bytes(encode(dict(version=2, agents={AGENT:row}, projectSessions={"fixture":[dict(id=AGENT)]})))
    env = {k:v for k,v in os.environ.items() if k.upper() in ("PATH","SYSTEMROOT","WINDIR","TEMP","TMP")}
    env.update(AGENTAPP_QWEN_BASE_URL=peer.url, AGENTAPP_RELAY_MODEL=MODEL, AGENTAPP_RELAY_CONTEXT_WINDOW=str(LARGE),
               AGENTAPP_DATA_DIR=str(peer.profile), AGENTAPP_RELAY_RETRY_LIMIT="0" if peer.case == "zero" else "1",
               PYTHONIOENCODING="utf-8", PYTHONDONTWRITEBYTECODE="1")
    relay = Relay(root, policy)
    command = [sys.executable, "-B", "-u"]
    if peer.batch and case!="ticket_compact":
        command.extend(["-I", "-c", LOOPBACK, str(peer.server_port)])
        env["AGENTAPP_QWEN_BASE_URL"] = "https://api.deepseek.com/v1"
    with subprocess.Popen([*command, str(guard), str(policy), "--parent-stdin"], cwd=root,
                          env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0)) as proc:
        reader = threading.Thread(target=relay.read_events, args=(proc.stdout,), daemon=True)
        reader.start()
        try:
            proc.stdin.write(encode(dict(auth_mode="profile", api_key="")) + b"\n")
            proc.stdin.flush()
            peer.endpoint = urlsplit(relay.wait_event("ready")["endpoint"])
            assert peer.endpoint.hostname == "127.0.0.1"
            progress("relay_ready")
            peer.observer = peer.endpoint.path if case != "unmanaged" else "/observer"
            client = SimpleNamespace(policy=policy, endpoint=urlsplit(f"http://127.0.0.1:{peer.server_port}{peer.observer}"))
            notices = []
            tools = dict(dynamic_tools=peer.batch.tools, on_tool=peer.batch.execute) if peer.batch else {}
            if case=="ticket_compact":
                tools.update(prior_items=old_ticket_history())
            with native(exe, root, client, LARGE, notifications=notices, **tools) as (thread, turn, version):
                progress("native_bound")
                # native.turn bounds the wait for turn/completed to 15 seconds.
                if peer.batch and peer.batch.dispatch:
                    result, compacted, errors = turn(dispatch=peer.batch.dispatch)
                else:
                    result, compacted, errors = turn("Inspect the fixture workspace" if peer.batch else
                                                     "Handle a rejected fixture selection")
                progress("turn_completed")
        finally:
            proc.stdin.close()
            try:
                proc.wait(timeout=6)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
            reader.join(timeout=2)
            assert not reader.is_alive() and proc.returncode == 0
            progress("exit")
    if case=="ticket_compact":
        return check_compaction(peer,thread,result,compacted,errors,notices)
    success = case in ("main", "component", "ticket", "mixed", "ticket_mixed") or bool(peer.batch)
    expected = len(peer.batch.proposals) if peer.batch else (2 if success or peer.case == "repeat" else 1)
    expected_native = expected + int(bool(peer.batch and peer.batch.dispatch))
    assert (len(peer.inferences),len(peer.native)) == (expected,expected_native), (
        case, result["status"], peer.codes, len(peer.inferences), len(peer.native))
    assert not compacted and not any(errors)
    for req in peer.native:
        meta = json.loads(req["client_metadata"]["x-codex-turn-metadata"])
        assert (meta["request_kind"], meta["thread_id"], meta["turn_id"]) == ("turn", thread, result["id"])
    if expected == 2 or peer.batch:
        index = peer.batch.rejected if peer.batch else 0
        if index is None:
            assert peer.codes == [200]*expected_native, peer.codes
            assert peer.receipts == [None]*expected_native and peer.request_headers == [[]]*expected_native
            assert not any(e.get("recovery") == "native_correction" for e in relay.events)
        else:
            issued = peer.receipts[index]
            assert peer.codes[index] == 422 and re.fullmatch(r"[0-9a-f]{64}",issued)
            assert peer.request_headers == [[issued] if n == index+1 else [] for n in range(expected)]
            assert peer.receipts == [issued if n == index else None for n in range(expected)]
            assert json.loads(peer.downstream[index])["error"]["code"] == "tool_rejected"
            assert peer.native[index]["input"] == peer.native[index+1]["input"]
            assert issued not in str((peer.downstream,peer.native,peer.inferences,result,relay.events))
            assert "previous tool proposal was rejected" in str(peer.inferences[index+1]["input"])
            assert any(e.get("recovery") == "native_correction" for e in relay.events)
        rows = [json.loads(line) for line in (policy.parent / "provider-usage.jsonl").read_bytes().splitlines()]
        assert [r["retry"] for r in rows] == [index is not None and n == index+1 for n in range(expected)]
        assert len({r["task"] for r in rows}) == 1 and len({r["request_id"] for r in rows}) == expected
        assert all((r["input"], r["output"]) == (300, 22) for r in rows)
    else:
        assert peer.request_headers == [[]]
        if case == "unmanaged":
            assert peer.codes == [422] and peer.receipts[0]
        else:
            assert peer.receipts == [None], peer.case
    if peer.ticket:
        assert any(row.get("workContext", {}).get("number") == 1 for row in relay.events)
        assert "ticket_call_policy" not in str(peer.inferences)
    if peer.case == "mixed":
        # The second proposal is in the same withheld stream. Neither item
        # may enter the native timeline, a host callback, or the next request.
        assert peer.codes == [422, 200]
        rejection, = [event for event in relay.events if event["kind"] == "tool_validation"]
        assert rejection["callCount"] == 2 and rejection["correction"] == "offered"
        assert rejection["executed"] is False and rejection["released"] is False
        assert any(method == "turn/completed" for method, _ in notices)
        assert not any(method == "item/tool/call" for method, _ in notices)
    if case in ("orphan_delta","missing_done"):
        assert not any(method=="item/tool/call" for method, _ in notices),notices
        assert not any(e.get("recovery")=="native_correction" for e in relay.events)
        assert not list((peer.profile/"project-tool-runs").glob("*/*.json"))
        downstream, = peer.downstream
        assert ORPHAN.encode() not in downstream and b"tool_rejected" not in downstream
        assert errors == [False] and result["error"]["message"] and not result["items"], result
        # The rejected stream still reached the provider. Charge only its one
        # terminal usage report, with no second inference and no synthetic usage.
        row, = (policy.parent / "provider-usage.jsonl").read_bytes().splitlines()
        receipt = json.loads(row)
        usage, = [e for e in relay.events if e["kind"] == "task_usage"]
        assert usage["requestId"] == receipt["request_id"] and usage["task_usage"]["requests"] == 1
        assert (receipt["input"], receipt["output"], receipt["retry"]) == (300, 22, False)
    markers = dict(argument=PRIVATE, call_id=KEY, retry_call_id="call_again", item_id=REJECTED_ITEM)
    if peer.case == "mixed":
        markers.update(second_call_id="call_read", second_item_id="fc_read")
    for channel, data in (("downstream",peer.downstream), ("native",peer.native), ("notices",notices),
                          ("inferences",peer.inferences), ("events",relay.events), ("result",result)):
        for index, item in enumerate(data if isinstance(data,list) else [data]):
            text = str(item)
            for label, value in markers.items():
                assert value not in text, (case, channel, index, label, text.find(value))
    assert UNKNOWN not in str(peer.native)
    if peer.batch:
        batch = peer.batch
        rejected = [e for e in relay.events if e["kind"] == "tool_validation"]
        if batch.rejected is None:
            assert not rejected
        else:
            assert peer.codes == [200]*batch.rejected + [422,200,200], peer.codes
            rejection, = rejected
            assert rejection["stage"] == "execute" and rejection["released"] is False
            assert rejection["toolCounts"] == {"run_isolated_command": 1, "ticket_find_files": 3,
                                                "ticket_list_directory": 2, "ticket_create_file": 1}
            for item in batch.proposals[batch.rejected]:
                key = item["call_id"]
                assert key.encode() not in b"".join(peer.downstream)
                assert key not in str((peer.native, peer.inferences, result))
            assert batch.PROBE not in str((peer.downstream, peer.native, peer.inferences, notices, result))
        checked = [e["workContext"] for e in relay.events if e["kind"] == "checked"]
        batch.check_delivery(peer, checked, notices, thread, result["id"])
        output = fixture_path(batch.workspace / "result.txt")
        if batch.dispatch:
            assert not output.exists()
            assert batch.failed == ({"call_inspect"} if case == "ticket_inbox_failure" else set())
            assert len(batch.results) == (8 if batch.failed else 7)
            if batch.failed:
                assert batch.results["call_9"]["lines"][0]["text"] == "evidence-9"
        elif case == "ticket_batch_command":
            assert not output.exists()
            assert len(batch.results) == 15 and batch.results["call_command"]["exit_code"] == 0
        else:
            assert output.read_bytes() == b"fixture-result"
    assert all(i["type"] == "agentMessage" for i in result["items"])
    if success:
        assert result["status"] == "completed" and result["items"][-1]["text"] == "fixture recovered", result
    else:
        assert result["status"] == "failed", result
    print("PASS", version.split()[0], case, result["status"], "native requests", len(peer.native),
          "upstream requests", len(peer.inferences), flush=True)


if __name__ == "__main__":
    run_start = monotonic_ns()
    cases = ("main", "component", "ticket", "repeat", "zero", "truncated", "missing_done", "mixed", "identity",
             "released", "orphan_delta", "conflicting_event", "duplicate_field",
             "capped", "permission", "spoof", "unmanaged", "cancelled", "ticket_mixed",
             "ticket_repeat", "ticket_malformed", "ticket_duplicate", "ticket_zero", "ticket_compact", *BATCHES)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path)
    parser.add_argument("--relay", type=Path, default=MODULE / "budget_guard.py")
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--case", choices=cases, help="Run one native regression in isolation")
    parser.add_argument("--incident", action="append", nargs=2, metavar=("ROLLOUT","TURN_ID"),
                        help="Repeat for two exact turns. Replay only their verified group shapes.")
    parser.add_argument("--facts-only", action="store_true", help="Validate local incidents without starting any process")
    args = parser.parse_args()
    if args.incident:
        if args.case:
            parser.error("Select either --case or incident evidence")
        cases = extract([(Path(path),turn) for path,turn in args.incident], INCIDENTS)
        if args.facts_only:
            raise SystemExit(0)
    elif args.facts_only:
        parser.error("--facts-only requires two --incident pairs")
    if not args.exe or not args.exe.is_file():
        parser.error("Set --exe to the bundled Codex binary")
    # Cleanup traverses two SHA256 path components. Keep the extended
    # Windows path for Python, and ordinary paths for the relay and Codex.
    scratch = filesystem_path((args.scratch or Path(tempfile.gettempdir())).resolve())
    scratch.mkdir(parents=True, exist_ok=True)
    check_frames()
    with tempfile.TemporaryDirectory(dir=scratch) as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        assert server.server_port not in (8081, 8082)
        server.url = f"http://127.0.0.1:{server.server_port}/v1"
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            for case in ((args.case,) if args.case else cases):
                check_case(args.exe.resolve(), args.relay.resolve(), native_path(tmp) / case, server, case, run_start)
        finally:
            server.shutdown()
            worker.join()
