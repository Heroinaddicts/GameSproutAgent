"""Drive fixed actor tool calls through the desktop; send Guardian reviews to real local Qwen."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit

from CheckLiveModel import connection, model_environment, wait_for_model
from TestModelFixture import write_model


def encode(value):
    return json.dumps(value, ensure_ascii=False).encode()


class Actor(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        if self.path != "/v1/responses":
            self.send_error(404)
            return
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        body = json.loads(raw)
        meta = body.get("client_metadata", {})
        if meta.get("x-openai-subagent") == "guardian":
            # The fixture supplies no review verdict. Only the original local model
            # endpoint can produce this response, which Codex must then interpret.
            target = self.server.upstream
            upstream = connection(target, timeout=100)
            try:
                upstream.request("POST", target.path.rstrip("/") + "/responses", raw, {"Content-Type": "application/json"})
                response = upstream.getresponse()
                self.reply(response.status, response.getheader("Content-Type"), response.read())
                self.server.reviews.append({"reviewer": meta["thread_id"], "parent": meta["x-codex-parent-thread-id"],
                                            "model": body["model"], "httpStatus": response.status})
            finally:
                upstream.close()
            return
        # Respond with one command per explicit fixture prompt, then a normal final message.
        users = [v for v in body["input"] if v.get("role") == "user"]
        prompt = json.dumps(users[-1]["content"]) if users else ""
        stage = next((name for name in ("AUTO", "FULL", "ASK") if name + ":" in prompt), None)
        tag = self.server.root.name
        if stage and stage not in self.server.sent:
            self.server.sent.add(stage)
            instructions = [json.dumps(message["content"]) for message in body["input"] if message.get("role") == "developer"]
            permissions = [value for value in instructions if "<permissions instructions>" in value]
            self.server.guidance[stage] = (permissions[-1] if permissions else "",
                                           sum(value.count("SBX_NONET_ACTIVE") for value in instructions))
            args = {"cmd": "Write-Output MODE-OK-" + tag if stage == "AUTO" else "cmake -P " + stage.lower() + ".cmake",
                    "workdir": str(self.server.root / "project")}
            if stage != "FULL":
                args.update(sandbox_permissions="require_escalated", justification="Test this explicitly selected approval mode.")
            item = {"type": "function_call", "name": "exec_command", "id": "fc_" + stage,
                    "call_id": "call_" + stage, "arguments": json.dumps(args)}
        else:
            item = {"type": "message", "role": "assistant", "id": "msg_" + uuid.uuid4().hex,
                    "content": [{"type": "output_text", "text": "Done.", "annotations": []}], "status": "completed"}
        response = {"id": "resp_" + uuid.uuid4().hex, "object": "response", "model": body["model"], "status": "completed",
                    "output": [], "usage": {"input_tokens": 20, "output_tokens": 20, "total_tokens": 40}}
        events = [("response.created", {"response": response}), ("response.output_item.done", {"output_index": 0, "item": item}),
                  ("response.completed", {"response": {**response, "output": [item]}})]
        data = b"".join(b"event: " + name.encode() + b"\ndata: " + encode({"type": name, **payload}) + b"\n\n"
                        for name, payload in events)
        self.reply(200, "text/event-stream", data)

    def reply(self, status, content_type, data):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def main(agent, driver, scratch):
    from TestPluginFixture import temporary_plugins

    root = scratch.resolve() / uuid.uuid4().hex[:10]
    project, output = root / "project", root / "output"
    project.mkdir(parents=True)
    output.mkdir()
    print("Approval mode fixture:", root, flush=True)
    for name in ("full", "ask"):
        (project / (name + ".cmake")).write_text(
            f'file(WRITE "${{CMAKE_CURRENT_LIST_DIR}}/../output/{name}.txt" "{root.name}")\n', encoding="utf-8")
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent / "Logic", plugins / "Logic",
                    ignore=shutil.ignore_patterns("*.pdb", "*.lib", "*.exp"))
    shutil.copy2(driver, plugins / "Logic" / "View")
    upstream_env = model_environment()
    wait_for_model(upstream_env)
    with ThreadingHTTPServer(("127.0.0.1", 0), Actor) as server:
        server.upstream = urlsplit(upstream_env["AGENT_TEST_LIVE_BASE_URL"])
        server.root, server.sent, server.reviews, server.guidance = root, set(), [], {}
        threading.Thread(target=server.serve_forever, daemon=True).start()
        write_model(root / "profile", f"http://127.0.0.1:{server.server_port}/v1", upstream_env["AGENT_TEST_LIVE_MODEL"])
        env = {**upstream_env, "AGENT_TEST_LIVE_MODES": str(root), "AGENTAPP_DATA_DIR": str(root / "profile")}
        proc = subprocess.run([str(agent), "--plugin-dir=" + str(plugins)], env=env,
                              capture_output=True, timeout=220)
        logs = proc.stdout + b"\n" + proc.stderr
        (root / "desktop.log").write_bytes(logs)
        if proc.returncode or b"Verified live approval modes" not in logs:
            raise RuntimeError(logs.decode(errors="replace"))
        restored = subprocess.run([str(agent), "--plugin-dir=" + str(plugins)],
                                  env={**env, "AGENT_TEST_LIVE_MODES_RESTORE": "1"}, capture_output=True, timeout=30)
        restore_log = restored.stdout + b"\n" + restored.stderr
        (root / "restore.log").write_bytes(restore_log)
        if restored.returncode or b"Verified restored approval modes" not in restore_log:
            raise RuntimeError(restore_log.decode(errors="replace"))
        (root / "review-requests.json").write_bytes(encode(server.reviews))
        server.shutdown()
        result = json.loads((root / "results.json").read_bytes())
        assert server.sent == {"AUTO", "FULL", "ASK"} and server.reviews
        for stage, (policy, build_contexts) in server.guidance.items():
            assert build_contexts == 1, f"Missing or repeated build guidance in {stage} turn"
            sandbox = "danger-full-access" if stage == "FULL" else "workspace-write"
            assert sandbox in policy, f"Wrong effective permissions in {stage} model input"
            assert ("require_escalated" in policy) == (stage != "FULL"), f"Wrong escalation guidance in {stage} turn"
        assert all(r["httpStatus"] == 200 and r["model"] == env["AGENT_TEST_LIVE_MODEL"]
                   and r["parent"] == result["thread"] and r["reviewer"] != r["parent"] for r in server.reviews)
        print("Verified three modes on", result["thread"], "with", len(server.reviews), "local Guardian request(s)")


if __name__ == "__main__":
    main(*(Path(path) for path in sys.argv[1:]))
