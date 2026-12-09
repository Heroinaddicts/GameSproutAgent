"""Drive the desktop's connection button against a private Responses model catalog."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
import threading


class Catalog(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        authenticated = self.headers.get_all("Authorization", []) == ["Bearer " + self.server.expected_key]
        self.server.receipts.append({"method": self.command, "path": self.path, "authenticated": authenticated})
        status = 200 if authenticated else 401
        if self.path != "/selected/v1/models":
            status = 404
        data = json.dumps({"data": [{"id": "fixture-model"}]} if status == 200 else {}).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def check_logs(run, key, output):
    patterns = [key.encode(codec) for codec in ("utf-8", "utf-16-le", "utf-16-be")]
    if any(pattern in output for pattern in patterns):
        raise AssertionError("The desktop or CMake printed the direct API key")
    logs = list(run.rglob("*.log"))
    for log in logs:
        data = log.read_bytes()
        if any(pattern in data for pattern in patterns):
            raise AssertionError(f"The direct API key appeared in {log.relative_to(run)}")
    return logs


def main(agent, driver, scratch, cmake):
    scratch.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix="connection-", dir=scratch))
    with ThreadingHTTPServer(("127.0.0.1", 0), Catalog) as server:
        server.expected_key = "fixture-button-" + secrets.token_hex(24)
        server.receipts = []
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            # Only the test driver reads this value and types it into the actual password field.
            env = dict(os.environ, AGENT_MODEL_FIXTURE_URL=f"http://127.0.0.1:{server.server_port}/selected/v1",
                       AGENT_MODEL_BUTTON_FIXTURE_TOKEN=server.expected_key)
            command = [cmake, f"-Dagent={agent}", f"-Ddriver={driver}", f"-Dscratch={run}", "-Dconnection_only=ON",
                       "-P", str(Path(__file__).with_name("CheckModelSettings.cmake"))]
            try:
                process = subprocess.run(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=40)
            except subprocess.TimeoutExpired as exc:
                check_logs(run, server.expected_key, exc.output or b"")
                raise
            # Check the child's output before forwarding any of it to the CTest log, including on failure.
            logs = check_logs(run, server.expected_key, process.stdout)
            sys.stdout.buffer.write(process.stdout)
            process.check_returncode()
            assert any(log.name == "connection.log" for log in logs), "Missing desktop connection log"
            assert server.receipts == [{"method": "GET", "path": "/selected/v1/models", "authenticated": True}], server.receipts
            print(json.dumps({"port": server.server_port, "requests": server.receipts, "logs_checked": len(logs)}), flush=True)
        finally:
            server.shutdown()


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:5]))
