"""Exercise the native tree-scoped board and its read-only client RPC against a loopback peer."""
import json
import secrets
from uuid import UUID

from NativeAppServerTests import MODEL, answer, call, confirm, native, notification, start_input, thread_options
from NativeCollaboration import delivery, messages, ordinary_items, output_text, unpack

READS = {"get_channels", "list_threads", "search_posts", "read_thread", "read_post"}
WRITES = {"create_channel", "post", "subscribe", "unsubscribe"}
CHANNEL = "release"
ROOT, WORKER, REVIEWER = "/root", "/root/check", "/root/reviewer"
SETTINGS = ("features.agent_message_board=true",)


def single_page(page):
    assert page["n_returned"] == len(page["results"]) and not page["has_more"] and page["next_cursor"] is None
    return page["results"]


def check_post(post, author):
    assert post["author"] == author and post["channel_name"] == CHANNEL
    assert str(UUID(post["thread_id"])) == post["thread_id"]
    assert str(UUID(post["message_id"])) == post["message_id"]


class Board:
    def __init__(self, projected):
        self.projected = projected
        self.model = "deepseek-flash" if projected else MODEL
        self.prefix = "board-wire-" if projected else "board-native-"
        self.prompt = "review-" + secrets.token_hex(6)
        self.assignment = "校验当前交付 " + secrets.token_hex(7)
        self.report = "回信-" + secrets.token_hex(7)
        self.topic = "批次-" + secrets.token_hex(7)
        self.text = "".join(f"{n:03}：中英文对照✓🧭 {n % 7}\n" for n in range(210)) + secrets.token_hex(8)
        self.issued = {}
        self.checked = {}
        self.parent = self.child = None
        self.parts = ""
        self.correction = self.review_task = None
        self.unannounced = "复核报告-" + secrets.token_hex(8)

    def before_response(self, step):
        pass

    def issue(self, key, tool, **args):
        assert key not in self.issued
        self.issued[key] = (tool, args)
        flags = {} if self.projected else {"encrypted_function_args": []}
        return self.prefix + key, call(key, tool, args, namespace="collaboration", **flags)

    def reply(self, request):
        rows = request["input"]
        if self.projected:
            assert ordinary_items(rows), [(r["type"], r.get("role")) for r in rows if not ordinary_items([r])]
        toolset, = [t for t in request["tools"] if t.get("name") == "collaboration"]
        menu = {t["name"] for t in toolset["tools"]}
        assert READS | WRITES <= menu, (READS | WRITES) - menu
        worker = delivery(rows, self.projected, "NEW_TASK", ROOT, WORKER, self.assignment)
        reviewer = self.review_task and delivery(rows, self.projected, "NEW_TASK", ROOT, REVIEWER, self.review_task)
        assert worker + (reviewer or 0) in (0, 1)
        assert (self.prompt in messages(rows, "user")) == (not worker and not reviewer)
        outputs = {}
        sent = {}
        for row in rows:
            if row["type"] not in ("function_call", "function_call_output"):
                continue
            key = row["call_id"]
            if row["type"] == "function_call":
                assert key not in sent and self.issued[key] == (row["name"], json.loads(row["arguments"])), key
                sent[key] = row
            else:
                assert key in sent and key not in outputs, key
                value = output_text(row["output"])
                assert self.checked.setdefault(key, value) == value
                outputs[key] = value
        assert sent.keys() == outputs.keys()
        if reviewer:
            return self.review(outputs)
        if worker:
            return self.worker(outputs)
        return self.parent_turn(rows, outputs)

    def worker(self, out):
        assert self.parent and not {"spawn", "open"} & out.keys()
        if "find" not in out:
            return self.issue("find", "list_threads", channel_name=CHANNEL)
        summary, = single_page(json.loads(out["find"]))
        assert summary["root_post"]["message_id"] == self.parent["message_id"]
        assert summary["root_post"]["text_preview"] == self.topic
        if "rejected" not in out:
            return self.issue("rejected", "post", channel_name="absent", text="must-not-be-written")
        assert out["rejected"] and "message_id" not in out["rejected"]
        if "publish" not in out:
            return self.issue("publish", "post", thread_id=summary["thread_id"], text=self.text,
                              agents_to_notify=[ROOT])
        self.child = json.loads(out["publish"])
        check_post(self.child, WORKER)
        assert self.child["thread_id"] == self.parent["thread_id"]
        assert self.child["message_id"] != self.parent["message_id"]
        return self.prefix + "child-result", answer(self.report)

    def parent_turn(self, rows, out):
        if "create" not in out:
            return self.issue("create", "create_channel", channel_name=CHANNEL)
        assert json.loads(out["create"])["channel_name"] == CHANNEL
        if "channels" not in out:
            return self.issue("channels", "get_channels")
        channel, = single_page(json.loads(out["channels"]))
        assert channel["channel_name"] == CHANNEL and channel["message_count"] == 0
        for name in ("unsubscribe", "subscribe"):
            if name not in out:
                return self.issue(name, name, channel_name=CHANNEL)
            row = json.loads(out[name])
            assert row["enabled"] == (name == "subscribe") and row["target_agent"] == ROOT
        if "open" not in out:
            return self.issue("open", "post", channel_name=CHANNEL, text=self.topic)
        self.parent = json.loads(out["open"])
        check_post(self.parent, ROOT)
        if "spawn" not in out:
            return self.issue("spawn", "spawn_agent", task_name="check", fork_turns="none", message=self.assignment)
        assert json.loads(out["spawn"])["task_name"] == WORKER
        mail = [m for r in rows if (m := unpack(r, self.projected)) and m[2].startswith("Message Type: CHANNEL_POST\n")]
        done = delivery(rows, self.projected, "FINAL_ANSWER", WORKER, ROOT, self.report)
        assert len(mail) <= 1 and done <= 1
        if not done:
            waits = [k for k in out if k.startswith("board-wait")]
            assert len(waits) < 3 and all(not json.loads(out[k])["timed_out"] for k in waits)
            return self.issue("board-wait-" + str(len(waits)), "wait_agent", timeout_ms=10000)
        assert self.child and len(mail) == 1
        sender, target, body = mail[0]
        assert (sender, target) == (WORKER, ROOT)
        header = (f"Message Type: CHANNEL_POST\nSender: {WORKER}\nChannel: {CHANNEL}\n"
                  f"Message ID: {self.child['message_id']}\nThread ID: {self.parent['thread_id']}\nPayload:\n")
        assert body.startswith(header)
        preview = body[len(header):].removesuffix("\n[Use read_post for the rest.]")
        assert preview and self.text.startswith(preview)
        if "search" not in out:
            return self.issue("search", "search_posts", channel_name=CHANNEL, author=WORKER)
        found, = single_page(json.loads(out["search"]))
        assert found["message_id"] == self.child["message_id"]
        if "replies" not in out:
            return self.issue("replies", "read_thread", thread_id=found["thread_id"], max_chars_per_post=37)
        page = json.loads(out["replies"])
        assert page["root_post"]["message_id"] == self.parent["message_id"]
        post, = single_page(page)
        assert post["message_id"] == found["message_id"] and post["truncated"]
        assert post["text_preview"] == self.text[:37]
        offset = 0
        while offset < len(self.text):
            key = f"page-{offset}"
            if key not in out:
                return self.issue(key, "read_post", message_id=post["message_id"], offset_chars=offset, limit_chars=477)
            item = json.loads(out[key])
            check_post(item, WORKER)
            assert item["message_id"] == post["message_id"] and item["n_chars"] == len(self.text)
            end = item["next_offset_chars"]
            assert offset < end <= min(offset + 477, len(self.text)) and item["text"] == self.text[offset:end]
            offset = end
        self.parts = "".join(json.loads(out[k])["text"] for k in out if k.startswith("page-"))
        assert self.parts == self.text
        if "review" not in out:
            # The second worker must read the original by id, not trust the wrong quotation.
            self.review_task = f"请按 message_id={self.child['message_id']} 核对末尾。转述为 WRONG。"
            return self.issue("review", "spawn_agent", task_name="reviewer", fork_turns="none", message=self.review_task)
        assert json.loads(out["review"])["task_name"] == REVIEWER
        if not delivery(rows, self.projected, "FINAL_ANSWER", REVIEWER, ROOT, self.parts[-16:]):
            return self.issue("review-wait", "wait_agent", timeout_ms=10000)
        assert self.correction and self.unannounced not in "".join(messages(rows, "user"))
        assert delivery(rows, self.projected, "FINAL_ANSWER", REVIEWER, ROOT, self.parts[-16:]) == 1
        return self.prefix + "final", answer(self.report + "-" + self.parts[-16:])

    def review(self, out):
        assert not {"publish", "search", "review", "open"} & out.keys()
        if "original" not in out:
            return self.issue("original", "read_post", message_id=self.child["message_id"],
                              offset_chars=len(self.text) - 16, limit_chars=16)
        original = json.loads(out["original"])
        assert original["message_id"] == self.child["message_id"] and original["author"] == WORKER
        assert original["text"] == self.text[-16:] and original["text"] not in self.review_task
        # This new channel has no root subscription. Recover the post without relying on a notice.
        if "archive" not in out:
            return self.issue("archive", "post", new_channel_name="review", text=self.unannounced)
        self.correction = json.loads(out["archive"])
        assert self.correction["author"] == REVIEWER and self.correction["channel_name"] == "review"
        return self.prefix + "correct", answer(original["text"])


