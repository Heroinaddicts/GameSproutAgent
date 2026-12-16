"""Exercise the production Qt dispatcher and local Qwen with two independent components."""
import json
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import uuid

from CheckLiveModel import model_environment, wait_for_model


def main(agent, driver, scratch, mode):
    from TestPluginFixture import temporary_plugins

    if mode not in ("serial", "parallel"):
        raise ValueError("Unknown collaboration mode")
    root = scratch.resolve() / f"{mode}-{uuid.uuid4().hex[:10]}"
    project = root / "ParcelLab"
    profile = root / "profile"
    profile.mkdir(parents=True)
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
    env = dict(model_environment(profile), AGENTAPP_DATA_DIR=str(profile), AGENT_LAB_DIRECTORY=str(root),
               AGENT_LAB_MODE=mode, QT_QPA_PLATFORM="offscreen")
    subprocess.run(["git", "init", "-q", str(project)], check=True)
    print("ParcelLab:", root, flush=True)
    wait_for_model(env)
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent / "Logic", plugins / "Logic",
                    ignore=shutil.ignore_patterns("*.pdb", "*.lib", "*.exp"))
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
        assert events[-1]["action"] == "sign" and events[-1]["operation"].startswith("dynamic:")
        assert deliveries[-1]["operation"].startswith("dynamic:") and deliveries[-1]["snapshot"]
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
