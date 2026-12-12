"""Verify the desktop's public budget snapshot and persisted usage after estimated admission."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

# The Qt driver invokes the request client with -I. Load its helpers from the test directory.
if sys.flags.isolated:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from CheckModelSettingsRelay import desktop_fixture, request
from OptionalRemoteCountTests import upstream


def desktop_turn(root, command, env):
    env["AGENT_TEST_MODEL_RELAY_PHASE"] = "optional-count"
    with (root / "desktop.log").open("wb") as log:
        result = subprocess.run(command, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=25)
    assert result.returncode == 0, (result.returncode, root / "desktop.log")
    assert (root / "guard-audit-ready").exists() and not (root / "blocked-upstream.txt").exists()


def saved_usage(profile, actual):
    states = json.loads((profile / "budget/sessions.json").read_bytes())["agents"]
    binding = states["optional-session"]
    usage = binding["usage"]
    assert binding["target"] == 0 and usage["effectiveWindow"] == 131072, usage
    assert usage["requests"] == 1 and not usage["rejected"], usage
    assert usage["countMode"] == "actual" and usage["countedMode"] == "estimate", usage
    assert usage["counted"] > 0 and usage["counted"] != actual["input_tokens"], usage
    assert (usage["input"], usage["output"]) == (actual["input_tokens"], actual["output_tokens"]), usage
    return usage


def main(agent, driver, scratch):
    scratch.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="usage-", dir=scratch))
    print(f"Optional count desktop evidence: {root}", flush=True)
    actual = {"input_tokens": 613, "output_tokens": 17}
    reply = {"id": "settings-response", "status": "completed", "output": [], "usage": actual}
    missing = {"error": {"type": "not_found_error", "message": "Unknown endpoint: /v1/responses/input_tokens"}}
    def respond(body):
        if {"role": "user", "content": "Fail without usage."} in body["input"]:
            return {"id": "settings-response", "status": "failed", "output": [],
                    "error": {"message": "Fixture failure without usage"}}
        return reply

    with upstream(root, "remote", 404, missing, response_body=respond) as server:
        profile, command, env = desktop_fixture(agent, driver, root, [server.server_port])
        settings = {"version": 2, "defaultId": "selected", "profiles": [
            {"id": "selected", "name": "Optional count fixture", "baseUrl": server.url,
             "model": "optional-count-model", "contextWindow": 131072}]}
        (profile / "model-services.json").write_text(json.dumps(settings), encoding="utf-8")
        desktop_turn(root, command, env)
        assert [(r["path"], r["status"]) for r in server.records] == [
            ("/v1/responses/input_tokens", 404), ("/v1/responses", 200)], root
        assert server.records[-1]["body"]["max_output_tokens"] == 4096
        saved_usage(profile, actual)

        failed = root / "failed"
        failed.mkdir()
        profile, command, env = desktop_fixture(agent, driver, failed, [server.server_port])
        (profile / "model-services.json").write_text(json.dumps(settings), encoding="utf-8")
        env["AGENT_TEST_MODEL_RELAY_DRIVER"] = str(Path(__file__).resolve())
        env["AGENT_TEST_FAILED_USAGE"] = "1"
        desktop_turn(failed, command, env)
        usage = json.loads((profile / "budget/sessions.json").read_bytes())["agents"]["optional-session"]["usage"]
        assert usage["requests"] == 2 and usage["countMode"] == "estimate" and usage["estimateSource"] == "local", usage
        assert "output" not in usage and usage["previousReported"] == {"input": 613, "output": 17}, usage


def fine_prompt():
    return "Retain every entry.\n" + "第七项测量值 5371 +/- 11 cm。\n" * 5600


def fine_count(agent, driver, scratch):
    from DeepSeekFineCountTests import FINE_PATH, MODEL, ORIGIN, mock_service

    scratch.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="fine-usage-", dir=scratch))
    print(f"Fine count desktop evidence: {root}", flush=True)
    with mock_service(root) as (peer, server):
        profile, command, env = desktop_fixture(agent, driver, root, [server.server_port])
        # The existing guard-only audit hook rejects DNS and connections outside the fixture port.
        # Preserve the original HTTPS authority for the receiver and map the physical socket before DNS.
        with (root / "sitecustomize.py").open("a", encoding="utf-8") as hook:
            hook.write(f'''
if Path(sys.argv[0]).name == "budget_guard.py":
    import http.client
    import socket
    class FixtureHTTPSConnection(http.client.HTTPConnection):
        default_port = 443
        def connect(self):
            if (self.host, self.port) != ("api.deepseek.com", 443) or self._tunnel_host:
                raise ConnectionRefusedError("Unexpected logical destination")
            self.sock = socket.create_connection(("127.0.0.1", {server.server_port}), self.timeout)
            with Path(__file__).with_name("mapped-sockets.txt").open("a", encoding="utf-8") as log:
                log.write(f"{{self.host}}:{{self.port}} -> {{self.sock.getpeername()}}\\n")
    http.client.HTTPSConnection = FixtureHTTPSConnection
    Path(__file__).with_name("fine-transport-ready").touch()
''')
        key_name = "AGENT_TEST_FINE_COUNT_KEY"
        env[key_name] = peer.api_key
        env["AGENT_TEST_MODEL_RELAY_DRIVER"] = str(Path(__file__).resolve())
        settings = {"version": 1, "defaultId": "selected", "profiles": [
            {"id": "selected", "name": "Fine count fixture", "baseUrl": ORIGIN, "model": MODEL,
             "contextWindow": 131072, "apiKeyEnv": key_name, "outputBudgetTokens": 4096}]}
        (profile / "model-services.json").write_text(json.dumps(settings), encoding="utf-8")
        actual = {"input_tokens": 613, "output_tokens": 17}
        peer.response_body = {"id": "settings-response", "status": "completed", "output": [], "usage": actual}
        desktop_turn(root, command, env)
        mapped = (root / "mapped-sockets.txt").read_text(encoding="utf-8").splitlines()
        assert set(mapped) == {f"api.deepseek.com:443 -> ('127.0.0.1', {server.server_port})"}, mapped
        assert [r["logical_url"] for r in peer.records] == ["https://api.deepseek.com" + FINE_PATH, ORIGIN + "/responses"]
        fine, sent = peer.records
        assert all(r["auth_matches"] and r["authorization_count"] == 1 and r["api_key_count"] == 0 for r in peer.records)
        assert sent["body"]["model"] == MODEL and sent["body"]["max_output_tokens"] == 4096
        assert {"role": "user", "content": fine_prompt()} in sent["body"]["input"]
        usage = saved_usage(profile, actual)
        assert usage["estimateSource"] == "service" and "同服务估算" in usage["decision"], usage
        assert fine["response"]["input_tokens"] < usage["counted"] <= 131072 - sent["body"]["max_output_tokens"], usage


if __name__ == "__main__":
    if sys.argv[1:2] == ["--request"] and os.environ.get("AGENT_TEST_FAILED_USAGE"):
        assert request(*sys.argv[2:])["status"] == "completed"
        failed = request(*sys.argv[2:], prompt="Fail without usage.")
        assert failed["status"] == "failed" and "usage" not in failed, failed
    elif sys.argv[1:2] == ["--request"]:
        if not Path("fine-transport-ready").is_file():
            raise RuntimeError("The private relay did not install the loopback transport")
        request(*sys.argv[2:], prompt=fine_prompt())
    elif sys.argv[-1:] == ["--fine"]:
        fine_count(*(Path(arg).resolve() for arg in sys.argv[1:-1]))
    else:
        main(*(Path(arg).resolve() for arg in sys.argv[1:]))
