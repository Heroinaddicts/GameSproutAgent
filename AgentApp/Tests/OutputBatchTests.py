"""Protected output must not change which independent project queries can run together."""
import io
import json
import unittest

from NativeCorrectionTests import MARKER, RelayFixture, encode, frames, guard, packets, request


NAMESPACE = "mcp__gamesprout_project"
READERS = ("read_file", "list_directory", "search_text", "rea_inspect")
WRITERS = ("create_file", "export_command")
TOOLS = [dict(type="namespace", name=NAMESPACE, tools=[
    dict(type="function", name=name) for name in (*READERS, *WRITERS, "edit_file", "run_project_command")])]
USER = dict(role="user", content="Prepare a report using the local samples.")


def call(name, key, **arguments):
    return dict(type="function_call", name=name, namespace=NAMESPACE, status="completed",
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

    def propose(self, calls, turn, *, stream=True, raw=None, items=None, tools=TOOLS):
        events = frames(*calls)
        self.peer.media = "text/event-stream" if stream else "application/json"
        self.peer.wire = raw or (packets(*events) if stream else encode(events[-1]["response"]))
        before = len(self.peer.paths)
        result = self.send(request(turn, items or [USER], tools=tools, stream=stream, parallel_tool_calls=False))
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
                        menu = {t["name"] for g in sent["tools"] for t in g["tools"]}
                        self.assertEqual(menu, set(READERS) | ({"create_file"} if required else set(WRITERS)))

    def rejection(self, calls, turn):
        status, wire = self.propose(calls, turn)
        self.assertEqual(status, 200, wire)
        for item in calls:
            self.assertNotIn(item["call_id"].encode(), wire)
            self.assertNotIn(item["arguments"].encode(), wire)
        result, = [e["response"] for _, e in guard.response_packets(io.BytesIO(wire))
                   if isinstance(e, dict) and e["type"] == "response.completed"]
        marker, = result["output"]
        self.assertEqual((marker["name"], marker["arguments"]), (MARKER, "{}"))
        self.assertEqual(result["usage"], frames(*calls)[-1]["response"]["usage"])
        receipt = dict(type="function_call_output", call_id=marker["call_id"], output="unsupported call: " + MARKER)
        return [USER, marker, receipt]

    def test_native_correction_releases_only_corrected_queries(self):
        history = self.rejection([READS[0], WRITE], "correct")
        self.denied(request("other", history, tools=TOOLS, parallel_tool_calls=False))
        narrowed = [dict(TOOLS[0], tools=[t for t in TOOLS[0]["tools"] if t["name"] != "search_text"])]
        self.denied(request("correct", history, tools=narrowed, parallel_tool_calls=False))
        self.publish(route="second")
        self.denied(request("correct", history, tools=TOOLS, parallel_tool_calls=False))
        self.publish()
        status, wire = self.propose(READS[:2], "correct", items=history)
        self.assertEqual(status, 200, wire)
        self.assertEqual(wire, self.peer.wire)
        self.assertNotIn(MARKER.encode(), self.peer.requests[-1])
        self.assertNotIn(b"private report", self.peer.requests[-1])
        notes = [str(item["content"]) for item in json.loads(self.peer.requests[-1])["input"]
                 if item.get("role") == "developer"]
        self.assertTrue(any(all(name in note for name in READERS) for note in notes), notes)
        self.assertNotIn("run_project_command", str(notes))
        self.denied(request("correct", history, tools=TOOLS, parallel_tool_calls=False))
        self.assertEqual(self.peer.paths.count("/v1/responses"), 2)
        self.assertEqual(sum(e.get("recovery") == "native_correction" for e in self.events), 1)

    def stopped(self, calls, turn, **options):
        status, wire = self.propose(calls, turn, **options)
        self.assertEqual(status, 400, wire[:240])
        self.assertTrue(json.loads(wire)["error"]["message"])
        for value in (MARKER, "response.output_item", "private report", "first.txt",
                      *(item["call_id"] for item in calls)):
            self.assertNotIn(value.encode(), wire)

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

    def test_second_batch_rejection_stops_and_cannot_be_replayed(self):
        history = self.rejection(READS, "repeat")
        self.stopped(REPEATED, "repeat", items=history)
        self.denied(request("repeat", history, tools=TOOLS, parallel_tool_calls=False))
        self.assertEqual(self.peer.paths.count("/v1/responses"), 2)

    def test_correction_cannot_replenish_the_task_retry_allowance(self):
        first = self.rejection(REPEATED, "first")
        self.assertEqual(self.propose(READS[:2], "first", items=first)[0], 200)
        second = self.rejection(READS, "another")
        status, wire = self.send(request("another", second, tools=TOOLS, parallel_tool_calls=False))
        self.assertEqual(status, 400, wire)
        self.assertEqual(self.peer.paths.count("/v1/responses"), 3)
        usage = self.relay.policy.with_name("provider-usage.jsonl")
        rows = [json.loads(line) for line in usage.read_bytes().splitlines()]
        self.assertEqual([row["retry"] for row in rows], [False, True, False])
        self.assertEqual(len({row["task"] for row in rows}), 1)

    def test_authority_and_ambiguous_identity_stop_without_correction(self):
        for stream in (False, True):
            for i, invalid in enumerate((
                dict(READS[1], namespace="other"), dict(READS[1], call_id=READS[0]["call_id"]),
                dict(READS[1], id=READS[0]["id"]), dict(READS[1], name=MARKER),
                call("read_file", "outside", path="../outside.txt"),
                call("read_file", "root", path="sample.txt", root="foreign"),
                call("read_file", "bad_page", path="sample.txt", start_line=0),
                call("rea_inspect", "outside_rea", path="../outside.txt"),
                call("create_file", "outside_write", path="../outside.txt", content="private report"),
                call("edit_file", "edit", path="first.txt"),
                call("run_project_command", "shell", command="echo private"),
            )):
                with self.subTest(stream=stream, invalid=i):
                    self.stopped([READS[0], invalid], f"invalid-{stream}-{i}", stream=stream)
            reduced = [dict(TOOLS[0], tools=[t for t in TOOLS[0]["tools"] if t["name"] != "list_directory"])]
            self.stopped(READS[:2], "unlisted-" + str(stream), stream=stream, tools=reduced)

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
        build = guard.tool_rejection.build
        self.assertIsNone(build(raw, req))
        self.assertIsNone(build(raw, req, batch=True, started=True))
        receipt, key = build(raw, req, batch=True)
        self.assertIn(MARKER.encode(), receipt)
        self.assertRegex(key, r"^call_[0-9a-f]{32}$")
        for wire in (*conflicting_frames(calls).values(), raw[:-1], packets(*frames(*calls)[:-1])):
            self.assertIsNone(build(wire, req, batch=True))
        for item in calls:
            self.assertIsNone(build(raw, dict(req, input=[USER, item]), batch=True))


if __name__ == "__main__":
    unittest.main()
