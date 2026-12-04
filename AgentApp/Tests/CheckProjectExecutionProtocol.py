"""Run the real desktop, shared project execution gate, and Qt MCP against a bounded local protocol fixture."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import uuid

agent, driver, mock, scratch = (Path(value).resolve() for value in sys.argv[1:])
root = scratch / uuid.uuid4().hex[:12]
profile = root / "profile"
plugins = root / "plugins"
profile.mkdir(parents=True)
shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module", ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
(plugins / "Logic/View").mkdir()
shutil.copy2(driver, plugins / "Logic/View")
projects = []
for pid in ("p","q"):
    work = root / pid
    work.mkdir()
    (work / "proof.txt").write_text(f"proof from fixture {pid}", encoding="utf-8")
    projects.append({"id":pid,"name":pid,"path":work.as_posix(),"collaborationMode":"serial"})
(profile / "projects.json").write_text(json.dumps({"version":1,"activeProject":"p","projects":projects}))
sessions = [{"id":actor,"projectId":project,"name":actor,"threadId":""}
            for project, actor in (("p","a"),("p","b"),("q","q-worker"))]
(profile / "sessions.json").write_text(json.dumps({"version":1,"selected":{},"sessions":sessions}))
env = {**os.environ,"AGENTAPP_DATA_DIR":str(profile),"AGENTAPP_CODEX_EXE":str(mock),
       "AGENT_PROTOCOL_DIR":str(root),"AGENT_PROTOCOL_PYTHON":sys.executable,
       "AGENT_PROTOCOL_SCRIPT":str(Path(__file__).resolve().with_name("ExecutionProtocolServer.py")),
       "QT_QPA_PLATFORM":"offscreen","AGENTAPP_QWEN_BASE_URL":"http://127.0.0.1:1/v1"}
print("Execution protocol fixture:", root, flush=True)
log = root / "host.log"
with log.open("wb") as output:
    result = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root, env=env,
                            stdout=output, stderr=subprocess.STDOUT, timeout=100)
text = log.read_text(encoding="utf-8", errors="replace")
if result.returncode or "Verified project execution protocol" not in text:
    raise SystemExit(f"Host exit {result.returncode:#x} at {root}\n{text[-4000:]}")
