"""Protected output must not change which independent project queries can run together."""
import json
import unittest

from NativeCorrectionTests import RelayFixture, encode, frames, guard, packets, request
from CheckNativeToolRecovery import ANSWER, eligible
from TicketWorkStateTests import inspection_tool


READERS = ("read_file", "list_directory", "search_text", "rea_inspect")
WRITERS = ("create_file", "export_command")
TOOLS = [dict(type="function", name=name) for name in (*READERS, *WRITERS, "edit_file", "run_project_command")]
TOOLS[3] = inspection_tool()
USER = dict(role="user", content="Prepare a report using the local samples.")


def call(name, key, **arguments):
    return dict(type="function_call", name=name, status="completed",
                id="fc_" + key, call_id="call_" + key, arguments=json.dumps(arguments))


READS = [call("read_file", "one", path="first.txt", line_count=5),
         call("list_directory", "two", path="."),
         call("search_text", "three", query="inventory"),
         call("rea_inspect", "four", path="example.txt", view="strings"),
         *(call("read_file", f"more{i}", path=f"notes/{i}.txt") for i in range(5))]
WRITE = call("create_file", "publish", path="@output/report.md", content="private report", part=1, final=True)
COMMAND = call("export_command", "export", path="report.md", command="echo private")
REPEATED = [READS[0], call("read_file", "copy", line_count=5, path="first.txt")]


def conflicting_frames(pair):
    begin, first, second, end = frames(*pair)
    reversed_result = dict(end, response=dict(end["response"], output=pair[::-1]))
    changed = dict(second, item=dict(second["item"], arguments=json.dumps({"path": "another.txt"})))
    return {
        "missing-done": packets(begin, first, end),
        "final-order": packets(begin, first, second, reversed_result),
        "event-order": packets(begin, second, first, end),
        "same-index": packets(begin, first, dict(second, output_index=0), end),
        "arguments": packets(begin, first, changed, end),
        "duplicate-done": packets(begin, first, second, second, end),
    }


