"""Relay-local accounting. Never include prompts, paths, keys or provider response bodies."""
from collections import defaultdict
from contextlib import closing, contextmanager
from datetime import datetime, timedelta, timezone
import hashlib
import json
import os
import secrets
import tempfile
import threading
import time
from urllib.parse import quote

try:
    import sqlite3
except ImportError:
    sqlite3 = None

LOCAL = timezone(timedelta(hours=8))
# https://api-docs.deepseek.com/zh-cn/quick_start/pricing/ (2026-12-14)
# Integer nano-CNY per cached input, uncached input and output token, off peak.
RATES = {"deepseek-flash": (20, 1000, 4000), "deepseek-v4-flash": (20, 1000, 4000),
         "deepseek-v4-pro": (150, 4500, 13500)}
HOLIDAYS = {f"2026-{month:02}-{day:02}" for month, lo, hi in (
    (1, 1, 3), (2, 15, 23), (4, 4, 6), (5, 1, 5), (6, 19, 21), (9, 25, 27), (10, 1, 7))
    for day in range(lo, hi + 1)}
FEN = 10_000_000


def day(at):
    return datetime.fromtimestamp(at, LOCAL).date().isoformat()


def price(model, at, inputs, cached, outputs):
    if (model not in RATES or not all(type(n) is int and n >= 0 for n in (inputs, cached, outputs))
            or cached > inputs):
        return None
    local = datetime.fromtimestamp(at, LOCAL)
    peak = local.weekday() < 5 and day(at) not in HOLIDAYS and (9 <= local.hour < 12 or 14 <= local.hour < 18)
    hit, miss, generated = RATES[model]
    return (hit * cached + miss * (inputs - cached) + generated * outputs) * (2 if peak else 1)


def binding(context):
    """Resolve only host bindings. The model, turn ID and requesting worker are not billing scopes."""
    ticket = context.get("billing_ticket")
    if ticket is not None:
        if type(ticket) is not int or ticket <= 0:
            raise BudgetRejected("工单费用绑定无效，未发送推理请求。")
        return f"ticket:{ticket}", ticket
    work = context.get("session_work")
    if work is not None:
        # SessionWork's id names a stable slot. The host advances its number
        # on new work, but preserves it across resumptions and corrections.
        if (not isinstance(work, dict) or not isinstance(work.get("id"), str) or not work["id"]
                or type(work.get("number")) is not int or work["number"] <= 0):
            raise BudgetRejected("直接开发任务费用绑定无效，未发送推理请求。")
        return f"work:{work['id']}:{work['number']}", None
    task = context.get("task_id")
    # A task belongs to its original admission. Never derive one from the
    # text, the visible page of history or a later provider turn.
    if task is not None and (not isinstance(task, str) or not task.strip() or task != task.strip()):
        raise BudgetRejected("任务费用绑定无效，未发送推理请求。")
    return task, None


def identity(context):
    task, ticket = binding(context)
    # The caller supplies the owning session's frozen facts, including for
    # reviews, transient workers, compactions and corrections of this task.
    scope = [context.get("project_id"), context.get("session_id"), context.get("agent_id"),
             ("ticket", ticket) if ticket else ("task", task)]
    return hashlib.sha256(json.dumps(scope, ensure_ascii=True).encode()).hexdigest()


def policy(fields):
    limits = tuple(fields.get(k, default) for k, default in
                   (("task_budget_fen", 0), ("daily_budget_fen", 0), ("retry_limit", -1)))
    if not all(type(n) is int and low <= n <= 2147483647 for n, low in zip(limits, (0, 0, -1))):
        raise BudgetRejected("模型费用或自动重试限制无效")
    return limits


class BudgetRejected(ValueError):
    def __init__(self, message, totals=None):
        super().__init__(message)
        self.totals = totals


