"""Policy invariants at the relay boundary. No provider or desktop required."""
import copy
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import budget_guard as guard
from ContextProjectionTests import MAP, document, request, user


class RecoveryPolicyTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.memory = guard.recovery_memory.Memory(Path(temp.name) / "recovery-memory.json", guard.recovery_policy.PROTOCOL_HINTS)
        self.req = request([user("继续", "live")])
        self.req["model"] = "fixture"
        self.req["tools"] = [{"name":"create_file", "type":"function"}]
        guard.bind_create_file(self.req["tools"][0], MAP, "output")
        self.events = []

    def plan(self, req, context=MAP, stage="output", **kwargs):
        return guard.recovery_policy.Plan(
            self.memory, "project", "profile", "origin", stage, context, req,
            list(guard.declared_functions(req["tools"])), lambda **e:self.events.append(e), **kwargs)

    def test_types_are_classified_at_the_validator_not_by_matching_messages(self):
        for args, code in ((dict(part=True,final=False), "section_fields"),
                           (dict(part=1,final="false"), "section_fields"),
                           (dict(part=1,final=True,content="x"*32769), "section_size")):
            with self.assertRaises(guard.ToolSelectionError) as exc:
                guard.check_output_action({"name":"create_file"}, MAP,
                                          dict({"path":"@output/"+MAP["output_filename"], "content":"a"}, **args))
            self.assertEqual(exc.exception.reason, code)
        self.assertIsNone(guard.ToolSelectionError("section_fields").reason)

    def test_evidence_not_prose_controls_the_cursor(self):
        self.plan(self.req, part=1).reject("section_fields")
        items = document(MAP["output_filename"])[:2]
        req = copy.deepcopy(self.req)
        req["input"].extend(items)
        self.assertEqual(guard.pin_document_cursor(req, MAP), 2)
        req = copy.deepcopy(self.req)
        req["input"].extend([*items, dict(items[-1],call_id="unknown")])
        self.assertIsNone(guard.pin_document_cursor(req, MAP))
        self.plan(req).apply(req)
        self.assertNotIn("enum",req["tools"][0]["parameters"]["properties"]["part"])
        self.assertNotIn("enum",self.req["tools"][0]["parameters"]["properties"]["part"])

    def test_prevent_only_in_current_scope_and_stop_repeat_attempt(self):
        req = dict(self.req,parallel_tool_calls=True)
        first = self.plan(req,stage="execute")
        self.assertFalse(first.reject("batch"))
        different = self.plan(req,stage="checkpoint")
        self.assertFalse(different.apply(req))
        self.assertTrue(req["parallel_tool_calls"])
        again = self.plan(req,stage="execute")
        self.assertEqual(again.apply(req)["recovery"],"batch")
        self.assertFalse(req["parallel_tool_calls"])
        self.assertTrue(again.reject("batch"))

    def test_invalid_or_unrelated_outputs_cannot_confirm(self):
        self.plan(self.req,part=1).reject("section_fields")
        plan = self.plan(self.req,part=1)
        plan.apply(self.req)
        for status, output in (("completed",[]), ("completed",[{"type":"reasoning"}]),
                                ("completed",[{"type":"function_call","name":"rea_inspect"}]),
                                ("incomplete",[{"type":"function_call","name":"create_file"}])):
            plan.confirm_format({"status":status, "output":output})
        self.assertFalse(any(e["action"]=="format_passed" for e in self.events))

    def test_unknown_sequence_cannot_prove_section_order_and_one_request_cannot_verify_twice(self):
        self.plan(self.req,part=1).reject("section_fields")
        output = {"status":"completed","output":[{"type":"function_call","name":"create_file"}]}
        unknown = self.plan(self.req)
        unknown.apply(copy.deepcopy(self.req))
        unknown.confirm_format(output)
        self.assertEqual(self.memory.snapshot(unknown.scope)["section_fields"], (1, 0))
        plan = self.plan(self.req,part=1)
        plan.apply(self.req)
        plan.confirm_format(output)
        plan.confirm_format(output)
        self.assertEqual(self.memory.snapshot(plan.scope)["section_fields"], (1, 1))

    def test_only_the_relevant_tool_proves_a_format_correction(self):
        self.assertEqual(set(guard.recovery_policy.PROTOCOL_HINTS), self.memory.protocols)
        for code,name,stage in (("checkpoint","ticket_checkpoint","checkpoint"),
                                ("repeat_read","ticket_read_file","execute"),
                                ("section_size","create_file","output")):
            with self.subTest(code=code):
                req = copy.deepcopy(self.req)
                req["tools"] = [{"type":"function","name":name}]
                self.plan(req,stage=stage).reject(code)
                plan = self.plan(req,stage=stage,part=1)
                self.assertEqual(plan.apply(req)["recovery"],code)
                plan.confirm_format({"status":"completed","output":[{"type":"message","content":[
                    {"type":"output_text","text":"ok"}]}]})
                self.assertEqual(self.memory.snapshot(plan.scope)[code], (1,0))
                plan.confirm_format({"status":"completed","output":[{"type":"function_call","name":name}]})
                self.assertEqual(self.memory.snapshot(plan.scope)[code], (1,1))


if __name__ == "__main__":
    unittest.main()
