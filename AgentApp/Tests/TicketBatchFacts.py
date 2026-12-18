"""Read only the selected turns. Export counts, never source text, paths, IDs or arguments."""
from collections import Counter
import json
import re

from StepRecoveryFacts import records, require


def object_output(item):
    value = item["output"]
    if isinstance(value, list):
        value = value[-1]["text"]
    result = json.loads(value)
    require(isinstance(result, dict), "Invalid native tool receipt")
    return result


def incident(path, turn):
    thread = active = completed = None
    events, calls, outputs = [], [], []
    for row in records(path):
        kind, data = row["type"], row["payload"]
        if kind == "session_meta":
            thread = data["id"]
        elif kind == "event_msg" and data["type"] == "task_started":
            require(not active, "Missing terminal event for the requested turn")
            active = data["turn_id"] == turn
            require(not active or completed is None, "Ambiguous native turn")
        elif active and kind == "response_item":
            if data["type"] == "function_call_output":
                if data.get("name") == "gamesprout_collaboration_event" and not data.get("call_id"):
                    events.append(object_output(data))
                else:
                    outputs.append(data)
            elif data["type"].endswith("_call"):
                calls.append(data)
        elif active and kind == "event_msg" and data["type"] in ("task_complete","turn_aborted"):
            require(data["turn_id"] == turn and data["type"] == "task_complete" and data.get("error"),
                    "Expected a terminal failure on the selected turn")
            completed, active = data["error"], False
    require(thread and completed and not active, "No matching completed failed turn")
    require(len(events) == len(calls) == len(outputs) == 1, "Expected one assignment and only one inbox pair")
    event, call, output = events[0], calls[0], outputs[0]
    require(event["kind"] == "execute" and event["event_id"] and call.get("name") == "collaboration_inbox"
            and call.get("call_id") and call["call_id"] == output["call_id"]
            and json.loads(call["arguments"]) == {"number":event["number"]}, "Inbox call does not match assignment")
    receipt = object_output(output)
    identity = ("number","revision","requester","responder")
    require(all(type(event[k]) is int and event[k] > 0 for k in ("number","revision"))
            and all(event[k] and event[k] == receipt[k] for k in identity)
            and event["project"] and receipt["status"] in ("accepted","returned"),
            "Inbox receipt and dispatch identities disagree")
    # The rejected stream was never recorded. Extract only the relay's name×count
    # pairs from the terminal error, with no attempt to infer arguments or order.
    diagnostic = json.dumps(completed, ensure_ascii=False)
    pairs = re.findall(r"([a-z][a-z0-9_]*)\s*×\s*([1-9][0-9]*)", diagnostic)
    require(pairs and len(dict(pairs)) == len(pairs), "Missing or ambiguous rejected tool counts")
    counts = Counter({key:int(size) for key,size in pairs})
    return (thread,event["project"],*(event[k] for k in identity)), counts


def extract(incidents, scenarios):
    require(len(incidents) == 2 and len({turn for _,turn in incidents}) == 2, "Specify two distinct turn IDs")
    try:
        facts = [incident(path,turn) for path,turn in incidents]
        require(facts[0][0] == facts[1][0], "The selected turns do not share an execution assignment")
        cases = []
        for _,counts in facts:
            matches = [case for case,expected in scenarios.items() if counts == expected]
            require(len(matches) == 1, "No unique offline scenario matches these tool counts")
            cases.extend(matches)
        require(len(set(cases)) == 2, "Expected two distinct rejected groups")
        print(json.dumps(dict(same_assignment=True, inbox_receipts=[1,1], batches=[scenarios[c] for c in cases],
                              arguments="synthetic", original_order_known=False)), flush=True)
        return cases
    except (OSError, ValueError, AttributeError, KeyError, TypeError, IndexError, RecursionError):
        raise SystemExit("Cannot reduce the selected native evidence; no private data printed") from None
