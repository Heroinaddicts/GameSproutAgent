"""Unknown execution failures through the real relay, with a loopback model and a local reader."""
import hashlib
from contextlib import contextmanager
import json
import re
import tempfile
import time
import unittest
from pathlib import Path
from uuid import uuid4

from ContextProjectionTests import HEADER, request, user
from DeepSeekFineCountTests import harness
from RecoveryRelayTests import FLASH, GUARD, bind, reply
from RecoveryMemoryTests import MemoryPeer
from budget_guard import DOC


DIAGNOSIS = "AgentApp diagnosis"
LEARNED = "AgentApp verified experience"
PRIVATE = "private-tenant-file"
ORIGINAL = PRIVATE + ".txt"
OTHER = "another-file.txt"
TERMINAL = dict(type="message", role="assistant", content=[dict(type="output_text", text="done")])


def digest(text):
    return hashlib.sha256(text.encode()).hexdigest()


def advice(body):
    return "\n".join(str(item.get("content", "")) for item in body["input"] if item.get("role") == "developer")


def read(key, count, path=ORIGINAL):
    return dict(type="function_call", name="read_file", call_id=key,
                arguments=json.dumps(dict(path=path, start_line=1, line_count=count)))


class UnknownRecoveryRelayTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.budget = self.root / "budget"
        self.native = MemoryPeer()
        self.error_id = "fixture-" + uuid4().hex
        self.limit = 11 + uuid4().int % 19
        for path in ORIGINAL, OTHER:
            (self.root / path).write_text("\n".join(f"fixture-content-{i}" for i in range(100)), encoding="utf-8")

    @contextmanager
    def relay(self):
        with self.native.attached(), harness(GUARD, self.budget, model=FLASH, window=1048576, target=0) as h:
            yield h
            self.assertFalse((self.budget / "verified-lessons.json").exists())
            self.assertFalse((self.budget / "recovery-memory.json").exists())
            self.assertFalse(self.native.bridge.waiting)

    def task(self, h, project="fixture", *, max_count=200):
        self.turn = str(uuid4())
        bind(h, self.turn, project=project, document=False)
        state = json.loads(h.policy.read_bytes())
        state["agents"]["component"]["pinnedContext"]["learnableReadControls"] = {"read_file":{"line_count":"quantity"}}
        h.policy.write_text(json.dumps(state),encoding="utf-8")
        payload = request([user("Read the first page", self.turn)])
        payload["client_metadata"]["x-codex-turn-metadata"] = json.dumps(dict(turn_id=self.turn, request_kind="turn"))
        schema = dict(type="object", required=["path"], additionalProperties=False, properties=dict(
            path=dict(type="string"), start_line=dict(type="integer", minimum=1),
            public_note=dict(type="string", maxLength=DOC["NoteUnits"]),
            line_count=dict(type="integer", minimum=1, maximum=max_count)))
        tool = dict(type="function", name="read_file", parameters=schema)
        payload.update(model=FLASH, tools=[tool])
        return payload

    def send(self, h, payload, model=TERMINAL):
        # Every step is a normal model request. Neither diagnosis nor verification
        # may secretly trigger a second request or replay an executed operation.
        h.response_body = lambda body: reply(model(body) if callable(model) else model)
        offset = len(h.records)
        status, response = h.request(payload)
        self.assertEqual(status, 200, response)
        sent, = [r["body"] for r in h.records[offset:] if r["path"].endswith("/responses")]
        return sent, response["output"][0]

    def execute(self, payload, call, *, evidence="valid"):
        # Simulate the executor returning as many whole rows as the output buffer allows.
        # Only the executor has access to the fixture. The model receives its output.
        args = json.loads(call["arguments"])
        path = args["path"]
        self.assertIn(path, (ORIGINAL, OTHER))
        self.assertEqual(args["start_line"], 1)
        count = args["line_count"]
        fields = {}
        source = self.root / path
        if not source.exists():
            status, raw = "failed", self.error_id
        else:
            status = "completed"
            content = source.read_text(encoding="utf-8")
            lines = content.splitlines()
            returned = min(len(lines), count, self.limit)
            if returned < len(lines):
                fields = dict(effectiveReadControls={"line_count":count},
                              readPageEvidence=dict(version=digest(content),requested=count,returned=returned,
                                outcome="output_limit" if returned < count else "page_limit"))
            raw = "version=" + digest(content) + "\n" + "".join(
                f"{path}:{i}: {line}\n" for i, line in enumerate(lines[:returned], 1))
        key = call["call_id"]
        if evidence != "absent":
            # Mirror ToolRunModule::Save. History alone is not an execution receipt.
            base = self.root / "project-tool-runs" / digest("component")
            base.mkdir(parents=True, exist_ok=True)
            row = dict(session="component", thread="small", turn=self.turn, id=key, cwd="/fixture",
                       startedMs=time.time_ns()//1_000_000,
                       name="read_file", args=args, status=status, output=raw, **fields)
            if evidence == "running":
                row["status"] = "running"
            elif evidence == "mismatch":
                row["output"] = "unrelated output"
            target = base / (digest("\0".join(("small", self.turn, key))) + ".json")
            target.write_text(json.dumps(row), encoding="utf-8")
        output = [dict(type="input_text", text=t) for t in (HEADER, raw)]
        payload["input"].extend([call, dict(type="function_call_output", call_id=key, output=output)])
        return status

    def entries(self):
        return list(self.native.witnesses.values())

    def confirm_independently(self,h):
        payload = self.task(h)
        sent, bad = self.send(h,payload,read("independent",80,OTHER))
        self.assertNotIn(LEARNED,advice(sent))
        self.assertEqual(self.execute(payload,bad),"completed")
        sent, fixed = self.send(h,payload,read("confirmation",self.limit,OTHER))
        self.assertNotIn(DIAGNOSIS,advice(sent))
        self.assertNotIn(LEARNED,advice(sent))
        self.assertEqual(self.execute(payload,fixed),"completed")
        self.send(h,payload)
        self.assertTrue(any(e.get("action")=="verified" and e.get("reason")=="execution" for e in h.events))

    def test_limited_page_execution_proof_then_first_request_prevention_after_restart(self):
        def diagnose(body):
            # The next page size can be derived from the visible lines. Private
            # execution evidence may not be supplied to the provider.
            self.assertNotIn("readPageEvidence",str(body))
            self.assertNotIn("effectiveReadControls",str(body))
            count = str(body["input"]).count("fixture-content-")
            return read("repair",count) if count else TERMINAL

        with self.relay() as h:
            payload = self.task(h)
            sent, bad = self.send(h, payload, read("bad", 80))
            self.assertNotIn(LEARNED, advice(sent))
            self.assertEqual(self.execute(payload, bad), "completed")
            sent, fixed = self.send(h, payload, diagnose)
            self.assertNotIn(DIAGNOSIS, advice(sent))
            self.assertNotIn(self.error_id, advice(sent))
            self.assertEqual(json.loads(fixed["arguments"])["line_count"], self.limit)
            self.assertFalse(self.entries(), "a proposed call is not execution proof")
            self.assertEqual(self.execute(payload, fixed), "completed")
            self.send(h, payload)
            self.assertEqual(len(self.entries()), 1)
            self.assertIsNone(self.entries()[0]["first"])
            self.assertTrue(any(e.get("action")=="candidate" and e.get("reason")=="execution" for e in h.events))
            retained = json.dumps(self.native.frames) + str(h.events)
            for secret in (self.error_id, PRIVATE, "fixture-content-", h.api_key, "runtime line_count ceiling"):
                self.assertNotIn(secret, retained)
            rows = (self.budget / "provider-usage.jsonl").read_text(encoding="utf-8").splitlines()
            self.assertEqual([json.loads(row)["retry"] for row in rows], [False, False, False])

        with self.relay() as h:
            self.confirm_independently(h)

        with self.relay() as h:
            sent, _ = self.send(h, self.task(h, "different-project"))
            self.assertNotIn(LEARNED, advice(sent))
            sent, _ = self.send(h, self.task(h, max_count=1))
            self.assertNotIn(LEARNED, advice(sent))
            disabled = self.task(h)
            disabled["tools"] = []
            sent, _ = self.send(h, disabled)
            self.assertNotIn(LEARNED, advice(sent))
            self.assertFalse(sent.get("tools"))

            def informed(body):
                note = advice(body)
                learned = LEARNED in note and "line_count" in note and str(self.limit) in note
                return read("prevention", self.limit if learned else 80, OTHER)

            payload = self.task(h)
            sent, good = self.send(h, payload, informed)
            self.assertIn(LEARNED, advice(sent))
            self.assertNotIn(PRIVATE, str(sent))
            self.assertNotIn(self.error_id, str(sent))
            self.assertEqual(self.execute(payload, good), "completed")

    def test_missing_file_or_short_read_never_teaches_a_page_size(self):
        with self.relay() as h:
            file = self.root / ORIGINAL
            original = file.read_bytes()
            for variant in ("missing","short","modified"):
                with self.subTest(variant=variant):
                    payload = self.task(h)
                    if variant=="missing":
                        file.unlink()
                    elif variant=="short":
                        file.write_text("one line",encoding="utf-8")
                    self.assertEqual(self.execute(payload, read("before",80)),
                                     "failed" if variant=="missing" else "completed")
                    sent,_ = self.send(h,payload)
                    self.assertEqual(DIAGNOSIS in advice(sent),variant=="missing")
                    file.write_bytes(original + (b"revision" if variant=="modified" else b""))
                    self.assertEqual(self.execute(payload,read("after",self.limit)),"completed")
                    self.send(h,payload)
                    self.assertFalse(self.entries())
                    self.assertFalse(any(f["op"]=="observe" for f in self.native.frames))

    def test_unchanged_execution_failure_is_not_sent_back_to_host(self):
        (self.root / ORIGINAL).unlink()
        with self.relay() as h:
            for stream in (False, True):
                payload = self.task(h)
                payload["stream"] = stream
                self.assertEqual(self.execute(payload, read("first", 80)), "failed")
                retry = read("new-id", 80)
                args = dict(json.loads(retry["arguments"]), public_note="different description")
                retry["arguments"] = json.dumps(args, sort_keys=True)
                h.response_body = reply(retry)
                offset = len(h.records)
                events_before = len(h.events)
                status, result = h.request(payload)
                self.assertEqual(status, 400, result)
                self.assertIn("未重复执行", str(result))
                event, = [e for e in h.events[events_before:] if e["kind"] == "tool_validation"]
                self.assertEqual((event["reason"],event["executed"],event["correction"]),
                                 ("already_submitted",False,"blocked"))
                self.assertNotIn("different description",str(event))
                self.assertNotIn(ORIGINAL,str(event))
                self.assertEqual(len([r for r in h.records[offset:] if r["path"].endswith("/responses")]), 1)
                self.assertFalse(self.entries())

    def test_unconfirmed_success_and_a_different_target_do_not_promote_advice(self):
        with self.relay() as h:
            for variant in ("absent", "running", "mismatch", "different-target"):
                with self.subTest(variant=variant):
                    payload = self.task(h)
                    _, first = self.send(h, payload, read("first", 80))
                    self.execute(payload, first)
                    path = OTHER if variant == "different-target" else ORIGINAL
                    sent, second = self.send(h, payload, read("candidate", self.limit, path))
                    self.assertNotIn(DIAGNOSIS, advice(sent))
                    self.execute(payload, second, evidence=variant)
                    self.send(h, payload)
                    self.assertFalse(self.entries())

    def test_history_without_host_failure_cannot_start_learning(self):
        (self.root / ORIGINAL).unlink()
        with self.relay() as h:
            payload = self.task(h)
            self.execute(payload, read("only-in-history", 80), evidence="absent")
            sent, _ = self.send(h, payload)
            self.assertNotIn(DIAGNOSIS, advice(sent))
            self.assertFalse(self.entries())

    def test_a_past_limit_and_a_new_page_do_not_establish_a_repair(self):
        with self.relay() as h:
            old = self.task(h)
            _, call = self.send(h, old, read("prior", 80))
            self.execute(old, call)
            current = self.task(h)
            current["input"][:0] = old["input"]
            sent, call = self.send(h, current, read("later", self.limit))
            self.assertNotIn(DIAGNOSIS, advice(sent))
            self.execute(current, call)
            self.send(h, current)
            self.assertFalse(self.entries())

    def test_no_promotion_from_parallel_imported_or_intervening_calls(self):
        with self.relay() as h:
            payload = self.task(h)
            self.execute(payload, read("a",80))
            self.execute(payload, read("b",self.limit))
            self.send(h, payload)
            self.assertFalse(self.entries(), "prior unrelated observations are not a diagnostic experiment")
            for kind in ("parallel", "intervening", "missing", "changed-query", "new-task"):
                with self.subTest(kind=kind):
                    payload = self.task(h)
                    self.execute(payload, read("a",80))
                    self.send(h, payload)
                    if kind in ("intervening","missing"):
                        self.execute(payload, read("middle",1,OTHER),
                                     evidence="absent" if kind=="missing" else "valid")
                    repair = read("b",self.limit)
                    if kind == "changed-query":
                        repair["arguments"] = json.dumps(dict(json.loads(repair["arguments"]),root="new"))
                    self.execute(payload, repair)
                    if kind == "parallel":
                        payload["input"][-2],payload["input"][-3] = payload["input"][-3],payload["input"][-2]
                    if kind == "new-task":
                        bind(h, str(uuid4()), document=False)
                    self.send(h, payload)
                    self.assertFalse(self.entries())

    def test_counterexample_revokes_the_advice_and_history_does_not_reinstate_it(self):
        with self.relay() as h:
            old = self.task(h)
            self.execute(old,read("a",80))
            self.send(h,old)
            self.execute(old,read("b",self.limit))
            self.send(h,old)
            self.assertEqual(len(self.entries()),1)
            self.confirm_independently(h)
            current = self.task(h)
            self.assertIn(LEARNED, advice(self.send(h,current)[0]))
            self.limit -= 1
            self.execute(current,read("counterexample", self.limit+1))
            presented,_ = self.send(h,current)
            self.assertNotIn(LEARNED,advice(presented))
            self.assertFalse(self.entries())
            self.send(h,old)
            self.assertFalse(self.entries())
        with self.relay() as h:
            self.assertNotIn(LEARNED, advice(self.send(h,self.task(h))[0]))

    def test_different_files_with_the_same_proven_page_adjustment_share_one_observation(self):
        with self.relay() as h:
            seen = []
            for path in (ORIGINAL,OTHER):
                payload = self.task(h)
                self.execute(payload,read("failed",80,path))
                self.send(h,payload)
                self.execute(payload,read("fixed",self.limit,path))
                self.send(h,payload)
                entry, = self.entries()
                self.assertNotIn(path, str(entry))
                seen.append(entry)
            self.assertEqual(seen[0]["fingerprint"],seen[1]["fingerprint"])
            self.assertEqual(seen[0]["pattern"],seen[1]["pattern"])
            self.assertNotEqual(seen[0]["proof"],seen[1]["proof"])
            self.assertIn(LEARNED,advice(self.send(h,self.task(h))[0]))

            # A malformed latest receipt is neither a counterexample nor a blank request.
            current = self.task(h)
            self.execute(current,read("bad-record",self.limit),evidence="mismatch")
            self.assertNotIn(LEARNED,advice(self.send(h,current)[0]))
            self.assertEqual(self.entries(),[seen[1]])
            # The previously failing quantity now succeeds. Retire the stale constraint.
            self.limit = 90
            current = self.task(h)
            self.execute(current,read("old-value-works",80))
            self.send(h,current)
            self.assertFalse(self.entries())

    def test_same_turn_multiple_experiments_remain_candidate_and_counterexample_revokes_it(self):
        with self.relay() as h:
            payload = self.task(h)
            for suffix in ("1","2"):
                self.execute(payload,read("a"+suffix,80))
                self.send(h,payload)
                self.execute(payload,read("b"+suffix,self.limit))
                self.send(h,payload)
                self.assertIsNone(self.entries()[0]["first"])
            current = self.task(h)
            self.assertNotIn(LEARNED,advice(self.send(h,current)[0]))
            self.limit -= 1
            self.execute(current,read("counterexample",self.limit+1))
            self.send(h,current)
            self.assertFalse(self.entries())
            self.assertTrue(any(e.get("action")=="revoked" for e in h.events))


if __name__ == "__main__":
    unittest.main()
