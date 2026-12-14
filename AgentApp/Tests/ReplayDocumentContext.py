"""Read-only A/B on a real segmented document rollout. Print aggregates only, never prompt or file text.

Supply explicit rollout, usage journal, delivered document and consecutive turn IDs.
Each selected time range must have no concurrent model calls. No model or SDK is used.
"""
import argparse
from datetime import datetime
import hashlib
import json
from pathlib import Path
import sys
import subprocess

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import budget_guard as guard


def require(check, message):
    if not check:
        raise ValueError(message)


def frames(rollout, wanted):
    items, turn, start = [], None, None
    selected = {}
    with rollout.open(encoding="utf-8") as src:
        for line in src:
            e = json.loads(line)
            b = e["payload"]
            if e["type"] == "compacted":
                items = list(b.get("replacement_history") or [])
            elif e["type"] == "response_item":
                items.append(b)
            elif e["type"] == "event_msg":
                kind = b["type"]
                if kind == "task_started":
                    turn = b["turn_id"]
                    start = int(datetime.fromisoformat(e["timestamp"].replace("Z", "+00:00")).timestamp())
                    pos = len(items)
                elif kind in ("task_complete", "turn_aborted") and turn in wanted:
                    end = int(datetime.fromisoformat(e["timestamp"].replace("Z", "+00:00")).timestamp())
                    require(b.get("turn_id") == turn and turn not in selected, "ambiguous turn")
                    selected[turn] = (start, end, items[:pos], items[pos:])
                    turn = None
    require(list(selected) == wanted, "missing or unordered turns")
    return selected


def compare(items, context, turn, previous):
    metadata = {"request_kind": "turn", "turn_id": turn}
    req = {"input": items, "client_metadata": {"x-codex-turn-metadata": json.dumps(metadata)}}
    frame = guard.pin_agent_context(req, context, False)
    req["input"] = guard.deepseek_history(req["input"], "fixture", "session", "fixture")
    before = req["input"]
    metric = guard.project_request(req, context)
    require(metric.get("mode") == "document", "document projection was not applied")
    after = req["input"]
    require(after[:len(previous)] == previous, "unstable continuation prefix")
    for role in ("system", "developer", "user"):
        require([i for i in after if i.get("role") == role] == [i for i in before if i.get("role") == role],
                "changed instructions")
    published = [i for i, item in enumerate(before) if item.get("name") == "create_file"
                 and "part" not in json.loads(item["arguments"])]
    require(published and after[-len(before[published[-1]:]):] == before[published[-1]:],
            "lost the previous report, subsequent evidence or the current turn")
    require(frame in after, "lost host context")
    # Measure history separately from our simulated host envelope.
    size = lambda history: len(guard.encode([item for item in history if item is not frame]))
    # Non-OpenAI requests omit local rollout metadata. Exercise the same projection
    # on that shape as a separate check, still without an upstream or tokenizer.
    def wire(history):
        return [{k:v for k,v in i.items() if k not in ("internal_chat_message_metadata_passthrough", "id")}
                for i in history]
    projected = {"input":wire(before), "client_metadata":req["client_metadata"]}
    guard.project_request(projected, context)
    require(projected["input"] == wire(after), "projection changed without local IDs")
    return after, (size(before), size(after), metric["evidencePairs"])


def replay(rollout, journal, document, turns, intent_probe):
    data = frames(rollout, turns)
    totals = dict(input=0, cached=0, output=0, cost_nano_cny=0)
    receipts = []
    with journal.open(encoding="utf-8") as f:
        for line in f:
            row = json.loads(line)
            if any(lo <= row["time_unix"] <= hi for lo, hi, _, _ in data.values()):
                receipts.append(row)
    for row in receipts:
        for key in ("input", "cached", "output"):
            totals[key] += row[key]
        totals["cost_nano_cny"] += guard.task_usage.price(
            row["model"], row["time_unix"], row["input"], row["cached"], row["output"])
    messages = []
    for _, _, _, active in data.values():
        item = next(i for i in reversed(active) if i.get("role") == "user")
        messages.append("".join(p["text"] for p in item["content"] if p.get("type") == "input_text"))
    probe = subprocess.run([str(intent_probe.resolve()), "--document-intent"], capture_output=True, timeout=10,
                           input=guard.encode(dict(messages=messages, directory=str(document.parent), filename=document.name)))
    require(probe.returncode == 0, f"host intent check failed ({probe.returncode})")
    only_path = probe.stdout.strip() == b"path"
    context = dict(agent_role="project_lead", agent_id="session", session_id="session",
                   output_only=True, output_directory=str(document.parent), output_writable=True,
                   output_parts=True, output_parts_required=True)
    report, raw_parts, final = [], [], None
    for turn, (lo, hi, old, active) in data.items():
        previous, sizes = [], []
        user = max(i for i, b in enumerate(active) if b.get("role") == "user")
        points = [user] + [i for i, b in enumerate(active) if b.get("type") == "function_call_output"]
        require(len(points) == sum(lo <= row["time_unix"] <= hi for row in receipts),
                "ambiguous usage window, incomplete history, or parallel generations")
        for pos in points:
            previous, metric = compare(old + active[:pos+1], context, turn, previous)
            sizes.append(metric)
            if pos == user:
                continue
            out = active[pos]
            source = next(i for i in active if i.get("type") == "function_call" and i["call_id"] == out["call_id"])
            args = json.loads(source["arguments"])
            response = out["output"]
            receipt = json.loads(response[-1]["text"] if isinstance(response, list) else response)
            require(source["name"] == "create_file" and receipt["ok"] and receipt["path"] == args["path"]
                    and args["part"] == len(raw_parts) + 1 and final is None, "inconsistent staged output")
            raw_parts.append(args["content"].encode())
            if args["final"]:
                require(Path(receipt["output_path"]) == document and receipt["status"] == "added", "unpublished file")
                final = receipt["version"]
            else:
                require(receipt["staged"] and receipt["next_part"] == len(raw_parts) + 1, "missing stage")
        path = guard.projection.confirmed_path({"input":old + active[:points[-1]+1]},
              dict(context, task_id="fixture", output_path_only=only_path, output_filename=document.name))
        require(not path or Path(path) == document, "bad path-only reply")
        require(not only_path or not final or path, "host delivery did not close locally")
        report.append(dict(path_only_local=bool(path), requests=len(sizes), forwarded=len(sizes)-int(bool(path)),
                           sent_history_bytes=sum(x[1] for x in (sizes[:-1] if path else sizes)), original=sum(x[0] for x in sizes), projected=sum(x[1] for x in sizes),
                           removed_pairs=sorted(set(x[2] for x in sizes)), stable_extensions=len(sizes)-1))
    result = b"".join(raw_parts)
    require(result == document.read_bytes() and hashlib.sha256(result).hexdigest() == final, "file mismatch")
    return dict(history_bytes=report, historical_usage=totals, parts=len(raw_parts), bytes=len(result), sha256=final)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ("rollout", "journal", "document"):
        parser.add_argument(field, type=Path)
    parser.add_argument("turns", nargs="+")
    parser.add_argument("--intent-probe", type=Path, required=True)
    print(json.dumps(replay(**vars(parser.parse_args())), indent=2))
