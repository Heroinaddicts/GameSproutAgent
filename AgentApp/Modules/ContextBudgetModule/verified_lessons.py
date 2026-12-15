"""Bounded storage for receipt-verified transitions. No error vocabulary or raw tool data."""
from contextlib import suppress
import json
import os
import re
import stat
from tempfile import NamedTemporaryFile
import threading
import time


MAX_ENTRIES = 128
MAX_BYTES = 96 * 1024
MAX_AGE = 30 * 86400
FIELDS = {"scope", "tool", "fingerprint", "pattern", "proof", "recipe", "verified_at", "turn", "first"}


def digests(*values):
    return all(type(value) is str and re.fullmatch("[a-f0-9]{64}", value) for value in values)


def _object(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("duplicate key")
    return result


def freeze(recipe):
    """Copy before validation so a caller cannot change a validated row."""
    if type(recipe) is not list or not 1 <= len(recipe) <= 8:
        return None
    rows = tuple(tuple(row) if type(row) is list and len(row) == 4 else () for row in recipe[:9])
    if 1 <= len(rows) <= 8 and all(len(row) == 4 and all(
            type(n) is int and 0 <= n <= 65535 for n in row) for row in rows):
        return rows
    return None


def eligible(row, now):
    at = row["verified_at"]
    if type(at) is not int or not now - MAX_AGE < at <= now:
        return False
    first = row["first"]
    if first is None:
        return True  # One observation, never a recommendation.
    return (type(first) is list and len(first) == 3 and digests(first[0], first[1])
            and first[0] != row["turn"] and first[1] != row["proof"] and type(first[2]) is int
            and now - MAX_AGE < first[2] <= at)


class Store:
    """Share one instance between relay threads. Keep insertion order to break timestamp ties."""
    def __init__(self, path):
        self.path = path
        self.lock = threading.Lock()
        self.entries = self._load()

    def _load(self):
        try:
            info = self.path.lstat()
            if (not stat.S_ISREG(info.st_mode) or info.st_size > MAX_BYTES
                    or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
                return {}
            with self.path.open("rb") as stream:
                raw = stream.read(MAX_BYTES + 1)
            if len(raw) > MAX_BYTES:
                return {}
            data = json.loads(raw.decode("utf-8"), object_pairs_hook=_object)
        except (OSError, ValueError, RecursionError):
            return {}
        if (not isinstance(data, dict) or data.keys() != {"version", "entries"}
                or type(data["version"]) is not int or data["version"] != 2
                or not isinstance(data["entries"], list) or len(data["entries"]) > MAX_ENTRIES):
            return {}
        now = int(time.time())
        entries = {}
        for row in data["entries"]:
            if not isinstance(row, dict) or row.keys() != FIELDS:
                continue
            key = row["scope"], row["tool"], row["pattern"]
            recipe = freeze(row["recipe"])
            if (recipe and eligible(row, now)
                    and digests(*key, row["fingerprint"], row["proof"], row["turn"])):
                if key in entries:
                    return {}  # Conflicting proofs for one trigger cannot be resolved here.
                entries[key] = dict(row, recipe=recipe)
        return dict(sorted(entries.items(), key=lambda item: item[1]["verified_at"]))

    def _save(self, entries, inserted=None):
        while True:
            payload = json.dumps({"version": 2, "entries": list(entries.values())}, separators=(",", ":")).encode()
            if len(entries) <= MAX_ENTRIES and len(payload) <= MAX_BYTES:
                break
            oldest = min(entries, key=lambda k: entries[k]["verified_at"])
            if oldest == inserted:
                return False
            del entries[oldest]
        temp = None
        try:
            with NamedTemporaryFile(dir=self.path.parent, delete=False) as stream:
                temp = stream.name
                stream.write(payload)
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(temp, self.path)
        except OSError:
            if temp:
                with suppress(OSError):
                    os.unlink(temp)
            return False
        self.entries = entries
        return True

    def _recent(self, now):
        return {key: row for key, row in self.entries.items() if eligible(row, now)}

    def put(self, scope, tool, fingerprint, pattern, proof, recipe, turn, *, verified_at=None):
        """Two independent receipts in distinct native turns are needed for reusable advice."""
        frozen = freeze(recipe)
        if not frozen or not digests(scope, tool, fingerprint, pattern, proof, turn):
            return False
        key = scope, tool, pattern
        with self.lock:
            now = int(time.time())
            at = now if verified_at is None else verified_at
            if type(at) is not int or not now - MAX_AGE < at <= now:
                return False
            entries = self._recent(now)
            previous = entries.pop(key, None)
            first = None
            if previous:
                witness = previous["first"]
                if (previous["proof"] == proof or previous["turn"] == turn or previous["verified_at"] > at
                        or witness and (witness[0] == turn or witness[1] == proof)):
                    return False
                if previous["recipe"] == frozen and previous["fingerprint"] == fingerprint:
                    if witness:
                        return False  # Replays and later matches cannot refresh the first proof.
                    first = [previous["turn"],previous["proof"],previous["verified_at"]]
            entries[key] = dict(scope=scope, tool=tool, fingerprint=fingerprint, pattern=pattern,
                                proof=proof, recipe=frozen, verified_at=at, turn=turn, first=first)
            if not self._save(entries,key):
                return False
            return "verified" if first else "candidate"

    def lookup(self, scope, tool, *, exclude_turn=None):
        if not digests(scope, tool):
            return []
        with self.lock:
            entries = self._recent(int(time.time()))
            return [dict(fingerprint=row["fingerprint"], pattern=pattern, recipe=list(map(list, row["recipe"])),
                         verified=row["first"] is not None)
                    for (owner, name, pattern), row in reversed(entries.items()) if (owner, name) == (scope, tool)
                    and row["turn"] != exclude_turn and (not row["first"] or row["first"][0] != exclude_turn)]

    def forget(self, scope, tool, pattern):
        if not digests(scope, tool, pattern):
            return False
        with self.lock:
            entries = self._recent(int(time.time()))
            if entries.pop((scope, tool, pattern), None) is None:
                return False
            return self._save(entries)