class Ledger:
    """The JSONL journal contains one final record per upstream attempt.

    A SQLite sidecar holds unresolved attempts and hashed one-use grants. BEGIN IMMEDIATE
    serializes admission and settlement across threads and overlapping relays.
    Never keep that transaction open while contacting the provider.
    """
    _HOLDS_VERSION = 2

    def __init__(self, path):
        self.path = path
        self.holds = path.with_name(path.name + ".holds.sqlite3")
        self.lock = threading.Lock()
        self.active = set()
        self.opened = False
        self._reset()

    def _reset(self):
        self.tasks = defaultdict(lambda: defaultdict(int))
        self.daily = defaultdict(int)
        self.offset = 0
        self.stamp = None

    def _publish_empty_database(self):
        """Only a complete, closed database may become visible to competing relays."""
        # Check the journal first, then recheck for a concurrent publisher.
        # An empty journal is the durable witness of a first, unsettled hold.
        if os.path.lexists(self.path):
            if not self.holds.exists():
                raise ValueError("预算流水对应的预留库缺失")
            return
        fd, temp = tempfile.mkstemp(dir=self.holds.parent, prefix=self.holds.name + ".", suffix=".tmp")
        try:
            os.close(fd)
            with closing(sqlite3.connect(temp)) as db:
                db.execute("PRAGMA synchronous=FULL")
                db.execute("BEGIN IMMEDIATE")
                db.execute("""CREATE TABLE holds (
                    attempt TEXT PRIMARY KEY, task TEXT NOT NULL, at INTEGER NOT NULL,
                    retry INTEGER NOT NULL CHECK(retry IN (0,1)), amount INTEGER NOT NULL CHECK(amount>=0),
                    model TEXT NOT NULL)""")
                db.execute("CREATE TABLE journal (id INTEGER PRIMARY KEY CHECK(id=1), size INTEGER NOT NULL CHECK(size>=0))")
                db.execute("INSERT INTO journal VALUES (1,0)")
                db.execute(f"PRAGMA user_version={self._HOLDS_VERSION}")
                db.commit()
            try:
                # Windows rename refuses an existing target. POSIX rename
                # would replace it, so publish with a no-clobber hard link.
                if os.name == "nt":
                    os.rename(temp, self.holds)
                else:
                    os.link(temp, self.holds)
            except FileExistsError:
                pass  # The winning database is validated below like any other.
        finally:
            try:
                os.unlink(temp)
            except FileNotFoundError:
                pass

    # Mark installation in the database header, independently of the table.
    # Once installed, a missing or malformed index must never re-enable a turn.
    # Issuance consumes the unique turn slot. Redemption additionally needs a
    # live relay binding. The proposal digest blocks a headerless replay even
    # across restarts, without blocking later input after a real tool receipt.
    _CORRECTION_SCHEMA = """CREATE TABLE consumed_corrections (
        turn BLOB PRIMARY KEY CHECK(typeof(turn)='blob' AND length(turn)=32),
        billing BLOB NOT NULL CHECK(typeof(billing)='blob' AND length(billing)=32),
        receipt BLOB NOT NULL UNIQUE CHECK(typeof(receipt)='blob' AND length(receipt)=32),
        proposal BLOB NOT NULL CHECK(typeof(proposal)='blob' AND length(proposal)=32),
        redeemed INTEGER NOT NULL CHECK(redeemed IN (0,1))) WITHOUT ROWID"""
    _INDEX_ID = 0x47534332  # GSC2

    def _correction_index(self, db):
        marker = db.execute("PRAGMA application_id").fetchone()[0]
        if marker == 0:
            # Only an unpublished initial transaction can have a zero marker.
            # Persist a zero-byte journal before the first commit, without a
            # synthetic provider charge. A crash before commit may leave it.
            with self.path.open("ab") as journal:
                if journal.tell():
                    raise ValueError("初始化时发现未绑定的预算流水")
                os.fsync(journal.fileno())
            if os.name != "nt":
                directory = os.open(self.path.parent, os.O_RDONLY | os.O_DIRECTORY)
                try:
                    os.fsync(directory)
                finally:
                    os.close(directory)
            db.execute("SELECT attempt,task,at,retry,amount,model FROM holds LIMIT 0")
            db.execute(self._CORRECTION_SCHEMA)
            db.execute(f"PRAGMA application_id={self._INDEX_ID}")
        elif marker != self._INDEX_ID:
            raise ValueError("预算预留库标记无效")
        row = db.execute("SELECT sql FROM sqlite_master WHERE type='table' AND name='consumed_corrections'").fetchone()
        if not row or row[0] != self._CORRECTION_SCHEMA:
            raise ValueError("纠正资格索引无效")
        # One durable resumption per source turn. This is a claim linked to
        # the original hold, not a second charge or a second journal.
        db.execute("""CREATE TABLE IF NOT EXISTS output_recoveries (
            source BLOB PRIMARY KEY, target BLOB NOT NULL, proposal BLOB NOT NULL,
            attempt TEXT NOT NULL UNIQUE, completed INTEGER NOT NULL CHECK(completed IN (0,1))) WITHOUT ROWID""")
        # Decisions are not usage rows. A request can be charged even though
        # the proposal was withheld. Never store arguments or raw call IDs.
        db.execute("""CREATE TABLE IF NOT EXISTS tool_rejections (
            request_id TEXT UNIQUE NOT NULL, scope BLOB NOT NULL, turn_id TEXT NOT NULL,
            stage TEXT NOT NULL, reason TEXT NOT NULL, tool_counts TEXT NOT NULL,
            call_count INTEGER NOT NULL, executed INTEGER NOT NULL CHECK(executed=0),
            correction TEXT NOT NULL, blocked TEXT NOT NULL)""")
        db.execute("CREATE INDEX IF NOT EXISTS rejection_turn ON tool_rejections(scope,turn_id)")

    @contextmanager
    def _transaction(self, *, starting=None, finishing=None):
        """Refresh only the new journal tail under the same lock as the holds."""
        with self.lock:
            if finishing is not None:
                self.active.discard(finishing)
            if sqlite3 is None:
                raise BudgetRejected("当前 Python 缺少 sqlite3，无法持久化预算预留，已停止追加请求。")
            reconciled = False
            try:
                if not self.opened and not self.holds.exists():
                    self._publish_empty_database()
                # Never let connect() create or initialize the live file.
                # Path.as_uri() discards the Win32 extended-length prefix.
                # Keep the native spelling, escaping '?' and separators so
                # sqlite sees one local filename, never URI options or a host.
                uri = "file:" + quote(os.fspath(self.holds.absolute()), safe="/:") + "?mode=rw"
                with closing(sqlite3.connect(uri, timeout=5, uri=True)) as db:
                    db.row_factory = sqlite3.Row
                    db.execute("PRAGMA synchronous=FULL")
                    db.execute("BEGIN IMMEDIATE")
                    # Check before initializing any index or touching the journal.
                    version = db.execute("PRAGMA user_version").fetchone()[0]
                    if version != self._HOLDS_VERSION:
                        # SQLite reports version zero even for a zero-byte file.
                        if not self.holds.stat().st_size:
                            raise ValueError("预算预留库无效")
                        self._reset()
                        raise BudgetRejected(
                            f"预算预留库版本不匹配（实际版本 {version}，要求版本 {self._HOLDS_VERSION}）。"
                            "已停止追加请求，未核实的费用仍占用额度。"
                            "请退出 AgentApp 后，将预算流水和预留库成对归档，再初始化新账本。")
                    if db.execute("PRAGMA quick_check(1)").fetchone()[0] != "ok":
                        raise ValueError("预算预留库无效")
                    self.opened = True
                    self._correction_index(db)
                    self._refresh(db)
                    reconciled = bool(db.total_changes)
                    yield db
                    db.commit()
                    if starting is not None:
                        self.active.add(starting)
            except BudgetRejected:
                # A rejected admission also rolls back any reconciliation
                # of the uncheckpointed tail. Re-read it on the next attempt.
                if reconciled:
                    self._reset()
                raise
            except (sqlite3.Error, OSError, ValueError, LookupError, TypeError, OverflowError) as exc:
                self._reset()
                raise BudgetRejected("预算日志无法核对或持久化，未核实的费用仍占用额度，已停止追加请求。") from exc

    def _refresh(self, db):
        checkpoint = db.execute("SELECT size FROM journal WHERE id=1").fetchone()["size"]
        minimum = max(self.offset, checkpoint)
        with self.path.open("rb") as journal:
            info = os.fstat(journal.fileno())
            size = info.st_size
            if size < minimum:
                raise ValueError("预算日志不完整")
            stamp = (info.st_ino,info.st_mtime_ns)
            if self.stamp and (self.stamp[0] != stamp[0] or size == self.offset and self.stamp != stamp):
                self._reset()
            if size > checkpoint:
                # The process may have exited between write() and fsync().
                # Never drop a hold on the strength of unsynced bytes.
                with self.path.open("ab") as recovered:
                    os.fsync(recovered.fileno())
            journal.seek(self.offset)
            for line in journal:
                if not line.endswith(b"\n"):
                    raise ValueError("预算日志末行不完整")
                row = json.loads(line)
                self._add(row)
                # A crash after the append but before the SQLite commit
                # leaves both records. The completed attempt takes precedence.
                if journal.tell() > checkpoint and "attempt_id" in row:
                    deleted = db.execute("""DELETE FROM holds WHERE attempt=? AND task=? AND at=?
                                            AND retry=? AND model=?""",
                                         (row["attempt_id"],row["task"],row["time_unix"],row["retry"],row["model"]))
                    if deleted.rowcount != 1:
                        raise ValueError("费用回执与预留不一致")
                    self._settle_recovery(db,row)
            self.offset = journal.tell()
            self.stamp = stamp
        if self.offset != checkpoint:
            self._checkpoint(db)

    def _checkpoint(self, db):
        db.execute("UPDATE journal SET size=? WHERE id=1", (self.offset,))

    def _add(self, row):
        if (not isinstance(row,dict) or type(row.get("retry")) is not bool
                or not isinstance(row.get("task"), str) or type(row.get("time_unix")) is not int
                or any(value is not None and (type(value) is not int or value < 0)
                       for value in (row.get("input"),row.get("cached"),row.get("output"),row["cost_nano_cny"]))
                or type(row.get("held")) is not int or row["held"] < 0):
            raise ValueError("费用回执无效")
        bucket = day(row["time_unix"])
        totals = self.tasks[row["task"]]
        totals["requests"] += 1
        totals["retries"] += int(row["retry"])
        for k in ("input", "cached", "output"):
            if row.get(k) is None:
                totals["missing_" + k] += 1
            else:
                totals[k] += row[k]
        amount = row["cost_nano_cny"]
        if amount is None:
            totals["unknown_requests"] += 1
        else:
            totals["cost_nano_cny"] += amount
            self.daily[bucket] += amount
        # Missing receipts retain their reservation for subsequent admission,
        # but never appear as provider-confirmed spend.
        self.daily[bucket, "held"] += row["held"]
        totals["held"] += row["held"]

    def _snapshot(self, key, bucket, pending):
        t = self.tasks[key]
        result = {k: t[k] for k in ("requests", "input", "cached", "output", "retries", "unknown_requests")}
        result["held_nano_cny"] = t["held"]
        result["daily_held_nano_cny"] = self.daily[bucket, "held"]
        # Live concurrent calls are included in admission, not reported as
        # lost usage. A prior relay's unresolved calls have no token receipt.
        lost = False
        for token, task, at, retry, amount, _ in pending:
            if token in self.active:
                continue
            if day(at) == bucket:
                result["daily_held_nano_cny"] += amount
            if task == key:
                lost = True
                result["requests"] += 1
                result["unknown_requests"] += 1
                result["retries"] += retry
                result["held_nano_cny"] += amount
        for k in ("input", "cached", "output"):
            if lost or t["missing_" + k]:
                result[k] = None
        if t["requests"] > t["unknown_requests"]:
            result["cost_nano_cny"] = t["cost_nano_cny"]
        result["daily_cost_nano_cny"] = self.daily[bucket]
        return result

    def rejected_proposal(self, turn, proposal):
        if not self.opened and not self.holds.exists() and not os.path.lexists(self.path):
            return False
        with self._transaction() as db:
            return db.execute("SELECT 1 FROM consumed_corrections WHERE turn=? AND proposal=?",
                              (turn,proposal)).fetchone() is not None

    def _retry_count(self, db, key):
        # A reconnect consumes a task retry slot, but is never an inference
        # receipt. Serialize both kinds of admission with the existing holds.
        db.execute("""CREATE TABLE IF NOT EXISTS connection_retries (
                      task TEXT PRIMARY KEY, used INTEGER NOT NULL CHECK(used>0)) WITHOUT ROWID""")
        row = db.execute("SELECT used FROM connection_retries WHERE task=?", (key,)).fetchone()
        pending = db.execute("SELECT count(*) FROM holds WHERE task=? AND retry=1", (key,)).fetchone()[0]
        return self.tasks.get(key,{}).get("retries",0) + pending + (row[0] if row else 0)

    def claim_connection_retry(self, key, limit):
        with self._transaction() as db:
            if self._retry_count(db, key) >= limit:
                return False
            db.execute("""INSERT INTO connection_retries VALUES (?,1)
                          ON CONFLICT(task) DO UPDATE SET used=used+1""", (key,))
            return True

    def correction_available(self, turn, billing, retry_limit):
        """Read-only hint for progress streaming. Issuance and reserve remain authoritative."""
        if retry_limit == 0:
            return False
        if not self.opened and not self.holds.exists() and not os.path.lexists(self.path):
            return True
        with self._transaction() as db:
            if db.execute("SELECT 1 FROM consumed_corrections WHERE turn=?", (turn,)).fetchone():
                return False
            if retry_limit < 0:
                return True
            return self._retry_count(db, billing) < retry_limit

    @staticmethod
    def _record_rejection(db, record, offered):
        db.execute("""INSERT INTO tool_rejections
                    (request_id,scope,turn_id,stage,reason,tool_counts,call_count,executed,correction,blocked)
                    VALUES (:request_id,:scope,:turn_id,:stage,:reason,:tool_counts,:call_count,0,:correction,:blocked)""",
                   dict(record, tool_counts=json.dumps(record["tool_counts"],sort_keys=True),
                        correction="offered" if offered else "blocked"))

    def record_rejection(self, record):
        with self._transaction() as db:
            self._record_rejection(db, record, False)

    def previous_rejection(self, scope, turn_id):
        if not self.opened and not self.holds.exists() and not os.path.lexists(self.path):
            return None
        with self._transaction() as db:
            row = db.execute("""SELECT reason FROM tool_rejections WHERE scope=? AND turn_id=? AND executed=0
                                ORDER BY rowid DESC LIMIT 1""", (scope,turn_id)).fetchone()
            return row[0] if row else None

    def issue_correction(self, turn, billing, receipt, proposal, *, rejection=None):
        """Claim the turn before publishing the one-use response header."""
        with self._transaction() as db:
            claimed = db.execute("INSERT INTO consumed_corrections VALUES (?,?,?,?,0) ON CONFLICT DO NOTHING",
                                 (turn,bytes.fromhex(billing),receipt,proposal)).rowcount == 1
            if claimed and rejection:
                self._record_rejection(db, rejection, True)
            return claimed

    def consume_correction(self, turn, billing, receipt, proposal):
        """One claim per native turn for the lifetime of its accounting record.

        A route, menu or task change cannot create a new grant for the same
        turn. This records no charge. Actual requests still go through reserve.
        """
        with self._transaction() as db:
            return db.execute("""UPDATE consumed_corrections SET redeemed=1
                                 WHERE redeemed=0 AND turn=? AND billing=? AND receipt=? AND proposal=?""",
                              (turn,bytes.fromhex(billing),receipt,proposal)).rowcount == 1

    @staticmethod
    def _settle_recovery(db,row):
        if row["retry"] and row.get("status") == "completed":
            db.execute("UPDATE output_recoveries SET completed=1 WHERE attempt=?", (row["attempt_id"],))

    @staticmethod
    def _claim_recovery(db,key,recovery,token,retry):
        kind,revision,source,thread,turn,proposal = recovery
        if (kind not in ("execute","review") or type(revision) is not int or revision <= 0
                or not all(isinstance(v,str) and v.strip() for v in (source,thread,turn)) or source == turn
                or not isinstance(proposal,bytes) or len(proposal) != 32):
            raise BudgetRejected("自动接续的工单或回合绑定无效，未发送推理请求。")
        origin = hashlib.sha256(json.dumps([key,source]).encode()).digest()
        target = hashlib.sha256(json.dumps([kind,revision,thread,turn]).encode()).digest()
        claim = db.execute("SELECT target,proposal,completed FROM output_recoveries WHERE source=?",(origin,)).fetchone()
        if claim:
            if claim["target"] != target or not claim["completed"] or not retry and claim["proposal"] == proposal:
                raise BudgetRejected("自动接续已提交或尚未核实，未重复发送推理请求。")
            # Later tool-result rounds in the same native turn are ordinary
            # inferences. A redeemed native correction keeps its own retry bit.
            return retry
        if retry:
            raise BudgetRejected("无法核实原自动接续请求，未发送纠正。")
        db.execute("INSERT INTO output_recoveries VALUES (?,?,?,?,0)",(origin,target,proposal,token))
        return True

    def reserve(self, key, model, limits, retry, inputs, outputs, now=None, *, recovery=None):
        task_limit, daily_limit, retries = limits
        now = int(time.time()) if now is None else now
        bucket = day(now)
        bounded = bool(task_limit or daily_limit)
        if bounded and (model not in RATES or any(type(n) is not int or n <= 0 for n in (inputs, outputs))):
            raise BudgetRejected("当前服务或请求无法估算费用，已按预算设置停止，未发送推理请求。")
        amount = price(model, now, inputs, 0, outputs) or 0
        token = secrets.token_hex(16)
        with self._transaction(starting=token) as db:
            if recovery is not None:
                retry = self._claim_recovery(db,key,recovery,token,retry)
            t = self.tasks[key]
            pending = db.execute("SELECT * FROM holds").fetchall()
            own = [entry for entry in pending if entry["task"] == key]
            def reject(message):
                totals = self._snapshot(key, bucket, pending)
                if totals["unknown_requests"] or totals["daily_held_nano_cny"]:
                    message += " 存在用量未知的请求，预留额度或重试次数尚未释放。"
                    raise BudgetRejected(message, totals)
                raise BudgetRejected(message)
            if retry and retries >= 0 and self._retry_count(db, key) >= retries:
                reject("本任务自动重试次数已达上限，已停止重试。")
            if task_limit and t["cost_nano_cny"] + t["held"] + sum(e["amount"] for e in own) + amount > task_limit * FEN:
                reject("按输入未命中缓存和最大输出预留后将超过任务预算，未发送推理请求。")
            if daily_limit and (self.daily[bucket] + self.daily[bucket, "held"]
                                + sum(e["amount"] for e in pending if day(e["at"]) == bucket) + amount > daily_limit * FEN):
                reject("按输入未命中缓存和最大输出预留后将超过今日预算，未发送推理请求。")
            db.execute("INSERT INTO holds VALUES (?,?,?,?,?,?)", (token,key,now,int(retry),amount,model))
            return token

    def finish(self, token, row):
        with self._transaction(finishing=token) as db:
            hold = db.execute("SELECT task,at,retry,amount,model FROM holds WHERE attempt=?", (token,)).fetchone()
            if not hold:
                return  # Already released or settled.
            key, at, retry, amount, model = hold
            db.execute("DELETE FROM holds WHERE attempt=?", (token,))
            if row is None:
                db.execute("DELETE FROM output_recoveries WHERE attempt=?", (token,))
                return
            row = dict(row, attempt_id=token, model=model, time_unix=at, task=key, retry=bool(retry))
            if row["input"] is None or row["cached"] is not None and row["cached"] > row["input"]:
                row["cached"] = None
            cost = price(model, at, row["input"], row["cached"], row["output"])
            if cost is None:
                # An incomplete receipt can still establish a larger possible
                # charge, e.g. a higher input count but no cache breakdown.
                conservative = price(row["model"], row["time_unix"], row["input"], 0,
                                     row["output"] if row["output"] is not None else row.get("max_output_tokens"))
                amount = max(amount, conservative or 0)
            row.update(cost_nano_cny=cost, held=amount if cost is None else 0)
            # The hold deletion is uncommitted until the complete receipt is
            # durable. SQLite rolls it back on any append error or process exit.
            with self.path.open("ab") as journal:
                data = json.dumps(row, separators=(",", ":")).encode() + b"\n"
                if journal.write(data) != len(data):
                    raise OSError("预算日志未完整写入")
                journal.flush()
                os.fsync(journal.fileno())
                self.offset = journal.tell()
            info = self.path.stat()
            self.stamp = (info.st_ino,info.st_mtime_ns)
            self._checkpoint(db)
            self._settle_recovery(db,row)
            self._add(row)
            pending = db.execute("SELECT * FROM holds")
            return self._snapshot(key, day(at), pending)
