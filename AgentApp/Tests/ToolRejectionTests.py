"""A rejected proposal is neither execution evidence nor permission to retry it."""
from contextlib import closing
import json
import sqlite3
import unittest

from NativeCommandTests import commentary, progress_frames
from NativeCorrectionTests import ANSWER, CALL, THREAD, USER, RelayFixture, frames, guard, packets, request
from OutputBatchTests import READS, TOOLS, WRITE, call


class ToolRejectionTests(RelayFixture):
    def decisions(self):
        path = self.relay.policy.with_name("provider-usage.jsonl.holds.sqlite3")
        with closing(sqlite3.connect(path.as_uri()+"?mode=ro",uri=True)) as db:
            db.row_factory = sqlite3.Row
            return [dict(row) for row in db.execute("SELECT * FROM tool_rejections ORDER BY rowid")]

    def test_read_only_progress_and_denied_mixed_proposal_are_withheld_together(self):
        payload = request(tools=TOOLS)
        reply = frames(commentary(),READS[0],WRITE,CALL)[-1]["response"]
        self.peer.wire = packets(*progress_frames(reply))
        status, wire = self.send(payload)
        self.assertEqual(status,422,wire)
        token = self.responses.token
        first, = self.decisions()
        self.assertEqual((first["turn_id"],first["stage"],first["reason"],first["call_count"],
                          first["executed"],first["correction"],first["blocked"]),
                         ("turn-1","project","unregistered_tool",3,0,"offered",""))
        self.assertEqual(json.loads(first["tool_counts"]),{"read_file":1,"create_file":1})
        actual, = [e for e in self.events if e["kind"]=="usage"]
        self.assertEqual((actual["input"],actual["output"],actual["requestId"]),(300,22,first["request_id"]))
        self.peer.wire = packets(*frames(ANSWER))
        status, answer = self.send(payload,token)
        self.assertEqual(status,200,answer)
        self.assertIn(b"fixture recovered",answer)
        for private in ("private-progress","private report","first.txt",CALL["name"],CALL["arguments"],
                        CALL["id"],CALL["call_id"],token):
            self.assertNotIn(private,str((self.events,wire,first,self.peer.requests)))
        for raw in self.peer.requests:
            menu = {t["name"] for t in json.loads(raw)["tools"]}
            self.assertIn("read_file",menu)
            self.assertFalse({"create_file","export_command","edit_file"} & menu)
        self.assertEqual(self.peer.paths.count("/v1/responses"),2)
        self.assertEqual([e["task_usage"]["retries"] for e in self.events if e["kind"]=="task_usage"],[0,1])

    def test_replanned_call_keeps_progress_for_full_proof_then_finishes_normally(self):
        payload = request(tools=TOOLS)
        self.peer.item = WRITE
        status,denied = self.send(payload)
        self.assertEqual(status,422,denied)
        self.assertNotIn(b"response.output_item",denied)
        query = READS[0]
        progress = commentary()
        self.peer.wire = packets(*progress_frames(frames(progress,query)[-1]["response"]))
        status,wire = self.send(payload,self.responses.token)
        self.assertEqual(status,200,wire)
        events = [json.loads(line[6:]) for line in wire.splitlines() if line.startswith(b"data: {")]
        self.assertEqual([e["type"] for e in events].count("response.output_text.delta"),1)
        self.assertEqual([e["item"] for e in events if e["type"]=="response.output_item.done"],[progress,query])
        self.assertEqual(events[-1]["response"]["output"],[progress,query])
        history = [USER,progress,query,dict(type="function_call_output",call_id=query["call_id"],output="verified")]
        self.peer.wire = packets(*frames(ANSWER))
        status,answer = self.send(request(items=history,tools=TOOLS))
        self.assertEqual(status,200,answer)
        self.assertIn(b"fixture recovered",answer)
        self.assertEqual(self.peer.paths.count("/v1/responses"),3)
        self.assertEqual([e["task_usage"]["retries"] for e in self.events if e["kind"]=="task_usage"],[0,1,1])
        self.assertEqual(len(self.decisions()),1)

    def test_explanation_is_text_only_even_with_a_prior_draft_and_cached_tools(self):
        self.publish(explanation_only=True,output_only=True,output_writable=True,output_directory=self.context["cwd"],
                     output_parts=True,output_parts_required=True,output_host_bound=True,output_filename="draft.md",
                     output_draft={"path":"@output/draft.md","next_part":4},project_commands=True,allow_plan=True,
                     sandbox="danger-full-access",native_commands=True)
        history = [USER,READS[0],dict(type="function_call_output",call_id=READS[0]["call_id"],output="prior fact"),
                   dict(type="additional_tools",tools=TOOLS),dict(role="user",content="Question")]
        payload = request(items=history,tools=TOOLS,tool_choice="required",parallel_tool_calls=True)
        self.peer.item = READS[1]
        status, wire = self.send(payload)
        self.assertEqual(status,422,wire)
        self.assertNotIn(b"response.output_item",wire)
        self.peer.item = ANSWER
        self.assertEqual(self.send(payload,self.responses.token)[0],200)
        for path, raw in zip(self.peer.paths,self.peer.requests):
            body = json.loads(raw)
            self.assertEqual(body["tools"],[])
            self.assertEqual(body["tool_choice"],"none")
            if path.endswith("/responses"):
                self.assertIs(body["parallel_tool_calls"],False)
            self.assertIn("prior fact",str(body["input"]))
            self.assertNotIn("draft.md",str(body))
            self.assertIn("text only",body["instructions"])
            self.assertEqual([i["tools"] for i in body["input"] if i.get("type")=="additional_tools"],[[]])

    def test_persisted_reason_follows_only_an_explicit_bound_continuation(self):
        self.peer.item = call("read_file","attempt",path="../not-authorized")
        original = request("original")
        self.assertEqual(self.send(original)[0],422)
        self.assertEqual(self.send(original,self.responses.token)[0],400)
        first,last = self.decisions()
        self.assertEqual(first["reason"],"scope_denied")
        self.assertEqual((last["executed"],last["correction"],last["blocked"]),(0,"blocked","already_corrected"))
        old = self.relay
        old.shutdown()
        self.relay = self.listen(guard.Handler)
        self.relay.route,self.relay.policy,self.relay.model_routes = old.route,old.policy,old.model_routes
        self.peer.item = ANSWER
        for n, (changes, expected) in enumerate((
                (dict(continued_from_turn="original"), True),
                (dict(continued_from_turn="other"), False),
                (dict(task_id="different",continued_from_turn="original"), False),
                ({},False))):
            self.publish(**changes)
            payload = request(f"next-{n}",items=[USER,dict(role="user",content="continue")])
            status,wire = self.send(payload)
            self.assertEqual(status,200,wire)
            for raw in self.peer.requests[-2:]:
                self.assertEqual("previous turn had a rejected tool proposal" in json.loads(raw).get("instructions",""),
                                 expected)
                self.assertNotIn(b"continued_from_turn",raw)
                self.assertNotIn(b"not-authorized",raw)
        other = THREAD+"-2"
        self.publish(thread=other,continued_from_turn="original")
        payload = request("next-thread",thread=other)
        self.assertEqual(self.send(payload,thread=other)[0],200)
        for raw in self.peer.requests[-2:]:
            self.assertNotIn(b"previous turn had a rejected tool proposal",raw)
        self.assertEqual(len(self.decisions()),2)

    def test_corrected_project_write_cannot_repeat_an_earlier_operation_with_new_ids(self):
        self.publish(sandbox="workspace-write")
        old = call("create_file","earlier",path="source.txt",content="sample")
        history = [USER,old,dict(type="function_call_output",call_id=old["call_id"],output="confirmed")]
        payload = request(items=history,tools=TOOLS)
        self.assertEqual(self.send(payload)[0],422)
        self.peer.item = call("create_file","fresh",path="source.txt",content="sample",public_note="new note")
        status,wire = self.send(payload,self.responses.token)
        self.assertEqual(status,400,wire)
        self.assertNotIn(b"response.output_item",wire)
        self.assertEqual(self.peer.paths.count("/v1/responses"),2)


if __name__ == "__main__":
    unittest.main()
