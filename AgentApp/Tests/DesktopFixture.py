"""Launch the real desktop plugins with a private profile and an offline stdio peer."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import uuid


MODULES = ("CodexAdapterModule", "ProjectModule", "SessionModule", "ToolRunModule")
ENGINEERING_SKILLS = {"dotnet-engineering", "cpp-engineering", "asset-engineering", "web-engineering"}
GUIDANCE_TOOLS = {"search_guidance", "guided_workflows", "read_guidance_section"}

REA_TOOLS = GUIDANCE_TOOLS | {"rea_inspect"}


def _projects(root):
    path = Path(root) / "peer-projects.json"
    return json.loads(path.read_bytes()) if path.exists() else {}


def project_id(root, cwd):
    """Look up the peer's identity without resolving a mapped drive to UNC."""
    return next((project["id"] for project in _projects(root).values()
                 if any(Path(item["path"]) == Path(cwd) for item in project["roots"])), None)


def _providers(root, method, params):
    path = Path(root) / "peer-providers.json"
    catalog = json.loads(path.read_bytes()) if path.exists() else dict(
        data=[dict(id="openai", name="OpenAI", canEdit=False, baseUrl=None, settings=dict(type="openai"))],
        defaultProviderId="openai", canChangeDefault=True)
    if method == "modelProvider/list":
        assert not params
        return catalog
    if method == "config/read":
        assert params == {"includeLayers": True}
        providers = {row["id"]: dict(name=row["name"], base_url=row["baseUrl"],
                                     wire_api="responses", requires_openai_auth=False,
                                     supports_websockets=False)
                     for row in catalog["data"] if row["canEdit"]}
        user = dict(type="user", file=str(Path(root) / "config.toml"), profile=None)
        return dict(layers=[dict(name=user, version="1", config=dict(model_providers=providers))])
    if method == "modelProvider/default/set":
        assert set(params) == {"providerId"}
        assert any(row["id"] == params["providerId"] for row in catalog["data"])
        catalog["defaultProviderId"] = params["providerId"]
    else:
        assert not params.get("filePath") and params["edits"]
        for edit in params["edits"]:
            key, provider = edit["keyPath"].split(".")
            assert key == "model_providers" and provider.startswith("agentapp_")
            assert edit["mergeStrategy"] == "replace"
            catalog["data"] = [row for row in catalog["data"] if row["id"] != provider]
            value = edit["value"]
            if value is None:
                continue
            # Neither secrets nor arbitrary extra settings belong in the public catalog.
            assert set(value) == {"name", "base_url", "wire_api", "requires_openai_auth", "supports_websockets"}
            assert value["name"] == provider and value["wire_api"] == "responses"
            assert value["requires_openai_auth"] is False and value["supports_websockets"] is False
            catalog["data"].append(dict(id=provider, name=value["name"], baseUrl=value["base_url"],
                                        canEdit=True, settings=dict(type="customGateway", auth=dict(mode="none"))))
    path.write_text(json.dumps(catalog), encoding="utf-8")
    return dict(status="ok", version="1", filePath=str(Path(root) / "config.toml"),
                overriddenMetadata=None)


