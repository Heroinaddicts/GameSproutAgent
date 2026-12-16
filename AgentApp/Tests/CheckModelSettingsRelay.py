"""Load persisted model settings in the desktop and exercise its deployed budget relay."""
import http.client
import json
import os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
from urllib.parse import urlsplit

LEGACY_KEY = "fixture-settings-key"
DIRECT_KEY = "fixture-direct-settings-key"
PAIRED_KEY = "fixture-paired-settings-key"
SHARED_MODEL = "settings-saved-direct-model"
PROMPT = "Check the selected model service."
SESSION_REPLIES = {"chosen": "Answer from the selected service.", "paired": "Answer from the paired service."}
SESSION_ORDER = ("chosen", "paired", "chosen", "paired")


class Backend(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        authorization = self.headers.get_all("Authorization", [])
        authenticated = authorization == self.server.expected_authorization
        self.server.receipts.append({
            "path": self.path, "model": body.get("model"),
            "input": body.get("input"), "max_output_tokens": body.get("max_output_tokens"),
            "authorization_count": len(authorization), "auth_matches": authenticated,
        })
        if not authenticated:
            status, response = 401, {"error": "Unexpected fixture authentication"}
        elif self.path == self.server.prefix + "/responses/input_tokens":
            status, response = 200, {"input_tokens": getattr(self.server, "input_tokens", 71)}
        elif self.path == self.server.prefix + "/responses":
            status, response = 200, {"id": "settings-response", "status": "completed", "output": [],
                                     "usage": {"input_tokens": getattr(self.server, "input_tokens", 71), "output_tokens": 1}}
            if response_output := getattr(self.server, "response_output", None):
                response["output"] = response_output(body)
            elif reply := getattr(self.server, "reply_text", ""):
                response["output"].append({"type": "message", "role": "assistant", "status": "completed",
                                           "content": [{"type": "output_text", "text": reply}]})
        else:
            status, response = 404, {"error": "Unexpected endpoint"}
        data = json.dumps(response).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def request(endpoint, model, thread_id="settings-thread", prompt=PROMPT, tools=None):
    url = urlsplit(endpoint)
    assert url.scheme == "http" and url.hostname == "127.0.0.1" and url.port not in (None, 0, 8081, 8082), url
    conn = http.client.HTTPConnection(url.hostname, url.port, timeout=10)
    try:
        body = {"model": model, "input": prompt}
        if tools is not None:
            body["tools"] = tools
        conn.request("POST", url.path + "/responses", json.dumps(body),
                     {"Content-Type": "application/json", "thread-id": thread_id})
        response = conn.getresponse()
        data = json.load(response)
        assert response.status == 200 and data.get("id") == "settings-response", (response.status, data)
        return data
    finally:
        conn.close()


def session_requests(endpoint, model):
    replies = []
    for turn, profile_id in enumerate(SESSION_ORDER, 1):
        thread_id = f"settings-thread-{profile_id}"
        response = request(endpoint, model, thread_id, f"{PROMPT} Turn {turn}.")
        message, = response["output"]
        content, = message["content"]
        assert message["role"] == "assistant" and content["type"] == "output_text", (turn, message)
        replies.append({"turn": turn, "thread": thread_id, "text": content["text"]})
        Path("session-client.json").write_text(json.dumps(replies, indent=2), encoding="utf-8")
        assert content["text"] == SESSION_REPLIES[profile_id], (turn, replies[-1])


def check_pair(receipts, prefix, model, prompt, authorization_count):
    assert [r["path"] for r in receipts] == [prefix + "/responses/input_tokens", prefix + "/responses"], receipts
    counted, forwarded = receipts
    assert counted["model"] == forwarded["model"] == model, receipts
    assert counted["input"] == forwarded["input"], receipts
    assert {"role": "user", "content": prompt} in forwarded["input"], receipts
    assert all(r["auth_matches"] and r["authorization_count"] == authorization_count for r in receipts), receipts


def desktop_fixture(agent, driver, root, ports):
    # The same script runs as a standalone request client under python -I.
    from TestPluginFixture import temporary_plugins

    profile = root / "profile"
    profile.mkdir()
    plugins = temporary_plugins(root)
    modules = plugins / "Logic/Module"
    views = plugins / "Logic/View"
    modules.mkdir(parents=True)
    views.mkdir()
    for name in ("ProjectModule", "ContextBudgetModule"):
        source, = (path for path in (agent.parent / "Logic/Module").glob(name + ".*")
                   if path.suffix.lower() in {".dll", ".so", ".dylib"})
        shutil.copy2(source, modules)
    shutil.copy2(driver, views)

    # If startup falls back to a built-in provider, catch it before DNS lookup or connect.
    (root / "sitecustomize.py").write_text(f'''import sys
from pathlib import Path

def only_fixture(event, args):
    if event == "socket.getaddrinfo":
        host, port = args[:2]
    elif event == "socket.connect":
        host, port = args[1][:2]
    else:
        return
    if host != "127.0.0.1" or port not in {list(ports)!r}:
        Path(__file__).with_name("blocked-upstream.txt").write_text(f"{{host}}:{{port}}")
        raise ConnectionRefusedError("Model settings fixture accepts its temporary upstream only")

if Path(sys.argv[0]).name == "budget_guard.py":
    sys.addaudithook(only_fixture)
    Path(__file__).with_name("guard-audit-ready").touch()
''', encoding="utf-8")
    env = {**os.environ, "AGENTAPP_DATA_DIR": str(profile), "AGENTAPP_PYTHON": sys.executable,
           "AGENT_TEST_MODEL_RELAY_DRIVER": str(Path(__file__).resolve()), "QT_QPA_PLATFORM": "offscreen",
           "PYTHONPATH": str(root), "PYTHONDONTWRITEBYTECODE": "1"}
    for name in ("AGENTAPP_QWEN_BASE_URL", "AGENTAPP_QWEN_MODEL", "AGENTAPP_RELAY_API_KEY", "AGENT_TEST_MODEL_SETTINGS_KEY",
                 "AGENTAPP_RELAY_AUTH_MODE", "AGENTAPP_RELAY_CONTEXT_WINDOW", "AGENT_TEST_PAIRED_MODEL_KEY"):
        env.pop(name, None)
    return profile, [str(agent), f"--plugin-dir={plugins}"], env


def run(agent, driver, root, backend, alternate, sessions=False):
    profile, command, env = desktop_fixture(agent, driver, root, (backend.server_port, alternate.server_port))
    base = f"http://127.0.0.1:{backend.server_port}"
    model = "settings-relay-fixture"
    settings = {"version": 1, "defaultId": "chosen", "profiles": [
        {"id": "unused", "name": "Unused", "baseUrl": base + "/unused/v1", "model": "unused-model"},
        {"id": "chosen", "name": "Selected", "baseUrl": base + "/selected/v1", "model": model,
         "apiKeyEnv": "AGENT_TEST_MODEL_SETTINGS_KEY", "contextWindow": 8192},
    ]}
    if sessions:
        settings["profiles"].append({"id": "paired", "name": "Paired",
                                     "baseUrl": f"http://127.0.0.1:{alternate.server_port}{alternate.prefix}",
                                     "model": SHARED_MODEL, "apiKeyEnv": "AGENT_TEST_PAIRED_MODEL_KEY",
                                     "contextWindow": 12288})
    settings_path = profile / "model-services.json"
    settings_path.write_text(json.dumps(settings), encoding="utf-8")
    print("Model settings relay fixture:", root, flush=True)
    saved_settings = None
    for phase in (("legacy", "sessions") if sessions else ("legacy", "saved-direct", "override-url")):
        child_env = {**env, "AGENT_TEST_MODEL_RELAY_PHASE": phase}
        expected_model = SHARED_MODEL
        receiving = backend
        if phase == "legacy":
            child_env["AGENT_TEST_MODEL_SETTINGS_KEY"] = LEGACY_KEY
            if sessions:
                child_env["AGENT_TEST_PAIRED_MODEL_KEY"] = PAIRED_KEY
            receiving.expected_authorization = ["Bearer " + LEGACY_KEY]
            expected_model = model
        elif phase == "saved-direct":
            receiving.expected_authorization = ["Bearer " + DIRECT_KEY]
        elif phase == "sessions":
            backend.expected_authorization = ["Bearer " + DIRECT_KEY]
            alternate.expected_authorization = ["Bearer " + PAIRED_KEY]
            backend.reply_text, alternate.reply_text = SESSION_REPLIES["chosen"], SESSION_REPLIES["paired"]
        else:
            receiving = alternate
            child_env["AGENTAPP_QWEN_BASE_URL"] = f"http://127.0.0.1:{alternate.server_port}{alternate.prefix}"
            expected_model = "qwen3.8-flash-next"  # Existing URL-only override on a nonstandard endpoint.
        before = len(receiving.receipts)
        total_before = len(backend.receipts) + len(alternate.receipts)
        alternate_before = len(alternate.receipts)
        audit = root / "guard-audit-ready"
        audit.unlink(missing_ok=True)
        log = root / f"desktop-{phase}.log"
        with log.open("wb") as output:
            result = subprocess.run(command, cwd=root, env=child_env, stdout=output,
                                    stderr=subprocess.STDOUT, timeout=35)
        receipts = receiving.receipts[before:]
        if phase == "sessions":
            by_profile = {"chosen": receipts, "paired": alternate.receipts[alternate_before:]}
            receipt_text = json.dumps(by_profile, indent=2)
        else:
            receipt_text = json.dumps(receipts, indent=2)
        output = log.read_bytes()
        for key in (DIRECT_KEY, LEGACY_KEY, PAIRED_KEY):
            if key in receipt_text or any(key.encode(codec) in output for codec in ("utf-8", "utf-16-le", "utf-16-be")):
                raise AssertionError(f"A fixture key appeared in request data or the desktop log in {phase}")
        (root / f"upstream-{phase}.json").write_text(receipt_text, encoding="utf-8")
        if result.returncode:
            raise AssertionError(f"Desktop exit {result.returncode} in {phase} at {root}\n"
                                 + output.decode("utf-8", errors="replace")[-2500:])
        assert audit.is_file() and not (root / "blocked-upstream.txt").exists(), (phase, root)
        if phase == "sessions":
            for profile_id, server, reserved in (("chosen", backend, 2048), ("paired", alternate, 3072)):
                rows = by_profile[profile_id]
                turns = [i for i, selected in enumerate(SESSION_ORDER, 1) if selected == profile_id]
                assert len(rows) == 2 * len(turns), (profile_id, len(rows), turns)
                for index, turn in enumerate(turns):
                    pair = rows[2 * index:2 * index + 2]
                    check_pair(pair, server.prefix, SHARED_MODEL, f"{PROMPT} Turn {turn}.", 1)
                    assert pair[1]["max_output_tokens"] == reserved, (profile_id, turn, pair[1])
            replies = json.loads((root / "session-client.json").read_text(encoding="utf-8"))
            assert len(replies) == len(SESSION_ORDER), replies
            assert settings_path.read_bytes() == saved_settings, "Bindings rewrote the saved selection"
            continue
        assert len(backend.receipts) + len(alternate.receipts) == total_before + 2, phase
        check_pair(receipts, receiving.prefix, expected_model, PROMPT, 0 if phase == "override-url" else 1)
        if phase != "override-url":
            # Saved context window 8192 limits the 16384 reader target and reserves a quarter for output.
            assert receipts[1]["max_output_tokens"] == 2048, (phase, receipts)
        if phase == "legacy":
            saved_settings = settings_path.read_bytes()
            metadata = json.loads(saved_settings)
            assert metadata["version"] == 2 and metadata["defaultId"] == "chosen"
            assert (profile / metadata["credentialFile"]).is_file()
            assert all(key.encode() not in saved_settings for key in (DIRECT_KEY, LEGACY_KEY, PAIRED_KEY))
        else:
            assert settings_path.read_bytes() == saved_settings, f"{phase} rewrote the saved selection"
    if sessions:
        print("Verified four alternating thread replies, with authenticated counting and inference on both origins.")
    else:
        print("Verified v1 environment key, saved direct key after restart, and anonymous URL override on both requests.")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--request"]:
        request(*sys.argv[2:])
        sys.exit(0)
    if sys.argv[1:2] == ["--session-requests"]:
        session_requests(*sys.argv[2:])
        sys.exit(0)
    sessions = sys.argv[-1:] == ["--sessions"]
    agent, driver, scratch = (Path(arg).resolve() for arg in (sys.argv[1:-1] if sessions else sys.argv[1:]))
    scratch.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="relay-", dir=scratch))
    with ThreadingHTTPServer(("127.0.0.1", 0), Backend) as backend, ThreadingHTTPServer(("127.0.0.1", 0), Backend) as alternate:
        workers = []
        for server, prefix in ((backend, "/selected/v1"), (alternate, "/alternate/v1")):
            assert server.server_port not in (8081, 8082)
            server.prefix, server.receipts, server.expected_authorization = prefix, [], []
            thread = threading.Thread(target=server.serve_forever)
            thread.start()
            workers.append(thread)
        try:
            run(agent, driver, root, backend, alternate, sessions)
        finally:
            backend.shutdown()
            alternate.shutdown()
            for thread in workers:
                thread.join()
