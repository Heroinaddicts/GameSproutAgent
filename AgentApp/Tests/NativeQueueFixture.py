"""Manual app-server queue. Keep the rows in the isolated peer, across restarts."""
import hashlib
import json
import os
import uuid


def message_id(actor, thread, text, nonce):
    data = json.dumps([actor, thread, text, nonce], separators=(",", ":"), ensure_ascii=False)
    return nonce + "/" + hashlib.sha256(data.encode()).hexdigest()


class UnavailableQueue(Exception):
    def __init__(self, code, message, actor):
        self.error = dict(code=code, message=message)
        self.actor = actor
        super().__init__(message)


class NativeQueue:
    def __init__(self, root, loaded, ephemeral=()):
        self.root = root
        self.loaded = loaded
        self.ephemeral = ephemeral
        self.file = root / "peer-queue.json"
        self.rows = json.loads(self.file.read_bytes()) if self.file.exists() else {}
        self.listed = set()
        self.checked = set()

    def request(self, method, params, actor=None):
        assert os.environ.get("GAMESPROUT_CODEX_QUEUE_MODE") == "manual"
        thread = params["threadId"]
        assert thread and not any(c in thread for c in "/\\:")
        if not actor:
            assert method in ("thread/queue/list","thread/queue/delete")
            sessions = json.loads((self.root / "profile/sessions.json").read_bytes())["sessions"]
            actor = next((s["id"] for s in sessions if s.get("threadId")==thread),None)
        # require_thread consults live threads first, then the native store.
        # A host session or a leftover queue row alone cannot prove either.
        snapshot = self.root / (thread + ".json")
        if thread in self.ephemeral:
            raise UnavailableQueue(-32600, f"ephemeral thread does not support queued submissions: {thread}", actor)
        if thread not in self.loaded:
            if not snapshot.is_file():
                raise UnavailableQueue(-32603, "failed to read thread: invalid thread-store request: "
                                       f"no rollout found for thread id {thread}", actor)
            if method == "thread/queue/start":
                raise UnavailableQueue(-32600, "resume the thread before starting a queued message", actor)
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
            # Manual add persists the header even before the first turn.
            if not snapshot.exists():
                snapshot.write_text("[]", encoding="utf-8")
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