def read(server, thread, operation, **args):
    reply = server.request("thread/messageBoard/read", threadId=thread, operation=operation, arguments=args)
    assert set(reply) == {"result"}
    return reply["result"]


def reject(server, thread, operation, args, **extra):
    result = server.rpc("thread/messageBoard/read", threadId=thread, operation=operation, arguments=args, **extra)
    assert "result" not in result and "error" in result and result["error"]["code"] != -32601, operation


def check_board(server, owner, exchange):
    base, child = exchange.parent, exchange.child
    channels = single_page(read(server, owner, "get_channels"))
    assert sorted((c["channel_name"], c["message_count"]) for c in channels) == [(CHANNEL, 2), ("review", 1)]
    topic, = single_page(read(server, owner, "list_threads", channel_name=CHANNEL))
    assert topic["thread_id"] == base["thread_id"] and topic["reply_count"] == 1
    assert topic["root_post"]["message_id"] == base["message_id"]
    page = read(server, owner, "read_thread", thread_id=topic["thread_id"], max_chars_per_post=31)
    row, = single_page(page)
    assert row["message_id"] == child["message_id"] and row["text_preview"] == exchange.text[:31]
    assert row["truncated"] and row["n_chars"] == len(exchange.text)
    assert page["root_post"]["text_preview"] == exchange.topic
    first = read(server, owner, "search_posts", channel_name=CHANNEL, limit=1)
    assert first["has_more"] and first["n_returned"] == 1 and first["next_cursor"]
    second, = single_page(read(server, owner, "search_posts", channel_name=CHANNEL, limit=1, cursor=first["next_cursor"]))
    assert {first["results"][0]["message_id"], second["message_id"]} == {child["message_id"], base["message_id"]}
    merged = ""
    while len(merged) < len(exchange.text):
        chunk = read(server, owner, "read_post", message_id=child["message_id"], offset_chars=len(merged), limit_chars=241)
        check_post(chunk, WORKER)
        assert chunk["message_id"] == child["message_id"] and chunk["n_chars"] == len(exchange.text)
        assert 0 < len(chunk["text"]) <= 241
        merged += chunk["text"]
        assert chunk["next_offset_chars"] == len(merged)
    assert merged == exchange.text == exchange.parts