class OutputBatchTests(RelayFixture):
    def setUp(self):
        super().setUp()
        self.context.update(agent_role="project_lead", relative_directories=["."], output_only=True,
                            output_parts=True, output_writable=True, output_directory=self.context["cwd"]+"/Output")
        self.publish()

    def propose(self, calls, turn, *, stream=True, raw=None, receipt=None, tools=TOOLS):
        events = frames(*calls)
        self.peer.media = "text/event-stream" if stream else "application/json"
        self.peer.wire = raw or (packets(*events) if stream else encode(events[-1]["response"]))
        before = len(self.peer.paths)
        result = self.send(request(turn, [USER], tools=tools, stream=stream, parallel_tool_calls=False),receipt)
        self.assertEqual(self.peer.paths[before:], ["/v1/responses/input_tokens", "/v1/responses"], result[1][:300])
        return result

    def test_queries_independent_of_publishing_shape(self):
        for required in (False, True):
            self.publish(**({"output_parts_required": True} if required else {}))
            for stream in (False, True):
                for count in (1, 2, 8):
                    with self.subTest(required=required, stream=stream, count=count):
                        status, wire = self.propose(READS[:count], f"valid-{required}-{stream}-{count}", stream=stream)
                        self.assertEqual(status, 200, wire)
                        self.assertEqual(wire, self.peer.wire)
                        sent = json.loads(self.peer.requests[-1])
                        menu = {t["name"] for t in sent["tools"]}
                        self.assertEqual(menu, set(READERS) | ({"create_file"} if required else set(WRITERS)))

    def rejection(self, calls, turn, **options):
        status, wire = self.propose(calls, turn, **options)
        self.assertEqual(status, 422, wire)
        self.assertNotIn(b"response.output_item",wire)
        self.assertNotIn(b"private report",wire)
        self.assertNotIn(b"first.txt",wire)
        for item in calls:
            self.assertNotIn(item["call_id"].encode(), wire)
            self.assertNotIn(item["arguments"].encode(), wire)
        self.assertEqual(json.loads(wire)["error"]["code"],"tool_rejected")
        self.assertNotIn(self.responses.token.encode(),wire)
        return self.responses.token

    def test_changed_menu_or_route_spends_the_original_receipt(self):
        narrowed = [t for t in TOOLS if t["name"] != "search_text"]
        receipt = self.rejection([READS[0], WRITE], "menu")
        self.denied(request("menu", [USER], tools=narrowed, parallel_tool_calls=False),receipt=receipt)
        self.denied(request("menu", [USER], tools=TOOLS, parallel_tool_calls=False),receipt=receipt)

        receipt = self.rejection([READS[0], WRITE], "route")
        original = request("route", [USER], tools=TOOLS, parallel_tool_calls=False)
        self.publish(route="second")
        self.denied(original,receipt=receipt)
        self.publish()
        self.denied(original,receipt=receipt)
        self.assertEqual(self.peer.paths.count("/v1/responses"), 2)
        self.assertFalse(any(e.get("recovery") == "native_correction" for e in self.events))

    def test_native_correction_releases_only_a_single_corrected_query(self):
        receipt = self.rejection([READS[0], WRITE], "correct")
        self.denied(request("other", [USER], tools=TOOLS, parallel_tool_calls=False),receipt=receipt)
        status, wire = self.propose(READS[:1], "correct", receipt=receipt)
        self.assertEqual(status, 200, wire)
        self.assertEqual(wire, self.peer.wire)
        self.assertNotIn(receipt.encode(), self.peer.requests[-1])
        self.assertNotIn(b"private report", self.peer.requests[-1])
        notes = [str(item["content"]) for item in json.loads(self.peer.requests[-1])["input"]
                 if item.get("role") == "developer"]
        self.assertTrue(any("at most one authorized tool call" in note and "wait for its receipt" in note
                            and "Never repeat" in note for note in notes), notes)
        self.assertFalse(any("Group at most" in note for note in notes), notes)
        offered = [tool["name"] for tool in json.loads(self.peer.requests[-1])["tools"]]
        self.assertCountEqual(offered, [*READERS, *WRITERS])
        self.assertNotIn("run_project_command", str(notes))
        self.denied(request("correct", [USER], tools=TOOLS, parallel_tool_calls=False),receipt=receipt)
        self.assertEqual(self.peer.paths.count("/v1/responses"), 2)
        self.assertEqual(sum(e.get("recovery") == "native_correction" for e in self.events), 1)

    def test_two_independent_reads_are_valid_only_without_correction(self):
        self.assertEqual(self.propose(READS[:2], "normal"), (200, self.peer.wire))
        receipt = self.rejection([READS[0], WRITE], "paired")
        self.stopped(READS[:2], "paired", receipt=receipt)
        self.denied(request("paired", [USER], tools=TOOLS, parallel_tool_calls=False), receipt=receipt)
        self.assertEqual(self.peer.paths.count("/v1/responses"), 3)
        usage = self.relay.policy.with_name("provider-usage.jsonl")
        rows = [json.loads(line) for line in usage.read_bytes().splitlines()]
        self.assertEqual([row["retry"] for row in rows], [False, False, True])
        self.assertEqual(len({row["task"] for row in rows}), 1)

    def stopped(self, calls, turn, **options):
        status, wire = self.propose(calls, turn, **options)
        self.assertEqual(status, 400, wire[:240])
        self.assertTrue(json.loads(wire)["error"]["message"])
        for value in ("tool_rejected", "response.output_item", "private report", "first.txt",
                      *(item["call_id"] for item in calls)):
            self.assertNotIn(value.encode(), wire)

    def test_one_correction_independent_of_scope_or_batch_rejection(self):
        outside = call("create_file","outside",path="../file.md",content="private report")
        ledger = self.relay.policy.with_name("provider-usage.jsonl")
        for reason, invalid in (("batch",[READS[-1],WRITE]),("scope_denied",[outside])):
            for count in (0,1,2,6):
                with self.subTest(reason=reason,count=count):
                    turn = f"{reason}-{count}"
                    # These are independent tasks, each with a single retry allowance.
                    self.publish(task_id=turn)
                    start = len(self.events)
                    previous = ledger.read_bytes().splitlines() if ledger.exists() else []
                    token = self.rejection(invalid,turn)
                    if count > 1:
                        self.stopped(READS[:count],turn,receipt=token)
                    else:
                        accepted = READS[:count] or [ANSWER]
                        status,wire = self.propose(accepted,turn,receipt=token)
                        self.assertEqual(status,200,wire)
                        self.assertEqual(wire,self.peer.wire)
                    self.assertFalse(json.loads(self.peer.requests[-1])["parallel_tool_calls"])
                    self.denied(request(turn,[USER],tools=TOOLS,parallel_tool_calls=False),receipt=token)
                    validations = [e for e in self.events[start:] if e.get("kind")=="tool_validation"]
                    expected = [(reason,len(invalid),"offered")]
                    if count>1:
                        expected.append(("batch",count,"blocked"))
                        self.assertEqual(validations[-1]["rejectionReason"],"already_corrected")
                    self.assertEqual([(v["reason"],v["callCount"],v["correction"]) for v in validations],expected)
                    self.assertTrue(all(v["turn"]==turn and v["released"] is False and v["executed"] is False
                                        for v in validations))
                    rows=ledger.read_bytes().splitlines()
                    self.assertEqual(rows[:len(previous)],previous)
                    first,retry=map(json.loads,rows[len(previous):])
                    self.assertEqual([first["retry"],retry["retry"]],[False,True])
                    self.assertNotEqual(first["request_id"],retry["request_id"])
                    self.assertEqual(first["task"],retry["task"])
                    self.assertTrue(all((r["input"],r["output"])==(300,22) for r in (first,retry)))

    def test_exclusive_publication_and_independent_queries(self):
        repeat_rea = [READS[3], call("rea_inspect", "alias", view="strings", path="example.txt",
                                     public_note="Same query")]
        for stream in (False, True):
            self.stopped([COMMAND, WRITE], f"two-effects-{stream}", stream=stream)
        for required in (False, True):
            self.publish(**({"output_parts_required": True} if required else {}))
            cases = [READS, REPEATED, repeat_rea, [READS[0], WRITE], [WRITE, READS[0]]]
            if not required:
                cases.append([READS[0], COMMAND])
            for n, group in enumerate(cases):
                with self.subTest(required=required, n=n):
                    self.stopped(group, f"json-{required}-{n}", stream=False)
                    self.rejection(group, f"sse-{required}-{n}")

    def test_host_path_projection_never_changes_the_rejected_wire(self):
        self.publish(output_parts_required=True,output_host_bound=True,output_filename="report.md")
        section = call("create_file","part",part=1,final=True,content="private report")
        receipt = self.rejection([READS[0],section],"bound")
        status, wire = self.propose([section],"bound",receipt=receipt)
        self.assertEqual(status,200,wire)
        for _, record in guard.response_packets(wire):
            if "item" in record:
                self.assertEqual(json.loads(record["item"]["arguments"])["path"],"@output/report.md")
        self.assertEqual(self.peer.paths.count("/v1/responses"),2)

    def correct_output_path(self, name, rejected, accepted, **arguments):
        bad = call(name, "rejected_path", path=rejected, **arguments)
        good = call(name, "correct_path", path=accepted, **arguments)
        receipt = self.rejection([bad], "destination")
        status, wire = self.propose([good], "destination", receipt=receipt)
        self.assertEqual(status, 200, wire)
        self.assertEqual(wire, packets(*frames(good)))
        self.assertNotIn(b"call_rejected_path", self.peer.requests[-1])
        self.denied(request("destination", [USER], tools=TOOLS, parallel_tool_calls=False), receipt=receipt)
        rows = self.relay.policy.with_name("provider-usage.jsonl").read_bytes().splitlines()
        self.assertEqual([json.loads(row)["retry"] for row in rows], [False, True])

    def test_document_missing_output_prefix_can_be_corrected(self):
        self.correct_output_path("create_file", "report.md", "@output/report.md", content="private report")

    def test_export_expects_a_bare_filename(self):
        self.correct_output_path("export_command", "@output/report.md", "report.md", command="printf report")

    def test_document_must_use_the_authorized_filename(self):
        self.publish(output_filename="report.md")
        self.correct_output_path("create_file", "@output/other.md", "@output/report.md", content="private report")

    def test_export_must_use_the_authorized_filename(self):
        self.publish(output_filename="report.md")
        self.correct_output_path("export_command", "other.md", "report.md", command="printf report")

    def test_output_path_correction_stops_on_a_second_mistake(self):
        bad = call("create_file", "reject1", path="report.md", content="private report")
        receipt = self.rejection([bad], "wrong-again")
        self.stopped([call("create_file", "reject2", path="report.md", content="private report")],
                     "wrong-again", receipt=receipt)
        self.assertEqual(self.peer.paths.count("/v1/responses"), 2)

    def test_scope_denials_replan_without_authorizing_the_proposed_path(self):
        for i, path in enumerate(("/tmp/file.md", "C:/other/file.md", "../file.md", "sub/file.md",
                                  "@output/../file.md", "@output/other/file.md")):
            with self.subTest(path=path):
                self.rejection([call("create_file","denied",path=path,content="private report")],f"path-{i}")
                self.rejection([call("export_command","denied",path=path,command="printf report")],f"export-{i}")
        bad = call("create_file","missing",path="report.md",content="private report")
        self.stopped([bad],"no-stream",stream=False)
        self.stopped([bad],"no-terminal",raw=packets(*frames(bad)[:-1]))
        self.peer.wire = packets(*frames(bad))
        status, _ = self.send(request(items=[USER], tools=TOOLS, client_metadata={}))
        self.assertEqual(status,400)
        self.publish(output_writable=False, output_parts=False)
        token = self.rejection([bad],"permission")
        self.stopped([WRITE],"permission",receipt=token)
        self.assertNotIn("create_file",[tool["name"] for tool in json.loads(self.peer.requests[-1])["tools"]])

    def test_denied_path_after_confirmed_sections_keeps_cursor_without_republishing(self):
        self.publish(output_parts_required=True,output_host_bound=True,output_filename="report.md")
        history = [USER]
        for part in range(1,11):
            item = call("create_file",f"saved-{part}",path="@output/report.md",part=part,
                        final=False,content=f"section {part}")
            receipt = dict(ok=True,staged=True,path="@output/report.md",part=part,next_part=part+1)
            history.extend((item,dict(type="function_call_output",call_id=item["call_id"],output=json.dumps(receipt))))
        payload = request("sections",history,tools=TOOLS)
        denied = call("create_file","unbound",path="../outside.md",part=11,final=True,content="private tail")
        self.peer.wire = packets(*frames(denied))
        status,wire = self.send(payload)
        self.assertEqual(status,422,wire)
        for value in (b"outside.md",b"private tail",b"response.output_item"):
            self.assertNotIn(value,wire)
        final = call("create_file","tail",part=11,final=True,content="last")
        self.peer.wire = packets(*frames(final))
        status,wire = self.send(payload,self.responses.token)
        self.assertEqual(status,200,wire)
        events = [json.loads(line[5:]) for line in wire.splitlines()
                  if line.startswith(b"data:") and line[5:].strip()!=b"[DONE]"]
        done, = [e["item"] for e in events if e["type"]=="response.output_item.done"]
        self.assertEqual(events[-1]["response"]["output"],[done])
        self.assertEqual(done["call_id"],final["call_id"])
        self.assertEqual(json.loads(done["arguments"]),
                         dict(path="@output/report.md",part=11,final=True,content="last"))
        self.assertEqual([e["task_usage"]["retries"] for e in self.events if e["kind"]=="task_usage"],[0,1])
        self.assertEqual(self.peer.paths.count("/v1/responses"),2)

    def test_project_creation_keeps_its_relative_path(self):
        self.publish(output_only=False, sandbox="workspace-write")
        for i, path in enumerate(("notes.md","src/example.cpp")):
            item = call("create_file","source",path=path,content="original")
            status, wire = self.propose([item],f"source-{i}")
            self.assertEqual(status,200,wire)
            # The ordinary stream projects response.created before forwarding it.
            # Codex dispatches item.done, so verify both execution and history.
            events = [record for _, record in guard.response_packets(wire) if isinstance(record,dict)]
            self.assertEqual([event["type"] for event in events],
                             ["response.created","response.output_item.done","response.completed"])
            created, done, completed = events
            self.assertEqual(created["response"], {"id":completed["response"]["id"],"output":[]})
            self.assertEqual(done["output_index"], 0)
            self.assertEqual(completed["response"]["status"], "completed")
            self.assertEqual(completed["response"]["output"], [done["item"]])
            actual = done["item"]
            self.assertEqual({k:v for k,v in actual.items() if k != "arguments"},
                             {k:v for k,v in item.items() if k != "arguments"})
            self.assertEqual(json.loads(actual["arguments"]), {"path":path,"content":"original"})

    def test_second_batch_rejection_stops_and_cannot_be_replayed(self):
        receipt = self.rejection(READS, "repeat")
        self.stopped(REPEATED, "repeat", receipt=receipt)
        self.denied(request("repeat", [USER], tools=TOOLS, parallel_tool_calls=False),receipt=receipt)
        self.assertEqual(self.peer.paths.count("/v1/responses"), 2)

    def test_correction_cannot_replenish_the_task_retry_allowance(self):
        first = self.rejection(REPEATED, "first")
        self.assertEqual(self.propose(READS[:1], "first", receipt=first)[0], 200)
        second = self.rejection(READS, "another")
        status, wire = self.send(request("another", [USER], tools=TOOLS, parallel_tool_calls=False),receipt=second)
        self.assertEqual(status, 400, wire)
        self.assertEqual(self.peer.paths.count("/v1/responses"), 3)
        usage = self.relay.policy.with_name("provider-usage.jsonl")
        rows = [json.loads(line) for line in usage.read_bytes().splitlines()]
        self.assertEqual([row["retry"] for row in rows], [False, True, False])
        self.assertEqual(len({row["task"] for row in rows}), 1)

    def test_pure_reads_preserve_bad_business_values_but_never_authorize_publication(self):
        for stream in (False, True):
            for item in (call("read_file","bad_page",path="sample.txt",start_line=0),
                         call("rea_inspect","needs_peer",path="sample.txt",view="compare")):
                turn = f"argument-{item['call_id']}-{stream}"
                status, wire = self.propose([READS[0],item],turn,stream=stream)
                self.assertEqual((status,wire),(200,self.peer.wire))
                self.stopped([item,WRITE],turn+"-write",stream=stream)

    def test_identity_conflicts_block_while_permission_denials_can_replan(self):
        for stream in (False, True):
            for i, invalid in enumerate((
                dict(READS[1], namespace="other"), dict(READS[1], call_id=READS[0]["call_id"]),
                dict(READS[1], id=READS[0]["id"]))):
                with self.subTest(stream=stream, conflict=i):
                    self.stopped([READS[0], invalid], f"identity-{stream}-{i}", stream=stream)
            reject = self.rejection if stream else self.stopped
            for i, invalid in enumerate((
                dict(READS[1], name="unregistered"),
                call("read_file", "outside", path="../outside.txt"),
                call("read_file", "root", path="sample.txt", root="foreign"),
                call("read_file", "outside_bad_page", path="../sample.txt", start_line=0),
                call("rea_inspect", "outside_rea", path="../outside.txt"),
                call("create_file", "outside_write", path="../outside.txt", content="private report"),
                call("edit_file", "edit", path="first.txt"),
                call("run_project_command", "shell", command="echo private"),
            )):
                with self.subTest(stream=stream, invalid=i):
                    reject([READS[0], invalid], f"invalid-{stream}-{i}", stream=stream)
            reduced = [t for t in TOOLS if t["name"] != "list_directory"]
            reject(READS[:2], "unlisted-" + str(stream), stream=stream, tools=reduced)

    def test_no_partial_release_or_receipt_for_unattested_streams(self):
        for calls in (READS[:2], [READS[0], WRITE]):
            for name, wire in conflicting_frames(calls).items():
                with self.subTest(name=name, last=calls[1]["name"]):
                    self.stopped(calls, name + calls[1]["name"], raw=wire)
            # Native HTTP 400 stops the turn. No second provider request, no hand-off, no released tool prefix.
            self.stopped(calls, "cut-" + calls[1]["name"], raw=packets(*frames(*calls)[:-1]))

    def test_receipt_builder_requires_a_complete_unreleased_batch(self):
        calls = [READS[0], WRITE]
        raw = packets(*frames(*calls))
        req = request(items=[USER], tools=TOOLS)
        self.assertFalse(eligible(raw,req))
        self.assertTrue(eligible(raw,req,batch=True))
        self.assertFalse(eligible(raw,dict(req,stream=False),batch=True))
        for wire in (*conflicting_frames(calls).values(), raw[:-1], packets(*frames(*calls)[:-1])):
            self.assertFalse(eligible(wire,req,batch=True))
        for item in calls:
            self.assertFalse(eligible(raw,dict(req,input=[USER,item]),batch=True))


if __name__ == "__main__":
    unittest.main()
