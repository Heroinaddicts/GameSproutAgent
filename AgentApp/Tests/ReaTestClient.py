"""Exercise the installed MCP endpoint through REA's pinned client SDK."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess
import time

from DesktopFixture import REA_TOOLS


def registration(params, suite, root):
    assert "dynamicTools" not in params
    config = params["config"]
    if suite == "offline":
        assert "mcp_servers" not in config
        return None
    servers = config["mcp_servers"]
    assert set(servers) == {"rea"}
    server = servers["rea"]
    assert sorted(server["enabled_tools"]) == sorted(REA_TOOLS)
    assert server["enabled"] is True and server["required"] is False and server["env_vars"] == []
    package, node = Path(server["cwd"]), Path(server["command"])
    assert package.is_absolute() and package.is_dir() and not package.is_relative_to(root / "p")
    assert package.parts[-2:] == ("node_modules", "rea-agents")
    assert node.is_absolute() and node.stem == "node" and node.parent.samefile(package.parents[1])
    deployed = Path((root / "expected-skills-root").read_text(encoding="utf-8")).parent
    script = Path(server["args"][-1])
    assert script.is_absolute() and script.samefile(deployed / "AgentReaMcp/server.mjs")
    assert server["args"] == ["--permission", "--allow-fs-read=" + str(package), "--allow-fs-read=" + str(script),
                              "--no-addons", "--no-global-search-paths", "--disallow-code-generation-from-strings",
                              "--max-old-space-size=192", str(script)]
    env = server["env"]
    assert Path(env["PATH"]).samefile(node.parent)
    assert all(Path(env[key]).parent == package for key in
               ("HOME", "TMP", "TEMP", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "TMPDIR",
                "XDG_CONFIG_HOME", "XDG_CACHE_HOME"))
    assert env["AGENTAPP_REA_GRANT"] and env["AGENTAPP_REA_PIPE"]
    assert set(k for k in env if k.startswith("AGENTAPP_")) == {"AGENTAPP_REA_PIPE", "AGENTAPP_REA_GRANT"}
    assert server["omit_tools_from"] == ["deferred", "code_mode"]
    return server


@contextmanager
def client(root, server):
    if server is None:
        # No server is registered on this path. Ask the companion view to
        # exercise the exact same negative inputs through the preview API.
        def preview(args, *_, index=iter(range(256))):
            stem = root / ("preview-" + str(next(index)))
            temp = stem.with_suffix(".tmp")
            temp.write_text(json.dumps(args), encoding="ascii")
            temp.rename(stem.with_suffix(".in"))
            deadline = time.monotonic() + 30
            reply = stem.with_suffix(".out")
            while not reply.exists():
                if time.monotonic() >= deadline:
                    raise TimeoutError("missing preview callback")
                time.sleep(0.01)
            return json.loads(reply.read_bytes())
        yield [preview({})], preview
        return

    env = {key: value for key, value in os.environ.items() if key.upper() in
           {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE", "COMSPEC"}}
    with subprocess.Popen([server["command"], "--no-global-search-paths", Path(__file__).with_name("ReaSdkPeer.mjs")],
                          cwd=server["cwd"], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL) as peer:
        def exchange(request):
            peer.stdin.write(json.dumps(request).encode("ascii") + b"\n")
            peer.stdin.flush()
            line = peer.stdout.readline()
            assert line, "the SDK client disconnected"
            return json.loads(line)

        def invoke(args, thread, turn, key):
            result = exchange(dict(arguments=args, threadId=thread, sessionId=turn, callId=key))
            text, = result["content"]
            assert text["type"] == "text"
            body = json.loads(text["text"])
            assert isinstance(body, dict) and type(body["ok"]) is bool, key
            if body["ok"]:
                assert not result.get("isError") and result["structuredContent"] == body, key
            else:
                assert result["isError"] is True and "structuredContent" not in result, key
            return body

        try:
            response = exchange(server)
            assert not response.get("nextCursor")
            assert sorted(tool["name"] for tool in response["tools"]) == sorted(REA_TOOLS)
            inspect, = [tool for tool in response["tools"] if tool["name"] == "rea_inspect"]
            assert inspect["annotations"] == dict(readOnlyHint=True, destructiveHint=False, openWorldHint=False)
            yield [inspect], invoke
        finally:
            peer.stdin.close()
            peer.wait(timeout=10)
        assert peer.returncode == 0
