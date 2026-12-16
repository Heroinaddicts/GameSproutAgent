"""Private native memory channel. No model, credentials or shared Codex home."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
from pathlib import Path
import queue
import re
import sys
import threading
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import lesson_engine


class MemoryPeer:
    """In-process RPC peer for relay tests. The production transport is exercised unchanged."""
    def __init__(self):
        self.frames = []
        self.witnesses = {}
        self.bridge = lesson_engine.NativeMemory(self.send)

    @contextmanager
    def attached(self):
        import DeepSeekFineCountTests as backend
        serving = backend.serving

        @contextmanager
        def serve(server):
            if hasattr(server, "policy"):
                self.bridge = server.native_memory = lesson_engine.NativeMemory(self.send)
            with serving(server):
                yield
        with patch.object(backend, "serving", serve):
            yield

    def send(self, **frame):
        assert frame["kind"] == "native_memory" and frame["op"] in ("observe", "read")
        assert re.fullmatch("[a-f0-9]{32}", frame["requestId"])
        assert re.fullmatch("[a-f0-9]{64}", frame["scope"])
        assert set(frame) == ({"kind","op","requestId","agent","thread","turn","modelRoute","scope","project","model"}
                              | ({"observation"} if frame["op"]=="observe" else set()))
        self.frames.append(frame)
        key = tuple(frame[k] for k in ("agent","project","thread","modelRoute","model","scope"))
        result = {}
        if frame["op"] == "observe":
            change = frame["observation"]
            assert set(change) in ({"tool","pattern","fingerprint","proof","verifiedAt"},
                                   {"tool","pattern","fingerprint","proof","verifiedAt","recipe"})
            for field in ("tool","pattern","fingerprint","proof"):
                assert re.fullmatch("[a-f0-9]{64}", change[field])
            assert type(change["verifiedAt"]) is int
            item = key,change["tool"],change["pattern"]
            old = self.witnesses.get(item)
            if "recipe" not in change:
                assert old and old["fingerprint"] == change["fingerprint"]
                del self.witnesses[item]
                result["outcome"] = "revoked"
            else:
                assert len(change["recipe"]) == 4 and all(type(i) is int and 0<=i<=65535 for i in change["recipe"])
                if old and old["fingerprint"] != change["fingerprint"]:
                    old = None
                if old and (old["turn"]==frame["turn"] or old["proof"]==change["proof"] or old["first"]):
                    result["outcome"] = "ignored"
                else:
                    self.witnesses[item] = dict(change,turn=frame["turn"],first=old and old["turn"])
                    result["outcome"] = "verified" if old else "candidate"
        else:
            items = [dict({k:w[k] for k in ("tool","recipe","pattern","fingerprint")},
                          verified=bool(w["first"] and frame["turn"] not in (w["turn"],w["first"])))
                     for (binding,_,_),w in self.witnesses.items() if binding==key]
            result["summary"] = json.dumps(items) if items else None
        self.bridge.accept(dict(op="memory",requestId=frame["requestId"], result=result))


class RecoveryMemoryTests(unittest.TestCase):
    def test_out_of_order_results_cannot_cross_sessions(self):
        frames = queue.Queue()
        bridge = lesson_engine.NativeMemory(lambda **frame: frames.put(frame))
        with ThreadPoolExecutor(8) as pool:
            requests = [pool.submit(bridge.request, op="read",agent=str(i)) for i in range(8)]
            batch = [frames.get(timeout=2) for _ in requests]
            self.assertEqual(len({f["requestId"] for f in batch}),8)
            for frame in reversed(batch):
                bridge.accept(dict(requestId="unknown",result={"summary":"foreign"}))
                bridge.accept(dict(requestId=frame["requestId"],result={"summary":frame["agent"]}))
                bridge.accept(dict(requestId=frame["requestId"],result={"summary":"duplicate"}))
            self.assertEqual([r.result() for r in requests],[{"summary":str(i)} for i in range(8)])
        self.assertFalse(bridge.waiting)

    def test_pipe_close_wakes_inflight_and_stops_new_requests(self):
        frames = queue.Queue()
        bridge = lesson_engine.NativeMemory(lambda **frame: frames.put(frame))
        with ThreadPoolExecutor(2) as pool:
            requests = [pool.submit(bridge.request,op="read") for _ in range(2)]
            frames.get(timeout=2)
            frames.get(timeout=2)
            bridge.close()
            self.assertEqual([r.result(timeout=1) for r in requests],[{},{}])
        self.assertEqual(bridge.request(op="read"),{})
        self.assertTrue(frames.empty())
        self.assertFalse(bridge.waiting)

    def test_timeout_late_success_and_restarted_bridge(self):
        frames = []
        new = lambda: lesson_engine.NativeMemory(lambda **f: frames.append(f))
        first = new()
        with patch.object(threading.Event,"wait",return_value=False):
            self.assertEqual(first.request(op="observe"),{})
        self.assertFalse(first.waiting)
        packet = dict(requestId=frames[0]["requestId"],result={"outcome":"verified"})
        first.accept(packet)
        restarted = new()
        restarted.accept(packet)
        self.assertFalse(restarted.waiting)
        self.assertEqual(len(frames),1)

    def test_failed_write_and_malformed_frame(self):
        def fail(**_):
            raise BrokenPipeError
        bridge = lesson_engine.NativeMemory(fail)
        with self.assertRaises(BrokenPipeError):
            bridge.request(op="observe")
        self.assertFalse(bridge.waiting)
        bridge.send = lambda **frame: bridge.accept(dict(requestId=frame["requestId"],result=["untrusted"]))
        self.assertEqual(bridge.request(op="read"),{})
        self.assertFalse(bridge.waiting)

    def test_bounded_inflight_no_fallback(self):
        bridge = lesson_engine.NativeMemory(lambda **frame:self.fail("unexpected RPC"))
        bridge.waiting.update({i:(threading.Event(),{}) for i in range(64)})
        self.assertEqual(bridge.request(op="read"),{})
        bridge.close()
        self.assertFalse(bridge.waiting)


if __name__ == "__main__":
    unittest.main()
