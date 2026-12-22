"""Private stdio peer. Persist only validated provider identities, never RPC bodies."""
import hashlib
import json
import os
from pathlib import Path
import re
import sys

from DesktopFixture import handle_project, project_id


root = Path(os.environ["AGENT_FIXTURE_ROOT"])
phase = (root / "phase").read_text(encoding="ascii")
reads = 0
retired = False
keys = {"cold": "isolated-model-fixture-key-A", "rotated": "isolated-model-fixture-key-B"}


def require(condition):
    if not condition:
        (root / "provider-violation").touch()
        raise RuntimeError("Unexpected native provider request")


def send(**fields):
    print(json.dumps(fields), flush=True)


def discover(method, params):
    require(phase == "cleared")
    catalog = json.loads((root / "peer-providers.json").read_bytes())
    if method == "modelProvider/capabilities/read":
        require(params == {})
        label = "default-capabilities"
        result = {"imageGeneration": True, "webSearch": False}
    else:
        require(set(params) <= {"modelProvider", "cursor", "limit"} and params["limit"] == 100)
        provider = params["modelProvider"]
        endpoint = next(row["baseUrl"] for row in catalog["data"] if row["id"] == provider)
        cursor = params.get("cursor")
        if endpoint == "https://fixture.invalid/openai/v1":
            require(provider != catalog["defaultProviderId"] and cursor in (None, "remote-page-2"))
            label = "remote-last" if cursor else "remote-first"
        else:
            require(endpoint == "http://127.0.0.1:8082/v1" and cursor is None and provider == catalog["defaultProviderId"])
            label = "local-only"
        result = {"data": [{"id": "preset-" + label, "model": label, "displayName": "Fixture choice"}],
                  "nextCursor": "remote-page-2" if label == "remote-first" else None}
    with (root / "catalog-queries").open("a", encoding="ascii") as log:
        print(label, file=log)
    return result