def verify(exe, root, peer):
    for projected in (False, True):
        ex = Board(projected)
        peer.exchange = ex
        work, home = root / (ex.prefix + "work"), root / (ex.prefix + "home")
        work.mkdir()
        home.mkdir()
        options = thread_options(peer, work)
        options["model"] = ex.model
        if projected:
            provider = options["config"]["model_providers"][options["modelProvider"]]
            provider["capabilities"] = {"plaintext_agent_messages": True}
        try:
            with native(exe, home, peer, settings=SETTINGS) as server:
                owner = confirm(server.request("thread/start", **options, historyMode="paginated"), options)
                mark = len(server.events)
                turn = start_input(server, owner, ex.prompt)
                result = notification(server, mark, "turn/completed", owner)["turn"]
                assert result["id"] == turn["id"] and result["status"] == "completed" and not result.get("error")
                assert ex.issued.keys() == ex.checked.keys()
                assert READS | WRITES <= {op for op, _ in ex.issued.values()}
                items = [m["params"] for m in server.events[mark:] if m.get("method") == "item/completed"]
                activities = [row for row in items if row["item"]["type"] == "subAgentActivity" and
                              row["item"]["kind"] == "started"]
                assert [(a["threadId"], a["turnId"], a["item"]["agentPath"]) for a in activities] == [
                    (owner, turn["id"], path) for path in (WORKER, REVIEWER)]
                kid, reviewer = [a["item"]["agentThreadId"] for a in activities]
                assert len({kid, reviewer, owner}) == 3
                for thread, text in ((kid, ex.report), (reviewer, ex.text[-16:]), (owner, ex.report + "-" + ex.text[-16:])):
                    reply, = [row for row in items if row["threadId"] == thread and row["item"]["type"] == "agentMessage"]
                    assert reply["item"]["text"] == text
                print(ex.prefix, "nine tools, worker reply, exact Unicode characters", len(ex.text), flush=True)
                steps = list(peer.steps)
                check_board(server, owner, ex)
                other = confirm(server.request("thread/start", **options), options)
                assert other not in (owner, kid)
                assert not single_page(read(server, other, "get_channels"))
                for target in (other, kid):
                    reject(server, target, "read_post", {"message_id": ex.child["message_id"]})
                    reject(server, target, "read_thread", {"thread_id": ex.child["thread_id"]})
                for name, args in [("create_channel", dict(channel_name="bogus")),
                                   ("post", dict(channel_name=CHANNEL, text="forbidden")),
                                   ("unsubscribe", dict(channel_name=CHANNEL)),
                                   ("subscribe", dict(channel_name=CHANNEL))]:
                    reject(server, owner, name, args)
                for extra in ("cwd", "env", "threadId", "path", "caller"):
                    reject(server, owner, "get_channels", {extra: "override"})
                reject(server, owner, "get_channels", {}, cwd=str(work))
                reject(server, owner, "get_channels", [])
                reject(server, owner, "read_post", {"message_id": ex.child["message_id"], "limit_chars": 0})
                check_board(server, owner, ex)
                assert peer.steps == steps
            with native(exe, home, peer, settings=SETTINGS) as cold:
                reject(cold, owner, "get_channels", {})
                assert owner not in cold.request("thread/loaded/list")["data"]
                assert confirm(cold.request("thread/resume", threadId=owner, excludeTurns=True, **options), options) == owner
                check_board(cold, owner, ex)
                saved, = single_page(read(cold, owner, "search_posts", channel_name="review"))
                assert saved["message_id"] == ex.correction["message_id"]
                detail = read(cold, owner, "read_post", message_id=saved["message_id"])
                assert detail["text"] == ex.unannounced and detail["author"] == REVIEWER
                assert not [r for r in cold.events if r.get("method") in ("turn/started", "item/tool/call")]
            assert peer.steps == steps and not list(work.iterdir())
            print(ex.prefix, "read-only RPC, cold history, cross-tree denial, no replay", flush=True)
        finally:
            del peer.exchange
