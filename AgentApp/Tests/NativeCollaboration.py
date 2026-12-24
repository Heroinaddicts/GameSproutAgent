"""Validate what a Responses peer can actually consume, separately from the raw transcript."""
import json
import re
import secrets
import threading
import time


def messages(rows, role):
    kind = "output_text" if role == "assistant" else "input_text"
    return [part["text"] for row in rows if row.get("type") == "message" and row.get("role") == role
            for part in row["content"] if part.get("type") == kind and isinstance(part.get("text"), str)]


def output_text(value):
    if isinstance(value, str):
        return value
    part, = value
    assert part["type"] == "input_text" and isinstance(part["text"], str)
    return part["text"]


def body(kind, author, recipient, text):
    return f"Message Type: {kind}\nTask name: {recipient}\nSender: {author}\nPayload:\n{text}"


def unpack(row, projected):
    parts = row.get("content")
    if not isinstance(parts, list) or len(parts) != 1:
        return None
    part, = parts
    if part.get("type") != "input_text" or not isinstance(part.get("text"), str):
        return None
    if projected:
        if row.get("type") != "message" or row.get("role") != "user":
            return None
        try:
            envelope = json.loads(part["text"])
        except ValueError:
            return None
        if not isinstance(envelope, dict) or envelope.get("type") != "agent_message" or \
                envelope.get("authority") != "agent_data":
            return None
        return envelope.get("author"), envelope.get("recipient"), envelope.get("content")
    if row.get("type") == "agent_message":
        return row.get("author"), row.get("recipient"), part["text"]
    return None


def delivery(rows, projected, kind, author, recipient, text):
    expected = author, recipient, body(kind, author, recipient, text)
    return sum(unpack(row, projected) == expected for row in rows)


def ordinary_items(rows):
    # This text-only service implements exactly these input item types. A
    # recognized sibling message cannot compensate for an unsupported item.
    for row in rows:
        if row.get("type") in ("function_call", "function_call_output"):
            if not row.get("call_id") or row.get("encrypted_function_args") or row.get("encrypted_content"):
                return False
        elif row.get("type") == "message":
            role = row.get("role")
            if role not in ("user", "system", "developer", "assistant") or not row.get("content"):
                return False
            kind = "output_text" if role == "assistant" else "input_text"
            if any(p.get("type") != kind or not isinstance(p.get("text"), str) for p in row["content"]):
                return False
        else:
            return False
    return True


def check_mode(rows, projected, override=None):
    developer = "\n".join(messages(rows, "developer"))
    mode, = re.findall(r"<multi_agent_mode>(.*?)</multi_agent_mode>", developer, re.S)
    proactive = "Proactive multi-agent delegation is active"
    manual = "Do not spawn sub-agents unless"
    if override is not None:
        assert mode.strip() == override
    elif projected:
        assert proactive in mode and manual not in mode
    else:
        assert manual in mode and proactive not in mode
    assert ('"agent_data"' in developer) == projected


def check_projection():
    """A matching raw byte sequence, tool echo or stale route must never satisfy the peer."""
    key = ("NEW_TASK", "/root", "/root/worker", "only-in-mail-" + secrets.token_hex(6))
    text = body(*key)
    content = [dict(type="input_text", text=text)]
    native = dict(type="agent_message", author=key[1], recipient=key[2], content=content)
    wire = dict(native, content=text, authority="agent_data")

    def projected(envelope):
        return dict(type="message", role="user", content=[dict(type="input_text", text=json.dumps(envelope))])

    positive = projected(wire)
    assert ordinary_items([positive])
    assert not ordinary_items([positive, native])
    assert not ordinary_items([positive, dict(positive, content=[{"type": "encrypted_content"}])])
    assert not ordinary_items([dict(type="function_call", call_id="id", encrypted_function_args=["message"])])
    for mode, good, incompatible in [(False, native, positive), (True, positive, native)]:
        assert delivery([good], mode, *key) == 1 and delivery([good, good], mode, *key) == 2
        wrong = [incompatible, dict(type="function_call", arguments=json.dumps(wire)),
                 dict(type="function_call_output", output=json.dumps(wire)),
                 dict(type="reasoning", summary=content), dict(type="other", metadata=wire),
                 dict(native, author="/root/other"), dict(native, recipient="/root/other"),
                 dict(native, content=[dict(type="input_text", text=text[:-len(key[-1])]),
                                       dict(type="encrypted_content", encrypted_content=key[-1])]),
                 dict(positive, role="developer"), dict(positive, role="assistant"),
                 dict(positive, content=content), dict(positive, content=positive["content"] * 2),
                 projected(dict(wire, authority="system")), projected(dict(wire, author="/root/other")),
                 projected(dict(wire, recipient="/root/other")), projected(dict(wire, content=text[:-1]))]
        assert delivery(wrong, mode, *key) == 0
        assert delivery([good], mode, "MESSAGE", *key[1:]) == 0


