"""Exercise the production Qt dispatcher and local Qwen with two independent components."""
import json
import http.client
import os
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import time
import uuid


def wait_for_model():
    deadline = time.monotonic() + int(os.getenv("AGENT_LAB_WAIT_READY", "20"))
    while True:
        client = http.client.HTTPConnection("127.0.0.1", 8081, timeout=3)
        try:
            client.request("GET", "/health")
            response = client.getresponse()
            if response.status == 200 and json.loads(response.read()).get("loaded"):
                return
        except (OSError, http.client.HTTPException, ValueError):
            pass
        finally:
            client.close()
        if time.monotonic() >= deadline:
            raise RuntimeError("Local Strata on port 8081 did not report a loaded model")
        time.sleep(3)


def main(agent, driver, scratch, mode):
    if mode not in ("serial", "parallel"):
        raise ValueError("Unknown collaboration mode")
    root = scratch.resolve() / f"{mode}-{uuid.uuid4().hex[:10]}"
    project = root / "ParcelLab"
    profile = root / "profile"
    profile.mkdir(parents=True)
    plugins = root / "plugins"
    checks = []
    for component, operation in (("Packing", "+"), ("Shipping", "*")):
        number = secrets.randbelow(12) + 2
        work = project / component
        work.mkdir(parents=True)
        (work / "specification.txt").write_text(f"amount(n) returns n {operation} {number}.\n", encoding="utf-8")
        (work / "rule.py").write_text("def amount(n):\n    return 0\n", encoding="utf-8")
        for value in (0, 7, 19):
            expected = value + number if operation == "+" else value * number
            checks.append(f"assert run_path('{component}/rule.py')['amount']({value}) == {expected}")
    (project / "verify.py").write_text("from runpy import run_path\n" + "\n".join(checks) + "\n", encoding="utf-8")
    env = dict(os.environ, AGENTAPP_DATA_DIR=str(profile), AGENT_LAB_DIRECTORY=str(root),
               AGENT_LAB_MODE=mode, AGENTAPP_QWEN_BASE_URL="http://127.0.0.1:8081/v1",
               QT_QPA_PLATFORM="offscreen")
    subprocess.run(["git", "init", "-q", str(project)], check=True)
    print("ParcelLab:", root, flush=True)
    wait_for_model()
    shutil.copytree(agent.parent / "Logic", plugins / "Logic")
    shutil.copy2(driver, plugins / "Logic/View")
    with (root / "desktop.log").open("wb") as log:
        run = subprocess.run([str(agent), "--plugin-dir=" + str(plugins)],
                             env=env, stdout=log, stderr=subprocess.STDOUT, timeout=1850)
    if run.returncode or not (root / "execution.json").is_file():
        raise RuntimeError(f"Missing successful execution evidence in {root} (exit {run.returncode})")
    subprocess.run([sys.executable, "-B", "verify.py"], cwd=project, check=True)
    tickets = sorted((profile / "collaborations").glob("*.json"))
    if len(tickets) != 2:
        raise AssertionError("Expected exactly two real collaboration tickets")
    for path in tickets:
        ticket = json.loads(path.read_bytes())
        events = ticket["events"]
        deliveries = [e for e in events if e["action"] == "deliver"]
        component = ticket["title"].split()[0]
        assert events[1]["operation"].startswith("scheduler:accept:")
        assert events[-1]["action"] == "sign" and events[-1]["operation"].startswith("mcp:")
        assert deliveries[-1]["operation"].startswith("mcp:") and deliveries[-1]["snapshot"]
        assert f"{component}/rule.py" in deliveries[-1]["paths"]
    agents = json.loads((profile / "budget/sessions.json").read_bytes())["agents"]
    observed = {}
    for agent_id, row in agents.items():
        usage = row.get("usage", {})
        if not usage.get("requests"):
            continue
        observed[agent_id] = {"role": row["role"], "target": row["target"],
                              "input": usage["input"], "requests": usage["requests"]}
        assert not usage["rejected"] and 0 < usage["input"] < row["target"]
    roles = [row["role"] for row in observed.values()]
    assert roles.count("project_lead") == 1 and roles.count("component_lead") == 2 and roles.count("read") == 2
    (root / "agent-context-results.json").write_text(json.dumps(observed, indent=2), encoding="utf-8")
    print("Verified both Qwen deliveries, signatures and six independent Python assertions.", flush=True)


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:4]), sys.argv[4])
