"""Execute the QA-owned Go tests against the original and edited files in fresh directories."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import uuid
from contextlib import contextmanager


@contextmanager
def verification_directory():
    # Windows Python's mkdtemp applies a private ACL. A restricted Codex
    # process needs the inherited permissions of its writable workspace.
    scratch = os.environ.get("GOTMPDIR")
    if os.name == "nt" and scratch:
        area = Path(scratch) / ("go-editor-verification-" + uuid.uuid4().hex)
        area.mkdir()
        try:
            yield area
        finally:
            shutil.rmtree(area)
    else:
        with tempfile.TemporaryDirectory(prefix="go-editor-verification-") as temp:
            yield Path(temp)


def verify(project, original, *, controls=None):
    tests = (project / "Checks/lookup_test.go").read_bytes()
    candidate = (project / "Core/lookup.go").read_bytes()
    if original == candidate:
        raise ValueError("Candidate matches the nil baseline")
    result = {"testSha256": hashlib.sha256(tests).hexdigest(), "runs": {}}
    with verification_directory() as area:
        cases = [("red", original, {"TestKnown": "fail", "TestUnknown": "pass"}),
                 ("green", candidate, {"TestKnown": "pass", "TestUnknown": "pass"})]
        for case, source, expected in cases + (controls or []):
            work = area / case
            (work / "Core").mkdir(parents=True)
            (work / "Checks").mkdir()
            shutil.copyfile(project / "go.mod", work / "go.mod")
            (work / "Core/lookup.go").write_bytes(source)
            (work / "Checks/lookup_test.go").write_bytes(tests)
            go = ["go", "test", "-json", "-count=1", "-timeout=20s", "./Checks"]
            env = dict(os.environ)
            env.setdefault("GOCACHE", str(area / "go-cache"))
            env.update(GOTOOLCHAIN="local", GOPROXY="off", GOSUMDB="off")
            run = subprocess.run(go, cwd=work, env=env, capture_output=True, timeout=100)
            events = []
            for line in run.stdout.decode("utf-8", errors="replace").splitlines():
                if line.startswith("{"):
                    events.append(json.loads(line))
            verdicts = {e["Test"]: e["Action"] for e in events if e.get("Test")
                        and e["Action"] in ("pass", "fail", "skip")}
            print(f"{case}: exit={run.returncode} tests={verdicts}", flush=True)
            ok = all(verdicts.get(test) == status for test, status in expected.items())
            if run.returncode != int("fail" in expected.values()) or not ok:
                output = run.stderr.decode("utf-8", errors="replace") + run.stdout.decode("utf-8", errors="replace")
                raise RuntimeError(f"{case}: expected {expected}; got {verdicts}\n{output[-2800:]}")
            result["runs"][case] = {"exit": run.returncode, "tests": verdicts}
    return result


if __name__ == "__main__":
    workspace = Path(__file__).resolve().parent.parent
    original = (workspace / "Checks/lookup.go.baseline").read_bytes()
    controls = []
    if len(sys.argv) == 3 and sys.argv[1] == "--controls":
        label = sys.argv[2].encode("ascii")
        wrong_label = original.replace(b"return nil", b'if key == "desk" { s := "incorrect"; return &s }; return nil')
        all_known = original.replace(b"return nil", b's := "' + label + b'"; return &s')
        controls = [("wrong-label", wrong_label, {"TestKnown":"fail", "TestUnknown":"pass"}),
                    ("unexpected-known", all_known, {"TestKnown":"pass", "TestUnknown":"fail"})]
    print(json.dumps(verify(workspace, original, controls=controls)))
