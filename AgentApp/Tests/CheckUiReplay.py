"""Run the real desktop offscreen with two independent local protocol streams."""
from pathlib import Path
from TestPluginFixture import temporary_plugins
from CheckNativeContinuation import fixture_batches, local_plan, recorded_batches
from TestModelFixture import offline_profile
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
for name in ("agent", "driver", "host"):
    parser.add_argument(name, type=Path)
parser.add_argument("count", type=int, nargs="?", default=500)
parser.add_argument("evidence", type=Path, nargs="?")
parser.add_argument("--rollout", type=Path, help="Use sanitized receipt order and section boundaries only")
args = parser.parse_args()
agent, driver, host, count = args.agent, args.driver, args.host, args.count
batches = recorded_batches(args.rollout) if args.rollout else fixture_batches()
def replay(root):
    print("UI replay evidence",root,flush=True)
    plugins = temporary_plugins(root)
    for folder in ("project", "other"):
        (root / folder).mkdir()
    plan, content = local_plan(root / "project", batches, "progress.md")
    (root / "publication-plan.json").write_text(json.dumps(plan), encoding="ascii")
    shutil.copytree(agent.parent / "Logic", plugins / "Logic", ignore=shutil.ignore_patterns("*.pdb"))
    shutil.copy2(driver, plugins / "Logic" / "View")
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", AGENTAPP_DATA_DIR=offline_profile(root / "profile"),
               AGENTAPP_CODEX_EXE=str(host.resolve()), AGENT_PROTOCOL_DIR=str(root),
               AGENT_PROTOCOL_SCRIPT=str(Path(__file__).with_name("ExecutionProtocolServer.py").resolve()),
               AGENTAPP_PYTHON=sys.executable, AGENT_PROTOCOL_PYTHON=sys.executable, AGENT_UI_REPLAY=str(count), AGENTAPP_UI_TIMING="1")
    if os.name == "nt" and os.environ.get("SystemRoot"):
        env.setdefault("QT_QPA_FONTDIR", str(Path(os.environ["SystemRoot"]) / "Fonts"))
    log = root / "host.log"
    errors = root / "host.err"
    try:
        with log.open("wb") as stdout, errors.open("wb") as stderr:
            result = subprocess.run([str(agent.resolve()),"--plugin-dir="+str(plugins)],env=env,timeout=150,
                                    stdout=stdout,stderr=stderr)
    finally:
        out = log.read_text(encoding="utf8",errors="replace")
        print(out[-2500:],errors.read_text(encoding="utf8",errors="replace")[-2500:],flush=True)
    if result.returncode or any(marker not in out for marker in
                                (f"UI_REPLAY events={2*count+3} ", "UI_INLINE verified", "UI_PINNED verified", "UI_HISTORY verified",
                                 "UI_PUBLICATION verified")):
        raise SystemExit("Replay failed")
    assert (root / "project/Output/progress.md").read_bytes() == content
    if args.evidence:
        evidence = args.evidence
        evidence.mkdir(parents=True, exist_ok=True)
        for name in ("inline-running.png", "inline-complete.png", "inline-collapsed.png",
                     "inline-expanded.png", "inline-pinned.png", "inline-history.png", "inline-progress.png"):
            shutil.copy2(root / name, evidence / name)
        print("Inline command screenshots", evidence)


if args.evidence:
    args.evidence.mkdir(exist_ok=True,parents=True)
replay(Path(tempfile.mkdtemp(prefix="ui-replay-",dir=args.evidence)).resolve())
