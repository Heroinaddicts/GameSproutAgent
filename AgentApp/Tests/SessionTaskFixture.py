"""Current session task claims, keyed independently by actor, thread and native turn."""
import hashlib
import json
import re


def key(value):
    assert isinstance(value, str) and value
    return hashlib.sha256(value.encode()).hexdigest()


def directory(profile, owner):
    return profile/"session-turns"/key(owner["id"])/key(owner["threadId"])


def claim(owner, turn, task):
    assert re.fullmatch("[0-9a-f]{64}", task)
    return dict(version=1, project=owner["projectId"], actor=owner["id"],
                thread=owner["threadId"], turn=turn, task=task)


def bind(profile, owner, mappings):
    folder = directory(profile, owner)
    folder.mkdir(parents=True, exist_ok=True)
    for turn, task in mappings.items():
        path = folder/(key(turn)+".json")
        record = claim(owner, turn, task)
        if path.exists():
            assert json.loads(path.read_bytes())==record, path
        else:
            path.write_text(json.dumps(record), encoding="utf-8")


def bindings(profile, owner):
    assert "turnTasks" not in owner
    result = {}
    for path in directory(profile, owner).glob("*.json"):
        record = json.loads(path.read_bytes())
        turn, task = record["turn"], record["task"]
        assert path.stem==key(turn) and record==claim(owner, turn, task) and turn not in result, path
        result[turn] = task
    return result
