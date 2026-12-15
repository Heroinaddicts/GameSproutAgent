"""Short-lived relay recovery counts. Persist only digests, fixed codes, counts and timestamps."""
from contextlib import suppress
import json
import os
import re
from tempfile import NamedTemporaryFile
import threading
import time


MAX_ENTRIES = 128
MAX_AGE = 30 * 86400
MAX_COUNT = 2147483647
MAX_BYTES = 64 * 1024


def valid_scope(scope):
    return type(scope) is str and re.fullmatch("[0-9a-f]{64}", scope) is not None


class Memory:
    """One per relay. Only publish an update to other threads once the file is replaced."""
    def __init__(self, path, protocols):
        self.protocols = frozenset(protocols)
        self.path = path
        self.lock = threading.Lock()
        self.entries = self._load()

    def valid_key(self, scope, code):
        return valid_scope(scope) and type(code) is str and code in self.protocols

    def _load(self):
        try:
            with self.path.open("rb") as source:
                raw = source.read(MAX_BYTES + 1)
            if len(raw) > MAX_BYTES:
                return {}
            data = json.loads(raw.decode("utf-8"))
        except (OSError, ValueError, RecursionError):
            return {}
        if (not isinstance(data, dict) or data.keys() != {"version", "entries"}
                or type(data["version"]) is not int or data["version"] != 1
                or not isinstance(data["entries"], list) or len(data["entries"]) > MAX_ENTRIES):
            return {}
        entries = {}
        now = int(time.time())
        for row in data["entries"]:
            if not isinstance(row, dict) or row.keys() != {"scope", "code", "failures", "format_passed", "failed_at"}:
                continue
            scope, code = row["scope"], row["code"]
            failures, format_passed, failed_at = row["failures"], row["format_passed"], row["failed_at"]
            if (self.valid_key(scope, code) and type(failures) is int and 1 <= failures <= MAX_COUNT
                    and type(format_passed) is int and 0 <= format_passed <= MAX_COUNT
                    and type(failed_at) is int and now - MAX_AGE < failed_at <= now):
                entries[scope, code] = (failures, format_passed, failed_at)
        return entries

    def _save(self, entries):
        rows = [dict(scope=scope, code=code, failures=f, format_passed=v, failed_at=at)
                for (scope, code), (f, v, at) in entries.items()]
        payload = json.dumps({"version": 1, "entries": rows}, separators=(",", ":")).encode()
        temp = None
        try:
            with NamedTemporaryFile(dir=self.path.parent, delete=False) as output:
                temp = output.name
                output.write(payload)
                output.flush()
                os.fsync(output.fileno())
            os.replace(temp, self.path)
        except OSError:
            if temp:
                with suppress(OSError):
                    os.unlink(temp)
            return False
        self.entries = entries
        return True

    def _recent(self, now):
        return {key: value for key, value in self.entries.items() if now - MAX_AGE < value[2] <= now}

    def snapshot(self, scope):
        if not valid_scope(scope):
            return {}
        with self.lock:
            return {code: (f, v) for (key, code), (f, v, _) in self._recent(int(time.time())).items()
                    if key == scope}

    def reject(self, scope, code):
        if not self.valid_key(scope, code):
            return False
        with self.lock:
            now = int(time.time())
            entries = self._recent(now)
            # Reinsert to break timestamp ties in order of the last failure.
            failures, _, _ = entries.pop((scope, code), (0, 0, 0))
            entries[scope, code] = (min(failures + 1, MAX_COUNT), 0, now)
            if len(entries) > MAX_ENTRIES:
                del entries[min(entries, key=lambda key: entries[key][2])]
            return self._save(entries)

    def confirm_format(self, scope, code, expected_failures):
        """An older in-flight response cannot confirm a more recent failure."""
        if not self.valid_key(scope, code) or type(expected_failures) is not int:
            return False
        with self.lock:
            entries = self._recent(int(time.time()))
            current = entries.get((scope, code))
            if not current or current[0] != expected_failures or current[1] == MAX_COUNT:
                return False
            entries[scope, code] = (current[0], current[1] + 1, current[2])
            return self._save(entries)
