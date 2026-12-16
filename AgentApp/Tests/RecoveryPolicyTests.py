"""Policy invariants at the relay boundary. No provider or desktop required."""
import hashlib
import tempfile
import copy
import json
import sys
import unittest
from unittest.mock import patch
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import budget_guard as guard
from NativeCorrectionTests import request as proposal, CALL, packets, frames
from ContextProjectionTests import MAP, document, request, user


class RecoveryPolicyTests(unittest.TestCase):
    def setUp(self):
        self.req = request([user("继续", "live")])
        self.req["model"] = "fixture"
        self.req["tools"] = [{"name":"create_file", "type":"function"}]
        guard.bind_create_file(self.req["tools"][0], MAP, "output")

    def test_host_window_reserve_and_margin_are_authoritative(self):
        policy = dict(window=98304,reserve=6000,margin=31)
        checked = guard.budget_policy({"budgetPolicy":policy})
        self.assertEqual(guard.request_limits(checked,131072,None),(98304,6000,92273))
        self.assertEqual(guard.request_limits(checked,16000,5000),(16000,4000,11969))
        self.assertEqual(guard.request_limits(checked,16000,10),(16000,10,15959))
        for fields in ({}, {"reserve":0}, {"margin":True}, {"window":-1}, {"reserve":24577}, {"new":1}):
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                guard.budget_policy({"budgetPolicy":{**policy,**fields}} if fields else {})

    def test_deployed_document_limits_are_complete_and_unambiguous(self):
        source = Path(__file__).resolve().parents[1]/"Modules"/"Shared"/"DocumentLimits.def"
        with tempfile.TemporaryDirectory() as folder, patch.object(guard,"__file__",str(Path(folder)/"budget_guard.py")):
            spec = Path(folder)/source.name
            valid = source.read_text(encoding="ascii")
            spec.write_text(valid,encoding="ascii")
            self.assertEqual(guard.load_document_limits(),guard.DOC)
            for invalid in (valid.split("\n",1)[1], valid + valid, valid + "\nDOCUMENT_LIMIT(Other, 1)",
                            valid.replace("MaxParts, 64","MaxParts, 0")):
                spec.write_text(invalid,encoding="ascii")
                with self.assertRaises(ValueError):
                    guard.load_document_limits()

    def test_plan_requires_a_current_development_grant_and_live_definition(self):
        def menu(live=True, **changes):
            ctx = dict(agent_id="worker",session_id="worker",agent_role="component_lead",project_id="project",
                       workspace_roots=["/fixture"],allow_plan=True)
            ctx.update(changes)
            plan = dict(type="function",name="update_plan")
            req = request([user("Explain the convention", "live"),dict(type="additional_tools",tools=[plan])])
            req["tools"] = [dict(type="function",name="read_file")] + ([plan] if live else [])
            guard.bind_session_tools(req,ctx,{"project":[dict(id="worker",role="component")]})
            self.assertEqual(req["input"][-1]["tools"],[])
            return {t["name"] for t in req["tools"]}
        self.assertEqual(menu(),{"read_file","update_plan"})
        for policy in (dict(live=False),dict(allow_plan=False),dict(verificationOnly=True),
                       dict(output_only=True),dict(agent_role="read"),dict(agent_role="test")):
            with self.subTest(policy=policy):
                self.assertEqual(menu(**policy),{"read_file"})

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
        items = document(MAP["output_filename"])[:2]
        req = copy.deepcopy(self.req)
        req["input"].extend(items)
        self.assertEqual(guard.pin_document_cursor(req, MAP), 2)
        req = copy.deepcopy(self.req)
        req["input"].extend([*items, dict(items[-1],call_id="unknown")])
        self.assertIsNone(guard.pin_document_cursor(req, MAP))
        self.assertNotIn("enum",req["tools"][0]["parameters"]["properties"]["part"])
        self.assertNotIn("enum",self.req["tools"][0]["parameters"]["properties"]["part"])

    def test_replayed_page_requires_an_exact_native_receipt_and_binding(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        store = guard.NativeCorrections(guard.task_usage.Ledger(Path(scratch.name)/"provider-usage.jsonl"))
        key, binding, billing = ("actor","thread","turn"), b"ticket-grants", "a"*64
        target = ("file",1,80)
        token = store.issue(key,binding,billing,"read",requested_read=target,proposal=bytes(32))
        self.assertRegex(token,r"^[0-9a-f]{64}$")
        receipt = hashlib.sha256(bytes.fromhex(token)).digest()
        self.assertEqual(store.requested_read(key,receipt),target)
        self.assertIsNone(store.requested_read(("actor","thread","other"),receipt))
        for wrong in (None,bytes(32),token.encode(),b"rejected"):
            self.assertIsNone(store.requested_read(key,wrong))
            with self.assertRaises(ValueError):
                store.consume(key,binding,billing,wrong,proposal=bytes(32))
        with self.assertRaises(ValueError):
            store.consume(key,b"other",billing,receipt,proposal=bytes(32))
        self.assertEqual(store.consume(key,binding,billing,receipt,proposal=bytes(32)),"read")
        self.assertIsNone(store.requested_read(key,receipt))
        with self.assertRaises(ValueError):
            store.consume(key,binding,billing,receipt,proposal=bytes(32))
        self.assertFalse(store.issue(key,binding,billing,"read",proposal=bytes(32)))

    def test_only_complete_unreleased_native_stream_is_correctable(self):
        payload = proposal()
        def eligible(wire, req=payload):
            return guard.tool_rejection.eligible(guard.BufferedStream(wire),req,batch=False)
        wire = packets(*frames(CALL))
        self.assertTrue(eligible(wire))
        self.assertFalse(eligible(packets(*frames(CALL)[:-1])))
        self.assertFalse(eligible(wire,dict(payload,stream=False)))
        text = {"type":"response.output_text.delta","delta":"visible"}
        self.assertFalse(eligible(packets(text,*frames(CALL))))
        with self.assertRaises(ValueError):
            eligible(wire[:-2])

    def test_uncompacted_history_is_untouched_even_when_large(self):
        messages=[user("task","old"),
                  dict(type="function_call",name="read_file",call_id="large",arguments="{}"),
                  dict(type="function_call_output",call_id="large",output="evidence"*100000),
                  user("next","live")]
        payload=request(messages)
        before=copy.deepcopy(payload)
        self.assertEqual(guard.project_request(payload,{**MAP,"output_only":False}),{})
        self.assertEqual(payload,before)

    def test_recovered_progress_is_bound_to_the_original_ticket(self):
        import ticket_context
        source = dict(session="s",thread="t",turn="prior",number=1,notes=["old","a","b","c"*650])
        def visible(data):
            return ticket_context.recovery_progress(data,"s","t","prior",1)
        self.assertEqual(visible(source),["a","b","c"*600])
        for changes in (dict(session="wrong"),dict(thread="other"),dict(turn="new"),dict(number=True),
                        dict(number=2),dict(notes="injected")):
            self.assertEqual(visible(dict(source,**changes)),[])
        self.assertEqual(visible(None),[])


if __name__ == "__main__":
    unittest.main()
