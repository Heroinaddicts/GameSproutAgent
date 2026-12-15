"""Read-only A/B on a real segmented document rollout. Print aggregates only, never prompt or file text.

Supply explicit rollout, usage journal, delivered document and consecutive turn IDs.
With --receipt-only supply its original output directory instead of a file. In this
mode the only verification is against the publication receipt, never the disk.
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


def compare(items, context, turn, previous, mode="document"):
    metadata = {"request_kind": "turn", "turn_id": turn}
    req = {"input": items, "client_metadata": {"x-codex-turn-metadata": json.dumps(metadata)}}
    frame = guard.pin_agent_context(req, context, False)
    req["input"] = guard.deepseek_history(guard.provider_history(req["input"]), "fixture", "session", "fixture")
    before = req["input"]
    metric = guard.project_request(req, context)
    require(metric.get("mode") == mode, "requested projection was not applied")
    after = req["input"]
    require(after[:len(previous)] == previous, "unstable continuation prefix")
    for role in ("system", "developer", "user"):
        require([i for i in after if i.get("role") == role] == [i for i in before if i.get("role") == role],
                "changed instructions")
    if mode == "history":
        def structure(history):
            return [{**i, "output": None} if i.get("type") == "function_call_output" else i for i in history]
        require(structure(before) == structure(after), "changed calls, pairs or reasoning")
        tasks = [n for n, item in enumerate(before) if guard.projection._task(item)]
        require(len(tasks) >= 2 and before[tasks[-2]:] == after[tasks[-2]:], "changed recent history")
    else:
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


def history_control(data, first_only=False):
    """Same history, ordinary session policy. This is a counterfactual, not provider usage."""
    sizes = []
    for turn, (_, _, old, active) in data.items():
        user = max(i for i, b in enumerate(active) if b.get("role") == "user")
        previous, points = [], [user]
        if not first_only:
            points += [i for i, b in enumerate(active) if b.get("type") == "function_call_output"]
        for pos in points:
            context = dict(agent_role="project_lead", agent_id="session", session_id="session")
            previous, metric = compare(old + active[:pos+1], context, turn, previous, "history")
            sizes.append(metric)
    return dict(requests=len(sizes), original=sum(x[0] for x in sizes), projected=sum(x[1] for x in sizes),
                preview_pairs=sorted(set(x[2] for x in sizes)))


def receipt_document(data, directory):
    """Bind to the last host result and explicit directory without dereferencing its path."""
    pairs, items, seen = [], [], set()
    for _, _, _, active in data.values():
        tools = [i for i in active if i.get("type") in ("function_call", "function_call_output")]
        require(len(tools) % 2 == 0, "incomplete tool history")
        for pos in range(0, len(tools), 2):
            call, result = tools[pos:pos+2]
            key = call.get("call_id")
            require(call["type"] == "function_call" and guard.projection._project_tool(call) == "create_file"
                    and result["type"] == "function_call_output" and key and key not in seen and result["call_id"] == key,
                    "unpaired or ambiguous publication")
            seen.add(key)
            pairs.append((len(items), len(items)+1, "create_file"))
            items.extend((call, result))
    require(directory.is_absolute() and pairs, "missing publication or output directory")
    verified = guard.projection._publication(items, pairs, str(directory))
    require(verified and verified[0] == 0, "publication does not match the selected history")
    return directory / verified[1]


def replay(rollout, journal, document, turns, intent_probe, receipt_only=False, ordinary_control=False, history_turn=None):
    data = frames(rollout, turns)
    if receipt_only:
        document = receipt_document(data, document)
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
            receipt = guard.projection._receipt(out)
            require(guard.projection._project_tool(source) == "create_file" and receipt
                    and receipt["path"] == args["path"] == "@output/" + document.name
                    and type(args["part"]) is int and args["part"] == len(raw_parts) + 1 and final is None,
                    "inconsistent staged output")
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
    require(hashlib.sha256(result).hexdigest() == final, "publication digest mismatch")
    if not receipt_only:
        require(result == document.read_bytes(), "file mismatch")
    metrics = dict(history_bytes=report, historical_usage=totals, parts=len(raw_parts), bytes=len(result),
                   digest_verified=True, disk_verified=not receipt_only)
    if not receipt_only:
        metrics["sha256"] = final
    if ordinary_control:
        metrics["ordinary_control_bytes"] = history_control(data)
    if history_turn:
        metrics["ordinary_first_request_bytes"] = history_control(frames(rollout, history_turn), first_only=True)
    return metrics


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ("rollout", "journal", "document"):
        parser.add_argument(field, type=Path)
    parser.add_argument("turns", nargs="+")
    parser.add_argument("--intent-probe", type=Path, required=True)
    parser.add_argument("--receipt-only", action="store_true", help="verify in memory against the host receipt only")
    parser.add_argument("--ordinary-control", action="store_true", help="also compare ordinary policy on the same requests")
    parser.add_argument("--history-turn", action="append", help="compare first input of another turn under ordinary policy")
    try:
        print(json.dumps(replay(**vars(parser.parse_args())), indent=2))
    except (KeyError, ValueError, TypeError, IndexError, OSError, StopIteration, subprocess.SubprocessError) as exc:
        parser.exit(1, f"Offline replay failed ({type(exc).__name__}). Check the selected data and verification mode.\n")
