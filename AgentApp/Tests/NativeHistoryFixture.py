"""App-server v2 history responses, separate from the live notification channel."""
import hashlib
import json

PAGES = ("thread/turns/list", "thread/items/list")


class UnavailableHistory(Exception):
    """A native RPC error, distinct from a known thread with zero turns."""
    def __init__(self, method, thread, *, loaded=False):
        code = -32600
        if method == "thread/items/list":
            # The default local store has no item index for an unknown thread.
            code, message = -32601, "thread/items/list is not supported yet"
        elif method in ("thread/turns/list", "thread/read"):
            message = (f"thread {thread} is not materialized yet; thread/turns/list is unavailable "
                       "before first user message" if loaded and method == "thread/turns/list" else f"thread not loaded: {thread}")
        else:
            assert method == "thread/resume"
            message = f"no rollout found for thread id {thread}"
        self.error = {"code": code, "message": message}
        super().__init__(message)


class NativeHistory:
    def __init__(self, root):
        self.root = root
        self.turns = {}
        self.cursors = {}
        self.unmaterialized = set()

    def resume(self, params, thread):
        assert params.get("excludeTurns") is True, params.keys()
        assert thread["id"] == params["threadId"]
        self.unmaterialized.discard(thread["id"])
        self.turns[thread["id"]] = thread["turns"]
        thread["turns"] = []

    def page(self, method, params, *, turn_limit=50):
        assert method in PAGES
        thread, turn = params["threadId"], params.get("turnId")
        if thread not in self.turns:
            raise UnavailableHistory(method, thread, loaded=thread in self.unmaterialized)
        turns = self.turns[thread]
        headers = method == PAGES[0]
        if headers:
            assert params["sortDirection"] == "desc" and params["itemsView"] == "notLoaded"
            data = [dict(row, items=[], itemsView="notLoaded") for row in reversed(turns)]
        else:
            assert params["sortDirection"] == "asc"
            assert not turn or any(t["id"] == turn for t in turns), turn
            # A single turn may appear at both edges of overlapping header pages.
            requested = turns if not turn else [next(t for t in turns if t["id"] == turn)]
            data = [dict(turnId=t["id"], item=item, startedAtMs=1700000000000+i*10,
                         completedAtMs=1700000000001+i*10)
                    for t in requested
                    for i, item in enumerate(t.get("items", []))]
        key = (method, thread, turn)
        cursor = params.get("cursor")
        offset = self.cursors[key, cursor] if cursor is not None else 0
        limit = min(params["limit"], turn_limit if headers else 2)
        assert limit > 0
        end = offset + limit
        next_cursor = None
        if end < len(data):
            next_cursor = hashlib.sha256(json.dumps([*key, end]).encode()).hexdigest()
            self.cursors[key, next_cursor] = end
        with (self.root / "page-requests.jsonl").open("a", encoding="utf-8") as log:
            print(json.dumps(dict(method=method, thread=thread, turn=turn, offset=offset)), file=log)
        result = dict(data=data[offset:end], nextCursor=next_cursor, backwardsCursor=None)
        # The adapter restores a display page in chronological order. A pending
        # dispatch with earlier pages additionally audits the whole thread.
        finished = not turns or (not headers and not next_cursor and
                                 (not turn or (turn == turns[-1]["id"] and len(turns) <= turn_limit)))
        return result, finished


def external_item(envelope, key):
    return dict(type="functionCallOutput", id=key, name=envelope["name"], namespace=None,
                output=envelope["output"])
