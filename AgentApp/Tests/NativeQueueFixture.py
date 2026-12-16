"""Manual app-server queue. Keep the rows in the isolated peer, across restarts."""
import hashlib
import json
import os
import uuid


def message_id(actor, thread, text, nonce):
    data = json.dumps([actor, thread, text, nonce], separators=(",", ":"), ensure_ascii=False)
    return nonce + "/" + hashlib.sha256(data.encode()).hexdigest()


class NativeQueue:
    def __init__(self, root):
        self.root = root
        self.file = root / "peer-queue.json"
        self.rows = json.loads(self.file.read_bytes()) if self.file.exists() else {}
        self.listed = set()
        self.checked = set()

    def request(self, method, params, actor=None):
        assert os.environ.get("GAMESPROUT_CODEX_QUEUE_MODE") == "manual"
        thread = params["threadId"]
        if not actor:
            assert method in ("thread/queue/list","thread/queue/delete")
            sessions = json.loads((self.root / "profile/sessions.json").read_bytes())["sessions"]
            actor = next((s["id"] for s in sessions if s.get("threadId")==thread),None)
        row = self.rows.get(thread)
        if method == "thread/queue/list":
            assert params["limit"] >= 2 and not params.get("cursor")
            self.listed.add(thread)
            if row:
                self.checked.add(row["id"])
            result = dict(data=[row] if row else [], nextCursor=None, manualStart=True)
            if (self.root / "peer-auto-start").exists():
                result["manualStart"] = False
            if row and (self.root / "peer-tamper").exists():
                result["data"] = [dict(row, input=[dict(type="text", text="other message")])]
        elif method == "thread/queue/add":
            assert thread in self.listed and row is None
            self.listed.remove(thread)
            inp, = params["input"]
            assert inp["type"] == "text" and inp["text"].strip()
            client = params["clientUserMessageId"]
            nonce = client.split("/")[0]
            assert uuid.UUID(nonce).int and client == message_id(actor, thread, inp["text"], nonce)
            row = self.rows[thread] = dict(id=uuid.uuid4().hex, clientUserMessageId=client,
                                           input=[inp], responsesapiClientMetadata=None)
            result = dict(queuedSubmission=row)
        else:
            assert row and row["id"] == params["queuedSubmissionId"], (method, thread)
            if method == "thread/queue/start":
                assert row["id"] in self.checked
                turn = params["turn"]
                assert turn["threadId"] == thread and turn["clientUserMessageId"] == row["clientUserMessageId"]
                assert "toolOutput" not in turn and all(i["type"] == "skill" for i in turn["input"])
                assert turn["model"] and turn["cwd"] and turn["approvalPolicy"] and turn["sandboxPolicy"]
                result = dict(turn=dict(id=uuid.uuid4().hex, clientTurnId=row["id"], status="inProgress", items=[]))
                turn["input"] = row["input"] + turn["input"]
            else:
                assert method == "thread/queue/delete"
                result = dict(deleted=True)
            del self.rows[thread]
            self.listed.discard(thread)
        if method != "thread/queue/list":
            self.file.write_text(json.dumps(self.rows), encoding="utf-8")
        with (self.root / "peer-queue.jsonl").open("a", encoding="utf-8") as trace:
            print(json.dumps(dict(method=method, actor=actor, thread=thread, id=row and row["id"])), file=trace)
        return result