def thread(method, params):
    require(phase in {"cold", "rotated", "cleared", "locked", "native", "conflict"})
    require("_profileId" not in params and "_projectId" not in params)
    require(Path(params["cwd"]).samefile(root / "workspace"))
    project = project_id(root, params["cwd"])
    require(project and (params.get("projectId") == project if method == "thread/start" else "projectId" not in params))
    provider = params["modelProvider"]
    require(re.fullmatch(r"agentapp_[0-9a-f]{64}", provider))
    require(params["model"] == "fixture-model")
    config = params["config"]
    require(config["model_reasoning_summary"] == "none")
    providers = config["model_providers"]
    require(list(providers) == [provider])
    actual = providers[provider]
    remote = actual["base_url"] == "https://fixture.invalid/openai/v1"
    label = "remote" if remote else "local"
    identity = json.dumps([label, actual["base_url"]], separators=(",", ":")).encode()
    require(provider == "agentapp_" + hashlib.sha256(identity).hexdigest())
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
    thread_id = "fixture-" + label
    if method == "thread/resume":
        require(params["threadId"] == thread_id)
    policies = {
        "read-only": {"type": "readOnly", "networkAccess": False},
        "workspace-write": {"type": "workspaceWrite", "networkAccess": False, "writableRoots": [],
                            "excludeTmpdirEnvVar": False, "excludeSlashTmp": False},
        "danger-full-access": {"type": "dangerFullAccess"},
    }
    sandbox = params.get("sandbox", "read-only")
    require(sandbox in policies)
    with (root / "provider-audit.jsonl").open("a", encoding="ascii") as audit:
        print(json.dumps([phase, method, label, provider]), file=audit)
    return {"model": params["model"], "modelProvider": provider, "cwd": params["cwd"],
            "approvalsReviewer": "user",
            "sandbox": policies[sandbox], "approvalPolicy": params.get("approvalPolicy", "on-request"),
            "thread": {"id": thread_id, "modelProvider": provider, "cwd": params["cwd"], "projectId": project,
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
    require(not any(field in message.get("params", {}) for field in
                    ("modelStamp", "_modelStamp", "serviceStamp", "_serviceStamp")))
    if method not in {"thread/start", "thread/resume"}:
        require("isolated-model-fixture-key-" not in json.dumps(message))
    if method in {"modelProvider/list", "config/batchWrite", "modelProvider/default/set"}:
        if phase in {"locked", "native"}:
            require(method == "modelProvider/list")
        with (root / "catalog-audit.jsonl").open("a", encoding="ascii") as audit:
            print(json.dumps([phase, method]), file=audit)
    if method == "config/batchWrite" and any(edit["value"] is None for edit in message["params"]["edits"]):
        require(message["params"].get("expectedVersion") == "1")
        require(all(edit["value"] is None for edit in message["params"]["edits"]))
        retired = True
    if method == "modelProvider/list":
        reads += 1
        if reads == 2 and phase == "inspect-failure":
            send(id=message["id"], error=dict(code=-32603, message="Fixture read unavailable"))
            continue
        if ((reads == 2 and phase.startswith("lookup-")) or (reads == 3 and phase == "register-drift")
                or (phase == "cleanup-drift" and retired)):
            snapshot = json.loads((root / "peer-providers.json").read_bytes())
            rows = snapshot["data"]
            active = next(row for row in rows if row["id"] == snapshot["defaultProviderId"])
            if phase == "lookup-duplicate":
                rows.append(dict(active))
            elif phase == "lookup-missing":
                rows.remove(active)
            elif phase == "lookup-auth":
                active["settings"]["auth"] = dict(mode="environmentVariable", envKey="OPENAI_API_KEY")
            elif phase == "cleanup-drift":
                snapshot["defaultProviderId"] = next(row["id"] for row in rows
                                                      if row["baseUrl"] == "https://fixture.invalid/openai/v1")
            else:
                require(phase in {"lookup-address", "register-drift"})
                active["baseUrl"] = "https://other.invalid/v1"
            send(id=message["id"], result=snapshot)
            continue
    if method == "config/batchWrite" and phase in {"register-failure", "register-drift"}:
        edit, = message["params"]["edits"]
        require(edit["value"]["base_url"] == "http://127.0.0.1:8083/v1" and reads == 2)
        send(id=message["id"], error=dict(code=-32603, message="Fixture registration unavailable"))
        continue
    if phase == "reject" and method == "modelProvider/default/set":
        # A transport success is insufficient if the authoritative readback disagrees.
        send(id=message["id"], result=dict(status="ok", version="1", overriddenMetadata=None))
        continue
    if phase == "retained":
        retained = json.loads((root / "retain.json").read_bytes())
        if method == "thread/loaded/list":
            send(id=message["id"], result=dict(data=["busy"], nextCursor=None))
            continue
        if method == "thread/read" and message["params"]["threadId"] == "busy":
            send(id=message["id"], result=dict(thread=dict(id="busy", modelProvider=retained["busy"])))
            continue
        if method == "thread/list" and message["params"].get("modelProviders") == [retained["past"]]:
            rows = [dict(id="saved")] if message["params"].get("archived") else []
            send(id=message["id"], result=dict(data=rows, nextCursor=None))
            continue
        if method == "config/read":
            def layered(**fields):
                layers = fields["result"]["layers"]
                layers.append(dict(name=dict(type="system"), version="2",
                                   config=dict(model_providers={retained["other"]: dict(name="other")})))
                send(**fields)
            require(handle_project(root, message, layered))
            continue
    if handle_project(root, message, send):
        continue
    if method == "initialize":
        require(message["params"]["capabilities"]["optOutNotificationMethods"] == ["turn/diff/updated"])
        result = {"userAgent": "model-fixture/1.0"}
    elif method in {"model/list", "modelProvider/capabilities/read"}:
        result = discover(method, message["params"])
    elif method in {"thread/start", "thread/resume"}:
        result = thread(method, message["params"])
    else:
        require(method not in {"turn/start", "thread/queue/add", "thread/queue/start"})
        result = {"data": [], "nextCursor": None} if method.endswith("/list") else {}
    send(id=message["id"], result=result)
