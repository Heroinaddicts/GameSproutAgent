"""Relay-local accounting. Never include prompts, paths, keys or provider response bodies."""
from collections import defaultdict
from datetime import datetime, timedelta, timezone
import hashlib
import json
import threading
import time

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
    if task is not None and (not isinstance(task, str) or not task):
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
    pass


class Ledger:
    """One per desktop relay. Serialize reservations, append and snapshots across agent threads."""
    def __init__(self, path):
        self.path = path
        self.lock = threading.Lock()
        self.tasks = defaultdict(lambda: defaultdict(int))
        self.daily = defaultdict(int)
        self.pending = {}
        self.unreadable = False
        try:
            with path.open("rb") as journal:
                for line in journal:
                    try:
                        row = json.loads(line)
                        if "task" in row:
                            self._add(row)
                    except (ValueError, KeyError, OverflowError, TypeError):
                        self.unreadable = True
        except FileNotFoundError:
            pass
        except OSError:
            self.unreadable = True

    def _add(self, row):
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

    def _snapshot(self, key, bucket):
        t = self.tasks[key]
        result = {k: t[k] for k in ("requests", "input", "cached", "output", "retries", "unknown_requests")}
        for k in ("input", "cached", "output"):
            if t["missing_" + k]:
                result[k] = None
        if t["requests"] > t["unknown_requests"]:
            result["cost_nano_cny"] = t["cost_nano_cny"]
        result["daily_cost_nano_cny"] = self.daily[bucket]
        return result

    def reserve(self, key, model, limits, retry, inputs, outputs, now=None):
        task_limit, daily_limit, retries = limits
        now = int(time.time()) if now is None else now
        bucket = day(now)
        bounded = bool(task_limit or daily_limit)
        if bounded and (model not in RATES or any(type(n) is not int or n <= 0 for n in (inputs, outputs))):
            raise BudgetRejected("当前服务或请求无法估算费用，已按预算设置停止，未发送推理请求。")
        amount = price(model, now, inputs, 0, outputs) or 0
        with self.lock:
            if self.unreadable and (bounded or retry and retries >= 0):
                raise BudgetRejected("预算日志不完整，无法确认剩余额度，未发送推理请求。")
            t = self.tasks[key]
            own = [entry for entry in self.pending.values() if entry[0] == key]
            if retry and retries >= 0 and t["retries"] + sum(e[2] for e in own) >= retries:
                raise BudgetRejected("本任务自动重试次数已达上限，已停止重试。")
            if task_limit and t["cost_nano_cny"] + t["held"] + sum(e[1] for e in own) + amount > task_limit * FEN:
                raise BudgetRejected("按输入未命中缓存和最大输出预留后将超过任务预算，未发送推理请求。")
            if daily_limit and (self.daily[bucket] + self.daily[bucket, "held"]
                                + sum(e[1] for e in self.pending.values()) + amount > daily_limit * FEN):
                raise BudgetRejected("按输入未命中缓存和最大输出预留后将超过今日预算，未发送推理请求。")
            token = object()
            self.pending[token] = (key, amount, retry)
            return token

    def finish(self, token, row):
        with self.lock:
            key, amount, retry = self.pending.pop(token)
            if row is None:
                return
            cost = price(row["model"], row["time_unix"], row["input"], row["cached"], row["output"])
            if cost is None:
                # An incomplete receipt can still establish a larger possible
                # charge, e.g. a higher input count but no cache breakdown.
                conservative = price(row["model"], row["time_unix"], row["input"], 0,
                                     row["output"] if row["output"] is not None else row.get("max_output_tokens"))
                amount = max(amount, conservative or 0)
            row.update(task=key, retry=retry, cost_nano_cny=cost, held=amount if cost is None else 0)
            self._add(row)
            try:
                with self.path.open("ab") as journal:
                    journal.write(json.dumps(row, separators=(",", ":")).encode() + b"\n")
            except OSError:
                self.unreadable = True
            return self._snapshot(key, day(row["time_unix"]))