def handle_project(root, req, send):
    """Shared App Server project and provider RPCs. The caller owns its native thread records."""
    method = req.get("method", "")
    params = req.get("params") or {}
    if method == "mcpServerStatus/list":
        assert isinstance(params["threadId"], str) and params["threadId"]
        assert params["serverName"] == "rea" and params["detail"] == "toolsAndAuthOnly"
        assert not params.get("cursor")
        tools = {name: {"name": name} for name in sorted(REA_TOOLS)}
        server = dict(name="rea", environmentId=None, runtimeStatus="connected", tools=tools, toolsError=None)
        send(id=req["id"], result=dict(data=[server], nextCursor=None))
        return True
    if method == "skills/extraRoots/set":
        expected = Path((Path(root) / "expected-skills-root").read_text(encoding="utf-8"))
        assert set(params) == {"extraRoots"}
        folder, = params["extraRoots"]
        assert Path(folder).is_absolute() and Path(folder).samefile(expected)
        assert all((expected / name / "SKILL.md").is_file() for name in ENGINEERING_SKILLS)
        send(id=req["id"], result={})
        return True
    if (method == "thread/list" and "projectId" in params and params["projectId"] is None
            and params.get("archived") is True and "includedThreadIds" not in params):
        # Imports scan the unassigned archive separately. Peers with archived
        # candidates handle this request first, just as for the native queue.
        assert Path(params["cwd"]).is_absolute() and params["modelProviders"] == []
        assert not {"ancestorThreadId", "searchTerm", "cursor"} & params.keys()
        send(id=req["id"], result=dict(data=[], nextCursor=None))
        return True
    if method == "thread/list" and set(params) - {"sourceKinds"} == {"modelProviders", "archived", "limit"}:
        provider, = params["modelProviders"]
        assert provider.startswith("agentapp_") and type(params["archived"]) is bool and params["limit"] == 1
        if "sourceKinds" in params:
            assert {"appServer", "vscode", "cli", "exec", "subAgent"} <= set(params["sourceKinds"])
        send(id=req["id"], result=dict(data=[], nextCursor=None))
        return True
    if method == "thread/loaded/list":
        assert set(params) <= {"cursor", "limit"} and not params.get("cursor")
        send(id=req["id"], result=dict(data=[], nextCursor=None))
        return True
    if method == "thread/goal/get":
        assert set(params) == {"threadId"} and isinstance(params["threadId"], str) and params["threadId"]
        send(id=req["id"], result={"goal": None})
        return True
    if method == "thread/queue/list":
        # Peers with queue mutations handle this method before calling us.
        assert params["threadId"] and not params.get("cursor")
        send(id=req["id"], result=dict(data=[], manualStart=False, nextCursor=None))
        return True
    if method in ("modelProvider/list", "modelProvider/default/set", "config/read", "config/batchWrite"):
        send(id=req["id"], result=_providers(root, method, params))
        return True
    if not method.startswith("project/"):
        return False
    records = _projects(root)
    change = None
    if method == "project/list":
        assert set(params) <= {"cursor", "limit", "sortKey", "sortDirection"}
        offset = int(params.get("cursor") or 0)
        limit = params.get("limit") or 100
        assert offset >= 0 and limit > 0
        rows = list(records.values())
        if params.get("sortDirection") == "desc":
            rows.reverse()
        end = offset + limit
        result = dict(data=rows[offset:end], nextCursor=str(end) if end < len(rows) else None)
    elif method in ("project/create", "project/import"):
        assert params["name"].strip() and params["idempotencyKey"].strip()
        assert params["roots"] and all(Path(r["path"]).is_absolute() for r in params["roots"])
        assert method == "project/import" or "threads" not in params
        key = str(uuid.uuid4())
        records[key] = dict(id=key, name=params["name"], roots=params["roots"],
                            metadata=params.get("metadata") or {}, createdAt=1, updatedAt=1, recencyAt=None)
        result, change = dict(project=records[key]), "created"
    else:
        assert method in ("project/read", "project/update", "project/delete"), method
        key = params["projectId"]
        if key not in records:
            send(id=req["id"], error=dict(code=-32602, message="Unknown project"))
            return True
        if method == "project/delete":
            del records[key]
            result, change = {}, "deleted"
        else:
            if method == "project/update":
                for field in ("name", "roots", "metadata"):
                    if params.get(field) is not None:
                        records[key][field] = params[field]
                records[key]["updatedAt"] += 1
                change = "updated"
            result = dict(project=records[key])
    if change:
        (Path(root) / "peer-projects.json").write_text(json.dumps(records), encoding="utf-8")
        send(method="project/changed", params=dict(projectId=key, changeType=change))
        for thread in params.get("threads") or []:
            send(method="thread/project/updated", params=dict(threadId=thread, projectId=key))
    send(id=req["id"], result=result)
    return True


def test_host(path):
    host = Path(path).resolve(strict=True)
    if host.stem != "AgentAppTestHost" or not host.is_file():
        raise ValueError("Offscreen tests require AgentAppTestHost")
    app = host.with_name("AgentApp" + host.suffix)
    if app.exists() and host.samefile(app):
        raise ValueError("The production launcher cannot be used as a test host")
    return host


