"""Run the real desktop offscreen with two independent local protocol streams."""
from pathlib import Path
from TestModelFixture import offline_profile
import os
import shutil
import subprocess
import sys
import tempfile

agent, driver, host = map(Path, sys.argv[1:4])
count = int(sys.argv[4]) if len(sys.argv) > 4 else 500
with tempfile.TemporaryDirectory(prefix="ui-replay-") as work:
    root = Path(work)
    for folder in ("project", "other"):
        (root / folder).mkdir()
    shutil.copytree(agent.parent / "Logic", root / "Logic", ignore=shutil.ignore_patterns("*.pdb"))
    shutil.copy2(driver, root / "Logic" / "View")
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", AGENTAPP_DATA_DIR=offline_profile(root / "profile"),
               AGENTAPP_CODEX_EXE=str(host.resolve()), AGENT_PROTOCOL_DIR=str(root),
               AGENT_PROTOCOL_SCRIPT=str(Path(__file__).with_name("ExecutionProtocolServer.py").resolve()),
               AGENTAPP_PYTHON=sys.executable, AGENT_PROTOCOL_PYTHON=sys.executable, AGENT_UI_REPLAY=str(count), AGENTAPP_UI_TIMING="1")
    if os.name == "nt" and os.environ.get("SystemRoot"):
        env.setdefault("QT_QPA_FONTDIR", str(Path(os.environ["SystemRoot"]) / "Fonts"))
    result = subprocess.run([str(agent.resolve()), "--plugin-dir=" + work], env=env, timeout=150,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    out = result.stdout.decode("utf8", errors="replace")
    print(out[-2500:])
    if result.returncode or any(marker not in out for marker in
                                ("UI_REPLAY events=", "UI_INLINE verified", "UI_PINNED verified", "UI_HISTORY verified")):
        raise SystemExit("Replay failed")
    if len(sys.argv) > 5:
        evidence = Path(sys.argv[5])
        evidence.mkdir(parents=True, exist_ok=True)
        for name in ("inline-running.png", "inline-complete.png", "inline-collapsed.png",
                     "inline-expanded.png", "inline-pinned.png", "inline-history.png"):
            shutil.copy2(root / name, evidence / name)
        print("Inline command screenshots", evidence)
