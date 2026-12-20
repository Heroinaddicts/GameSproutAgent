"""Exercise cold binding retirement, repeated publication and reads with an offline host."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time


def seed(profile, count):
    def write(path, row):
        path.write_text(json.dumps(row, separators=(",", ":")), encoding="utf-8")

    for name in ("budget", "agent-tasks", "agent-runs"):
        (profile / name).mkdir(parents=True)
    write(profile / "model-services.json", dict(version=2,defaultId="local",profiles=[
        dict(id="local", name="Local", baseUrl="http://127.0.0.1:1/v1", model="local")]))
    agents = {"owner":dict(thread="parent", project="p", role="project_lead"),
              "guardian/owner":dict(role="guardian", parentAgent="owner")}
    for n in range(1, count+1):
        identity = ["owner","parent","turn",str(n)]
        key = hashlib.sha256(json.dumps(identity, separators=(",", ":")).encode()).hexdigest()
        thread = "child-"+str(n)
        write(profile / "agent-tasks" / (key+".json"), dict(version=1, id=key, session="owner",
              parentThread="parent", parentTurn="turn", call=str(n), cwd="/project", createdMs=n,
              title="Inspect", goal="Check source", scope="src/", input="file", acceptance="report",
              kind="read", budgetTokens=8192, verificationOnly=False))
        status = ("completed","failed","cancelled","interrupted")[n % 4]
        write(profile / "agent-runs" / ("run-"+key+".json"), dict(version=1, id="run-"+key, task=key,
              session="owner", parentThread="parent", thread=thread, turn="read", status=status, activity="",
              receipt={}, result="closed", startedMs=n, updatedMs=n+1))
        agents[key] = dict(role="read", parentAgent="owner", thread=thread, project="p")
        agents["guardian/"+key] = dict(role="guardian", parentAgent=key)
    write(profile / "budget/sessions.json", dict(version=2,agents=agents))


def measure(host, driver, scratch, count):
    with tempfile.TemporaryDirectory(prefix="bindings-", dir=scratch) as root:
        root = Path(root).resolve()
        for kind in ("Module", "View"):
            (root / "Logic" / kind).mkdir(parents=True)
        for name in ("ProjectModule","AgentTaskModule","AgentRunModule","ContextBudgetModule"):
            shutil.copy2(host.parent / "Logic/Module" / (name+driver.suffix), root / "Logic/Module")
        shutil.copy2(driver, root / "Logic/View")
        profile = root / "profile"
        seed(profile, count)
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", AGENTAPP_DATA_DIR=str(profile),
                   AGENT_BUDGET_SCALE=str(count), AGENT_BUDGET_PROFILE="local")
        start = time.perf_counter()
        result = subprocess.run([host, "--plugin-dir="+str(root)], env=env, cwd=root, capture_output=True, timeout=120)
        elapsed = time.perf_counter()-start
        assert result.returncode == 0, (count,result.returncode,result.stdout[-500:],result.stderr[-1200:])
        record = re.search(rb"E3 count=(\d+) publish20_ns=(\d+) read1000_ns=(\d+) bytes=(\d+)",result.stdout)
        assert record and int(record[1])==count, result.stdout[-500:]
        print(record[0].decode(), f"cold_host_s={elapsed:.4f}", flush=True)
        assert set(json.loads((profile/"budget/sessions.json").read_bytes())["agents"]) == {"owner","guardian/owner"}
        return int(record[4])


if __name__ == "__main__":
    host, driver, scratch = map(Path,sys.argv[1:])
    scratch.mkdir(parents=True,exist_ok=True)
    small, large = (measure(host,driver,scratch,n) for n in (100,10000))
    assert 0 < small == large, (small,large)