def arguments():
    parser = argparse.ArgumentParser()
    for name in ("agent", "driver", "peer", "scratch"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--exe", type=Path)
    parser.add_argument("--mapped-root", type=Path)
    args = parser.parse_args()
    args.agent = test_host(args.agent)
    args.scratch.mkdir(parents=True, exist_ok=True)
    return args


def run(args, root, server=None, *, env=None, timeout=45, mcp_fixture=False, extra_views=()):
    """Run a single isolated launch. A second call with the same root tests cold startup."""
    root = Path(root).resolve(strict=True)
    agent = args.agent
    driver = Path(args.driver).resolve(strict=True)
    peer = Path(args.peer).resolve(strict=True)
    if peer.stem != "AgentExecutionProtocolHost":
        raise ValueError("Offscreen tests require the test protocol peer")
    profile = root / "profile"
    profile.mkdir(exist_ok=True)
    home = root / "home"
    home.mkdir(exist_ok=True)
    child = {k: v for k, v in os.environ.items() if k.upper() in {
        "SYSTEMROOT", "WINDIR", "SYSTEMDRIVE", "COMSPEC", "PATHEXT", "PROCESSOR_ARCHITECTURE",
        "PROGRAMFILES", "PROGRAMFILES(X86)", "PROGRAMW6432", "NUMBER_OF_PROCESSORS", "OS", "LANG"}}
    for key in ("HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "XDG_CONFIG_HOME",
                "XDG_DATA_HOME", "XDG_CACHE_HOME", "TMP", "TEMP", "TMPDIR"):
        child[key] = str(home)
    child.update({key: str(value) for key, value in (env or {}).items()})
    child.update(QT_QPA_PLATFORM="offscreen", QT_FORCE_STDERR_LOGGING="1",
                 AGENTAPP_DATA_DIR=str(profile), AGENT_FIXTURE_ROOT=str(root),
                 GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
                 HTTP_PROXY="http://127.0.0.1:9", HTTPS_PROXY="http://127.0.0.1:9", NO_PROXY="127.0.0.1")
    repo = Path(__file__).resolve().parents[2]
    if os.name == "nt" and repo not in agent.parents:
        # An isolated copy has no repository ancestors for runtime discovery.
        # This override is private to TestHost. Explicit missing-runtime and
        # mutable copy tests keep their own roots.
        child.setdefault("AGENTAPP_REA_ROOT", str(repo / "runtime/rea"))
    if server is None:
        for key in ("AGENTAPP_CODEX_EXE", "AGENT_PROTOCOL_SCRIPT", "AGENT_PROTOCOL_PYTHON"):
            child.pop(key, None)
        exe = agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
        if not args.exe or not exe.samefile(args.exe):
            raise ValueError("The real-client test must use the packaged app-server")
    else:
        (root / "expected-skills-root").write_text(str(agent.parent / "AgentSkills"), encoding="utf-8")
        child.update(AGENTAPP_CODEX_EXE=str(peer), AGENT_PROTOCOL_ROOT=str(root),
                     AGENT_PROTOCOL_PYTHON=sys.executable,
                     AGENT_PROTOCOL_SCRIPT=str(Path(server).resolve(strict=True)))
    with tempfile.TemporaryDirectory(dir=root, prefix="plugins-") as staging:
        for kind, names in (("Module", MODULES), ("View", ("SessionUI",))):
            target = Path(staging) / "Logic" / kind
            target.mkdir(parents=True)
            for name in names:
                source = agent.parent / "Logic" / kind / (name + driver.suffix)
                shutil.copy2(source, target)
        shutil.copy2(driver, Path(staging) / "Logic" / "View")
        for view in extra_views:
            shutil.copy2(view.resolve(strict=True), Path(staging) / "Logic" / "View")
        command = [agent, "--plugin-dir=" + staging]
        if mcp_fixture:
            command.append("--test-mcp-fixture")
        result = subprocess.run(command, cwd=root, env=child, timeout=timeout,
                                stdin=subprocess.DEVNULL, capture_output=True)
        if result.returncode:
            for stream in (result.stdout, result.stderr):
                sys.stderr.buffer.write(stream[-4096:])
            raise AssertionError(f"{driver.name} host exit {result.returncode}")
        return result
