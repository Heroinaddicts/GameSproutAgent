"""Current session task claims, keyed independently by actor, thread and native turn."""
from contextlib import contextmanager
import hashlib
import json
import re
import shutil
import tempfile

from TicketSandboxFixture import filesystem_path, native_path


@contextmanager
def temporary_directory(*, dir, prefix=None):
    """Keep the extended path for Python cleanup, not for the host or WSL."""
    parent = tempfile.gettempdir() if dir is None else dir
    with tempfile.TemporaryDirectory(dir=filesystem_path(parent), prefix=prefix) as folder:
        yield native_path(folder)


def copy_tree(source, destination):
    """Copy an isolated profile or its parent, including all nested turn claims."""
    shutil.copytree(filesystem_path(source), filesystem_path(destination))


def key(value):
    assert isinstance(value, str) and value
    return hashlib.sha256(value.encode()).hexdigest()


def directory(profile, owner):
    return filesystem_path(profile)/"session-turns"/key(owner["id"])/key(owner["threadId"])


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
