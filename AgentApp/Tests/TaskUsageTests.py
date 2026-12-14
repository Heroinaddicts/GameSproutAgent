"""Budget and no-charge rejection tests. Both HTTP endpoints are isolated loopback fixtures."""
from datetime import datetime
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).parent))
from DeepSeekFineCountTests import harness
MODULE = Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"
sys.path.insert(0, str(MODULE))
import budget_guard
from task_usage import BudgetRejected, Ledger, identity, policy, price


FLASH = "deepseek-flash"
PRO = "deepseek-v4-pro"


def at(s):
    return int(datetime.fromisoformat(s + "+08:00").timestamp())


OFF = at("2026-12-14T19:52:21")
PEAK = at("2026-12-14T11:00:00")


def row(now, hits=0):
    return dict(time_unix=now, model=FLASH, input=6000, cached=hits, output=500)


class UsageTests(unittest.TestCase):
    def setUp(self):
        root = TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.root = Path(root.name)
        self.path = self.root / "journal"

    def test_prices_and_boundaries(self):
        self.assertEqual(price(FLASH, OFF, 851323, 618624, 16006), 309095480)
        self.assertEqual(price(FLASH, PEAK, 100, 50, 10), 182000)
        self.assertEqual(price(PRO, PEAK, 100, 50, 10), 735000)
        self.assertEqual(price(PRO, at("2026-10-01T10:30"), 100, 50, 10), 367500)
        self.assertEqual(price(FLASH, at("2026-12-14T12:00"), 100, 50, 10), 91000)
        self.assertEqual(price(FLASH, at("2026-12-13T10:00"), 100, 50, 10), 91000)
        self.assertIsNone(price(FLASH, OFF, 100, 101, 10))
        self.assertIsNone(price("local", OFF, 100, 20, 10))

    def test_inflight_restarts_retries_and_day(self):
        ledger = Ledger(self.path)
        cap = (2, 1, 1)
        t = ledger.reserve("a", FLASH, cap, False, 6000, 500, OFF)
        with self.assertRaisesRegex(BudgetRejected, "今日预算"):
            ledger.reserve("b", FLASH, cap, False, 6000, 500, OFF)
        ledger.finish(t, None)
        t = ledger.reserve("a", FLASH, cap, False, 6000, 500, OFF)
        result = ledger.finish(t, row(OFF))
        self.assertEqual(result["daily_cost_nano_cny"], 8_000_000)
        ledger = Ledger(self.path)
        with self.assertRaisesRegex(BudgetRejected, "今日预算"):
            ledger.reserve("b", FLASH, cap, False, 6000, 500, OFF)
        tomorrow = OFF + 86400
        t = ledger.reserve("a", FLASH, cap, True, 6000, 500, tomorrow)
        with self.assertRaisesRegex(BudgetRejected, "自动重试"):
            ledger.reserve("a", FLASH, cap, True, 1, 1, tomorrow)
        result = ledger.finish(t, row(tomorrow))
        self.assertEqual((result["requests"], result["retries"], result["daily_cost_nano_cny"],
                          result["cost_nano_cny"]), (2, 1, 8_000_000, 16_000_000))
        with self.assertRaisesRegex(BudgetRejected, "任务预算"):
            ledger.reserve("a", FLASH, cap, False, 6000, 500, tomorrow)
        with self.assertRaisesRegex(BudgetRejected, "自动重试"):
            Ledger(self.path).reserve("a", FLASH, cap, True, 1, 1, tomorrow)
        self.assertNotEqual(identity({"task_id":"one"}), identity({"task_id":"two"}))
        for v in (1.0, -2, True, "5"):
            with self.assertRaises(ValueError):
                policy({"retry_limit":v})

    def test_missing_usage_never_assumed_free(self):
        ledger = Ledger(self.path)
        t = ledger.reserve("a", FLASH, (1,0,0), False, 6000, 500, OFF)
        snap = ledger.finish(t, row(OFF, None))
        self.assertIsNone(snap["cached"])
        self.assertEqual(snap["unknown_requests"], 1)
        self.assertNotIn("cost_nano_cny", snap)
        with self.assertRaisesRegex(BudgetRejected, "任务预算"):
            Ledger(self.path).reserve("a", FLASH, (1,0,0), False, 6000, 500, OFF)
        with self.assertRaisesRegex(BudgetRejected, "无法估算"):
            ledger.reserve("a", "unknown", (0,1,0), False, 6000, 500, OFF)

    def test_ordinary_restore_instructions_and_limits(self):
        context = dict(output_directory="/output", output_parts_required=True, output_only=True,
                       output_parts=True, output_writable=True, agent_id="s", session_id="s",
                       agent_role="project_lead", task_id="private-accounting",
                       output_draft=dict(next_part=3, path="@output/test.html", tail="untrusted text"))
        req = {"input":[{"role":"user","content":"继续"}],
               "tools":[{"type":"function","name":"mcp__gamesprout_project__create_file"}]}
        budget_guard.pin_agent_context(req, context, False)
        self.assertNotIn("private-accounting", str(req))
        self.assertIn("output_draft.next_part", req["instructions"])
        self.assertNotIn("part=1", req["instructions"])
        self.assertNotIn("untrusted text", req["instructions"])
        self.assertIn("保存在本机", budget_guard.ordinary_limit_hint(req, {}, context))

    def test_relay_rejects_before_generation_and_resets_between_tasks(self):
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH, window=1048576, target=0) as h:
            def task(task_id):
                data = json.loads(h.policy.read_bytes())
                data["agents"]["component"]["pinnedContext"]["task_id"] = task_id
                h.policy.write_text(json.dumps(data), encoding="utf-8")
            task("local-task-hash")
            req = {"model":FLASH, "input":"hello" * 4000, "max_output_tokens":128}
            h.routes.default.limits = (1, 0, -1)
            h.fine_body = {"input_tokens": 43000}
            status, body = h.request(req)
            self.assertEqual(status, 400)
            self.assertIn("任务预算", str(body))
            self.assertFalse([x for x in h.records if x["path"].endswith("/responses")])
            h.routes.default.limits = (20, 0, -1)
            h.response_body["usage"]["input_tokens_details"] = {"cached_tokens": 37000}
            for expected in (1, 2, 1):
                if expected == 1 and any(e["kind"] == "task_usage" for e in h.events):
                    task("second-task-hash")
                self.assertEqual(h.request(req)[0], 200)
                event = [e for e in h.events if e["kind"] == "task_usage"][-1]
                snap = event["task_usage"]
                self.assertEqual(snap["requests"], expected)
                self.assertEqual(snap["cached"], 37000 * expected)
                self.assertGreater(snap["cost_nano_cny"], 0)
                self.assertIn("bindingTask", event)
            self.assertNotIn("task-hash", str(h.records))
            self.assertNotIn("task-hash", (self.root / "provider-usage.jsonl").read_text())

    def test_path_only_delivery_no_provider_calls(self):
        import hashlib
        from ContextProjectionTests import WRITER, pair, user
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH) as h:
            data = json.loads(h.policy.read_bytes())
            facts = data["agents"]["component"]["pinnedContext"]
            facts.update(WRITER, task_id="fixture", output_path_only=True, agent_id="component",
                         session_id="component", agent_role="component_lead", output_filename="audit.html")
            h.policy.write_bytes(budget_guard.encode(data))
            tools = [{"type":"namespace", "name":"mcp__gamesprout_project", "tools":[{"type":"function","name":"create_file"}]}]
            name = "@output/audit.html"
            path = "D:\\exports\\audit.html"
            content = "<html>ok</html>"
            version = hashlib.sha256(content.encode()).hexdigest()
            first = pair("c1","create_file",dict(path=name,content="<html>",part=1,final=False),
                         dict(ok=True,path=name,part=1,staged=True,next_part=2))
            last = pair("c2","create_file",dict(path=name,content="ok</html>",part=2,final=True),
                        dict(ok=True,path=name,output_path=path,status="added",version=version))
            req = dict(model=FLASH, tools=tools, input=[user("只回复路径","active"), *first, *last])
            status, body = h.request(req)
            self.assertEqual(status, 200)
            self.assertFalse(h.records)
            self.assertEqual(body["output"][0]["content"][0]["text"], chr(96)+path+chr(96))
            import http.client
            req["stream"] = True
            client = http.client.HTTPConnection(h.endpoint.hostname, h.endpoint.port, timeout=5)
            try:
                client.request("POST", "/v1/responses", budget_guard.encode(req), {"thread-id":"small"})
                stream = client.getresponse()
                self.assertEqual(stream.status, 200)
                body = stream.read()
            finally:
                client.close()
            self.assertFalse(h.records)
            self.assertIn("response.output_text.delta", str(body))
            self.assertIn("response.completed", str(body))
            for wrong in ({"output_directory":"D:/another"}, {"output_filename":"bad.md"},
                          {"output_path_only":False}, {"output_draft":{"next_part":2}}):
                self.assertIsNone(budget_guard.projection.confirmed_path(req, {**facts, **wrong}))
            first[0]["arguments"] = first[0]["arguments"].replace("html", "lost")
            self.assertIsNone(budget_guard.projection.confirmed_path(req, facts))

    def test_parent_pipe_limits_are_immutable(self):
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH) as h:
            spec = dict(base_url=h.origin, model=FLASH, context_window=1048576, api_key="",
                        max_output_tokens=0, output_budget_tokens=0, task_budget_fen=10,
                        daily_budget_fen=40, retry_limit=0)
            frame = {"op":"routes","routes":{"actor":spec}}
            h.routes.replace(frame)
            self.assertEqual(h.routes.routes["actor"].limits, (10,40,0))
            spec["retry_limit"] = 2
            with self.assertRaises(ValueError):
                h.routes.replace(frame)


if __name__ == "__main__":
    unittest.main()
