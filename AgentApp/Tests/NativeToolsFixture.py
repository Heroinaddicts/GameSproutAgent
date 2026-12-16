"""Native app-server boundary. Use real host definitions and the deployed relay policy."""
import importlib.util
import json
from pathlib import Path
import sys
import uuid


def actor_for(profile, params):
    sessions = json.loads((profile/"sessions.json").read_bytes())["sessions"]
    if "threadId" in params:
        bound = [s["id"] for s in sessions if s.get("threadId") == params["threadId"]]
        if bound:
            actor, = bound
            return actor
        # A clean restart can precede the fixture's session index save.
        return params["threadId"].removeprefix("thread-").split("-")[0]
    projects = json.loads((profile/"projects.json").read_bytes())["projects"]
    roots = [Path(r).resolve() for r in params["runtimeWorkspaceRoots"]]
    assert roots[0] == Path(params["cwd"]).resolve()
    project, = [p for p in projects if roots[0].is_relative_to(Path(p["path"]).resolve())]
    matches = [s for s in sessions if s["projectId"] == project["id"] and
               [Path(project["path"],d).resolve() for d in s.get("relativeDirectories") or ["."]] == roots]
    if not matches and not any(s["projectId"] == project["id"] for s in sessions):
        return str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), project["id"]))
    if len(matches) > 1:
        # Coordinator and component may share a directory, but not a role.
        component = "persistent component session" in params["developerInstructions"]
        matches = [s for s in matches if bool(s.get("parentSessionId")) == component]
    actor, = [s["id"] for s in matches]
    return actor


def catalog(params):
    assert not any(k.startswith("mcp_servers.") for k in params["config"])
    functions = params["dynamicTools"]
    table = {t["name"]: t for t in functions}
    assert len(table) == len(functions)
    assert {"read_file", "create_file", "ticket_build", "delegate_tasks", "collaboration_request"} <= table.keys()
    assert all(t["type"] == "function" and not t.get("namespace") and t["inputSchema"] and
               not t["name"].startswith("mcp__") for t in functions)
    return table


def native_item(call, name, arguments, text, ok=True, namespace=None):
    return dict(type="dynamicToolCall", id=call, namespace=namespace, tool=name, arguments=arguments,
                status="completed" if ok else "failed", success=ok, durationMs=1,
                contentItems=[dict(type="inputText", text=text)])


def projected_menu(profile, thread, definitions, turn=None):
    budget = profile/"budget"
    registry = json.loads((budget/"sessions.json").read_bytes())
    actor, = [key for key, a in registry["agents"].items() if a.get("thread") == thread]
    agent = registry["agents"][actor]
    facts = dict(agent["pinnedContext"])
    assert facts["session_id"] == actor
    if "guard_fixture" not in sys.modules:
        spec = importlib.util.spec_from_file_location("guard_fixture", budget/"budget_guard.py")
        module = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = module
        spec.loader.exec_module(module)
    guard = sys.modules["guard_fixture"]
    facts.update(agent_role=agent["role"], agent_id=actor)
    direct = guard.session_workflow(profile, facts, facts["project_id"], actor, thread) if facts.get("session_work") else None
    req = dict(input=[], tools=[dict(type="function", name=name, parameters=t["inputSchema"],
                                     description=t["description"]) for name,t in definitions.items()])
    facts = guard.bind_session_tools(req, facts, registry["projectSessions"], direct)
    if facts.get("verificationOnly"):
        if facts.get("isolated_work_order"):
            work_context = guard.sibling("ticket_context").work_context
            state, _ = work_context(profile, facts, thread, turn, None)
            assert state and state["ticket"]["phase"] in ("starting", "running"), (actor, thread, turn)
            guard.validated_summary(state["workflow"], state["ticket"]["revision"])
            facts["work_state"] = state
            if state["ticket"]["kind"] == "execute":
                guard.workflow_menu(req, state["workflow"], state["activity"].get("lookup_control"))
        guard.verification_menu(req, facts)
    return {t["name"]: dict(definitions[t["name"]], inputSchema=t["parameters"]) for t in req["tools"]}