class Exchange:
    """Control the fake service's response times. Only the real App Server routes messages and starts turns."""
    ROOT, FULL, FRESH = "/root", "/root/inherited", "/root/independent"

    def __init__(self, projected, call, answer):
        self.projected = projected
        self.model = "deepseek-flash" if projected else "gpt-5.5"
        self.prefix = "projected-" if projected else "native-"
        self.call, self.answer = call, answer
        # The root prompt contains neither assignment nor any reply marker. A full fork
        # can see earlier tool arguments, so even there require an addressed delivery.
        self.question = "inventory-" + secrets.token_hex(8)
        self.tokens = {k: k + "-" + secrets.token_hex(8) for k in
                       ("full", "fresh", "note", "first", "second", "again", "last")}
        self.gates = {name: threading.Event() for name in ("first", "second", "last")}
        self.sampling = threading.Event()
        self.override = None
        self.trace = []
        self.replies = []
        self.origin = time.monotonic()

    def mark(self, step):
        self.trace.append((step, round(1000 * (time.monotonic() - self.origin), 2)))

    def before_response(self, step):
        name = step.removeprefix(self.prefix)
        if name == "send":
            assert self.sampling.wait(10), "the worker did not start"
        if name in self.gates or name == "probe":
            gate = self.gates["first" if name == "probe" else name]
            assert gate.wait(15), f"no wait entered before {name}"
        self.mark("respond-" + name)

    def reply(self, request):
        rows = request["input"]
        if self.projected:
            assert ordinary_items(rows), [(r.get("type"), r.get("role")) for r in rows if not ordinary_items([r])]
        if self.override:
            assert self.override + "-input" in messages(rows, "user")
            check_mode(rows, self.projected, self.override)
            return self.prefix + "override", self.answer("override-reply")
        outputs = {}
        for row in rows:
            if row.get("type") == "function_call_output":
                assert row["call_id"] not in outputs, "duplicate call output"
                outputs[row["call_id"]] = output_text(row["output"])

        def delivered(label, sender, recipient, kind):
            count = delivery(rows, self.projected, kind, sender, recipient, self.tokens[label])
            assert count in (0, 1), f"repeated {label} delivery"
            return bool(count)

        def action(name, operation, **params):
            flags = {} if self.projected or "message" not in params else {"encrypted_function_args": []}
            return name, self.call(name, operation, params, namespace="collaboration", **flags)

        def command(name, operation, label, **params):
            return action(name, operation, message=self.tokens[label], **params)

        def reply(name):
            return name, self.answer(self.tokens[name])

        inherited = delivered("full", self.ROOT, self.FULL, "NEW_TASK")
        independent = delivered("fresh", self.ROOT, self.FRESH, "NEW_TASK")
        assert not (inherited and independent)
        user = self.question in messages(rows, "user")
        if inherited:
            assert user, "full fork lost original input"
            result = reply("second")
        elif independent:
            assert not user and "all" not in outputs and "none" not in outputs
            if "probe" not in outputs:
                assert not delivered("note", self.ROOT, self.FRESH, "MESSAGE")
                self.sampling.set()
                assert any(t.get("name") == "fixture_probe" for t in request["tools"])
                result = "probe", self.call("probe", "fixture_probe", {"path": "sample.txt"})
            else:
                assert json.loads(outputs["probe"]) == {"sample": "child-inspected-file"}
                assert delivered("note", self.ROOT, self.FRESH, "MESSAGE"), "send_message text missing"
                if delivered("again", self.ROOT, self.FRESH, "NEW_TASK"):
                    result = reply("last")
                else:
                    result = reply("first")
        else:
            assert user, "missing readable V2 task or root user input"
            result = self.parent(request, outputs, delivered, action, command)
        step, item = result
        self.mark("request-" + step)
        return self.prefix + step, item

    def parent(self, request, outputs, delivered, action, command):
        seen = [name for name, sender in [("first", self.FRESH), ("second", self.FULL), ("last", self.FRESH)]
                if delivered(name, sender, self.ROOT, "FINAL_ANSWER")]
        if "all" not in outputs:
            check_mode(request["input"], self.projected)
            group, = [t for t in request["tools"] if t.get("name") == "collaboration"]
            assert {"spawn_agent", "send_message", "followup_task", "wait_agent"} <= {t["name"] for t in group["tools"]}
            assert not outputs and not seen
            return command("all", "spawn_agent", "full", task_name="inherited", fork_turns="all")
        assert json.loads(outputs["all"])["task_name"] == self.FULL
        if "none" not in outputs:
            return command("none", "spawn_agent", "fresh", task_name="independent", fork_turns="none")
        assert json.loads(outputs["none"])["task_name"] == self.FRESH
        if "send" not in outputs:
            return command("send", "send_message", "note", target=self.FRESH)
        assert outputs["send"] == ""
        for index, name in enumerate(self.gates):
            wait_id = "wait-" + name
            if wait_id not in outputs:
                assert len(seen) == index, "mail appeared before the service emitted it"
                return action(wait_id, "wait_agent", timeout_ms=30000)
            assert not json.loads(outputs[wait_id])["timed_out"] and name in seen, f"invisible {name}"
            if name == "first" and "follow" not in outputs:
                return command("follow", "followup_task", "again", target=self.FRESH)
        assert len(seen) == 3 and outputs["follow"] == ""
        if "terminal" not in outputs:
            self.wait_start = time.monotonic()
            return action("terminal", "wait_agent", timeout_ms=60000)
        assert time.monotonic() - self.wait_start < 8, "waiting after all terminal replies should be immediate"
        wait = json.loads(outputs["terminal"])
        assert wait["timed_out"] is False
        status = wait["message"]
        assert re.search(r"\bcompleted:\s*2\b", status, re.I) and re.search(r"\bfailed:\s*0\b", status, re.I)
        assert not any(s in status for s in ("inherited", "independent", *self.tokens.values()))
        self.replies = seen
        return "summary", self.answer("-".join(self.tokens[name] for name in seen))

