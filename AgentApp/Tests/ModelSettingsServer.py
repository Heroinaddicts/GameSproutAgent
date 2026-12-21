"""Private stdio peer. Persist only validated provider identities, never RPC bodies."""
import json
import os
from pathlib import Path
import re
import sys


root = Path(os.environ["AGENT_FIXTURE_ROOT"])
phase = (root / "phase").read_text(encoding="ascii")
keys = {"cold": "isolated-model-fixture-key-A", "rotated": "isolated-model-fixture-key-B"}


def require(condition):
    if not condition:
        (root / "provider-violation").touch()
        raise RuntimeError("Unexpected native provider request")


def thread(method, params):
    require(phase in {"cold", "rotated", "cleared"})
    require("_profileId" not in params and "_projectId" not in params)
    require(Path(params["cwd"]).samefile(root / "workspace"))
    provider = params["modelProvider"]
    require(re.fullmatch(r"agentapp_[0-9a-f]{64}", provider))
    require(params["model"] == "fixture-model")
    config = params["config"]
    require(config["model_reasoning_summary"] == "none")
    providers = config["model_providers"]
    require(list(providers) == [provider])
    actual = providers[provider]
    remote = actual["base_url"] == "https://fixture.invalid/openai/v1"
    expected = {
        "name": provider, "wire_api": "responses", "requires_openai_auth": False,
        "supports_websockets": False,
        "base_url": "https://fixture.invalid/openai/v1" if remote else "http://127.0.0.1:8082/v1",
    }
    if remote:
        require(config["model_context_window"] == 32768)
        if phase in keys:
            expected["experimental_bearer_token"] = keys[phase]
    else:
        require("model_context_window" not in config)
    require(actual == expected)
    payload = json.dumps(params)
    for key in keys.values():
        require(payload.count(key) == int(expected.get("experimental_bearer_token") == key))
    label = "remote" if remote else "local"
    thread_id = "fixture-" + label
    if method == "thread/resume":
        require(params["threadId"] == thread_id)
    policies = {
        "read-only": {"type": "readOnly", "networkAccess": False},
        "workspace-write": {"type": "workspaceWrite", "networkAccess": False},
        "danger-full-access": {"type": "dangerFullAccess"},
    }
    sandbox = params.get("sandbox", "read-only")
    require(sandbox in policies)
    with (root / "provider-audit.jsonl").open("a", encoding="ascii") as audit:
        print(json.dumps([phase, method, label, provider]), file=audit)
    return {"model": params["model"], "modelProvider": provider,
            "sandbox": policies[sandbox], "approvalPolicy": params.get("approvalPolicy", "on-request"),
            "thread": {"id": thread_id, "modelProvider": provider, "cwd": params["cwd"],
                       "status": {"type": "idle"}, "turns": []}}


for value in (*os.environ.values(), *sys.argv):
    require(all(key not in value for key in keys.values()))
require(not {"OPENAI_API_KEY", "CODEX_API_KEY", "OPENAI_BASE_URL", "AGENTAPP_QWEN_BASE_URL",
             "AGENTAPP_QWEN_MODEL"}.intersection(os.environ))
for line in sys.stdin.buffer:
    message = json.loads(line)
    if "id" not in message:
        continue
    method = message["method"]
    if method == "initialize":
        result = {"userAgent": "model-fixture/1.0"}
    elif method in {"thread/start", "thread/resume"}:
        result = thread(method, message["params"])
    else:
        require(method not in {"turn/start", "thread/queue/start"})
        result = {"data": [], "nextCursor": None} if method.endswith("/list") else {}
    print(json.dumps({"id": message["id"], "result": result}), flush=True)
