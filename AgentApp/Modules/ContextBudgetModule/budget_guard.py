"""Private desktop Responses relay. Only the configured upstream can receive requests."""
import http.client
import json
import os
from pathlib import Path
import secrets
import select
import socket
import subprocess
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit


def encode(obj):
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode()


write_lock = threading.Lock()


def event(**fields):
    with write_lock:
        print(json.dumps(fields, ensure_ascii=True, separators=(",", ":")), flush=True)


def connection(url, timeout=40):
    cls = http.client.HTTPSConnection if url.scheme == "https" else http.client.HTTPConnection
    return cls(url.hostname, url.port, timeout=timeout)


def shorten_tools(items, limit):
    """Preserve every user message and tool identity. Shorten only actual tool output text."""
    changes = 0
    marker = "\n[项目工具输出因上下文预算截断，可按文件和行号再次读取]\n"
    def shorten(text):
        nonlocal changes
        if not isinstance(text, str) or len(text) <= limit:
            return text
        changes += 1
        return text[:limit * 3 // 4] + marker + text[-limit // 4:]
    for item in items if isinstance(items, list) else []:
        if item.get("type") not in ("function_call_output", "custom_tool_call_output"):
            continue
        out = item.get("output")
        if isinstance(out, str):
            item["output"] = shorten(out)
        elif isinstance(out, list):
            for part in out:
                if isinstance(part, dict) and part.get("type") in ("text", "input_text", "output_text"):
                    part["text"] = shorten(part.get("text"))
    return changes


class Counter:
    def __init__(self, url, profile):
        self.url, self.profile = url, profile
        self.local = url.hostname in ("127.0.0.1", "localhost", "::1") and url.port == 8081
        self.worker = None
        self.lock = threading.Lock()

    def count(self, req, authorization=None):
        if not self.local:
            client = connection(self.url)
            try:
                body = {key: req[key] for key in ("model","instructions","input","tools","tool_choice","reasoning","text")
                        if key in req}
                headers = {"Content-Type":"application/json"}
                if authorization:
                    headers["Authorization"] = authorization
                client.request("POST", self.url.path.rstrip("/") + "/responses/input_tokens", encode(body), headers)
                response = client.getresponse()
                if response.status != 200:
                    raise ValueError("模型端未提供 Responses 输入计数服务")
                n = json.loads(response.read())["input_tokens"]
            finally:
                client.close()
        else:
            with self.lock:
                if not self.worker or self.worker.poll() is not None:
                    if self.profile is None:
                        raise ValueError("未找到本机 Strata 配置，可设置 AGENTAPP_STRATA_PROFILE")
                    cfg = json.loads(self.profile.read_text(encoding="utf-8-sig"))
                    directory = Path(__file__).resolve().parent
                    if os.name == "nt":
                        linux_profile = subprocess.check_output(["wsl", "-d", "Strata-Ubuntu", "--exec",
                            "wslpath", "-a", str(self.profile)], text=True, encoding="utf-8",
                            creationflags=subprocess.CREATE_NO_WINDOW).strip()
                        args = ["wsl", "-d", "Strata-Ubuntu", "-u", "root", "--cd", str(directory),
                            "--exec", cfg["cwd"] + "/python/bin/python3", "-u", "strata_count.py", linux_profile]
                    else:
                        args = [cfg["cwd"] + "/python/bin/python3", "-u", str(directory / "strata_count.py"),
                                str(self.profile)]
                    self.worker = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                        creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
                self.worker.stdin.write(encode(req) + b"\n")
                self.worker.stdin.flush()
                line = self.worker.stdout.readline()
                if not line:
                    raise ValueError("Strata 分词进程已退出，请检查模型配置和分词器")
                data = json.loads(line)
                if "error" in data:
                    raise ValueError(data["error"])
                n = data["input_tokens"]
        if isinstance(n, bool) or not isinstance(n, int) or n < 0:
            raise ValueError("分词器返回了无效的输入 token 数")
        return n

    def close(self):
        if self.worker and self.worker.poll() is None:
            self.worker.stdin.close()
            try:
                self.worker.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.worker.terminate()


class Handler(BaseHTTPRequestHandler):
    # Close each completed downstream request so EOF also terminates the SSE body.
    protocol_version = "HTTP/1.0"

    def log_message(self, *args):
        pass

    def fail(self, status, message):
        body = encode({"error":{"message":message, "type":"invalid_request_error", "code":"budget_guard"}})
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        s = self.server
        if self.path != s.route + "/responses":
            return self.fail(404, "未知请求路径")
        try:
            size = int(self.headers.get("Content-Length", "-1"))
            if not 0 < size <= 32 * 1024 * 1024 or self.headers.get("Content-Encoding", "identity") != "identity":
                return self.fail(413, "模型请求超过传输上限，或使用了不支持的内容编码")
            policy = json.loads(s.policy.read_text(encoding="utf-8-sig"))["sessions"]
            req = json.loads(self.rfile.read(size))
            if not isinstance(req, dict):
                return self.fail(400, "请求格式无效")
            thread = self.headers.get("thread-id") or self.headers.get("session-id")
            owner = thread
            meta = req.get("client_metadata")
            guardian = (self.headers.get("x-openai-subagent") == "guardian"
                        or isinstance(meta, dict) and meta.get("x-openai-subagent") == "guardian")
            if guardian:
                owner = self.headers.get("x-codex-parent-thread-id")
                if (not thread or not owner or thread == owner or self.headers.get("session-id") != owner
                        or self.headers.get("x-openai-subagent") != "guardian"
                        or not isinstance(meta, dict) or meta.get("thread_id") != thread
                        or meta.get("x-openai-subagent") != "guardian" or meta.get("x-codex-parent-thread-id") != owner):
                    return self.fail(409, "自动审批请求缺少一致的父会话标识")
            binding = next(((sid, row) for sid, row in policy.items() if owner and row.get("thread") == owner), None)
            if not binding:
                return self.fail(409, "无法将推理请求绑定到已打开的会话")
            sid, row = binding
            if guardian and (not row.get("reviewerModel") or row["reviewerModel"] != req.get("model")):
                return self.fail(409, "此回合未启用该模型的自动审批")
            self.receipt = secrets.token_hex(8)
            target = row["target"]
            if target not in (0,8192,16384,32768,65536,131072):
                return self.fail(400, "会话目标档位无效")
            if target == 0:
                report = {"kind":"checked"}
                event(kind="checked", session=sid, requestId=self.receipt, input=0, reserve=0, effective=0,
                      rejected=False, decision="服务默认窗口")
                return self.forward(sid, req)
            if req.get("previous_response_id") or req.get("conversation"):
                raise ValueError("无法计量服务端外置历史，请使用完整的本地会话输入")
            capacity = 131072
            if s.counter.local:
                client = connection(s.upstream, timeout=5)
                try:
                    client.request("GET", "/health")
                    capacity = int(json.loads(client.getresponse().read())["max_context"])
                    if capacity < 1:
                        raise ValueError("Strata 返回的上下文窗口无效")
                finally:
                    client.close()
            effective = min(target, capacity)
            reserve = min(4096, effective // 4)
            if not (req.get("reasoning") or {}).get("effort"):
                req["reasoning"] = {**(req.get("reasoning") or {}), "effort":"none"}
            count = s.counter.count(req, self.headers.get("Authorization"))
            shortened = 0
            for limit in (max(512, effective // 8), 160):
                if count + reserve + 8 <= effective:
                    break
                n = shorten_tools(req.get("input"), limit)
                if n:
                    shortened += n
                    count = s.counter.count(req, self.headers.get("Authorization"))
            report = {"session":sid, "requestId":self.receipt, "input":count, "reserve":reserve, "effective":effective, "capacity":capacity,
                      "trimmed":shortened, "kind":"checked"}
            if count + reserve + 8 > effective:
                reason = f"超出输入预算：输入 {count}，输出预留 {reserve}，窗口 {effective}"
                event(**report, rejected=True, decision=reason)
                return self.fail(400, reason)
            requested = req.get("max_output_tokens")
            req["max_output_tokens"] = min(requested,reserve) if isinstance(requested,int) and requested>0 else reserve
            decision = f"已截断工具输出并重新计数（{shortened} 处）" if shortened else "已按完整请求计数"
            event(**report, rejected=False, decision=decision)
            ready, _, _ = select.select([self.connection], [], [], 0)
            if ready and not self.connection.recv(1, socket.MSG_PEEK):
                return
            self.forward(sid, req)
        except (BrokenPipeError, ConnectionResetError):
            return
        except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError, http.client.HTTPException) as exc:
            if "sid" in locals() and "report" not in locals():
                event(kind="error", session=sid, requestId=self.receipt, decision=f"输入计数失败：{exc}")
            if not getattr(self, "upstream_started", False):
                self.fail(400, str(exc))

    def forward(self, sid, req):
        s = self.server
        upstream = connection(s.upstream, timeout=600)
        done = threading.Event()
        def cancel_on_disconnect(upstream_socket):
            while not done.wait(.2):
                try:
                    readable, _, _ = select.select([self.connection], [], [], 0)
                    if not readable or self.connection.recv(1, socket.MSG_PEEK):
                        continue
                except (ConnectionResetError, ConnectionAbortedError):
                    # A client that closes with unread SSE data can send RST instead of FIN.
                    pass
                except OSError:
                    return
                try:
                    upstream_socket.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass  # The request can finish while the watcher detects the disconnect.
                return
        try:
            headers = {"Content-Type":"application/json", "Accept":self.headers.get("Accept","text/event-stream")}
            for name in ("thread-id", "session-id", "x-codex-turn-metadata", "authorization"):
                if name in self.headers:
                    headers[name] = self.headers[name]
            upstream.request("POST", s.upstream.path.rstrip("/") + "/responses", encode(req), headers)
            # HTTPResponse may retain the only live fd after getresponse() handles
            # "Connection: close". Hold a duplicated descriptor until the request ends.
            sock = upstream.sock
            cancel_socket = socket.socket(sock.family, sock.type, sock.proto, fileno=socket.dup(sock.fileno()))
            threading.Thread(target=cancel_on_disconnect, args=(cancel_socket,), daemon=True).start()
            response = upstream.getresponse()
            self.send_response(response.status)
            content_type = response.getheader("Content-Type", "application/json")
            self.send_header("Content-Type", content_type)
            self.end_headers()
            self.upstream_started = True
            if "text/event-stream" in content_type.lower():
                while line := response.readline():
                    if line.startswith(b"data:") and b'"usage"' in line:
                        try:
                            record = json.loads(line[5:])
                            if record.get("type") in ("response.completed", "response.incomplete"):
                                self.usage(sid, record.get("response", {}))
                        except (ValueError, TypeError):
                            pass
                    self.wfile.write(line)
                    self.wfile.flush()
            else:
                body = response.read()
                self.wfile.write(body)
                if response.status == 200:
                    self.usage(sid, json.loads(body))
        finally:
            done.set()
            if "cancel_socket" in locals():
                cancel_socket.close()
            upstream.close()

    def usage(self, sid, response):
        usage = response.get("usage") or {}
        if "input_tokens" in usage and "output_tokens" in usage:
            details = response.get("incomplete_details") or {}
            event(kind="usage",session=sid,requestId=self.receipt,input=usage["input_tokens"],output=usage["output_tokens"],
                  capped=details.get("reason") == "max_output_tokens")


def main():
    os.environ["WSL_UTF8"] = "1"
    policy = Path(sys.argv[1])
    url = urlsplit(os.environ.get("AGENTAPP_QWEN_BASE_URL", "http://127.0.0.1:8081/v1"))
    if url.scheme not in ("http","https") or not url.hostname or url.query or url.fragment:
        raise ValueError("AGENTAPP_QWEN_BASE_URL 格式无效")
    profile = os.environ.get("AGENTAPP_STRATA_PROFILE")
    if not profile:
        profile = next((p / "runtime/strata/qwen-local.json" for p in Path(__file__).resolve().parents
                        if (p / "runtime/strata/qwen-local.json").is_file()), None)
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        server.route = "/" + secrets.token_hex(24) + "/v1"
        server.policy, server.upstream = policy, url
        server.counter = Counter(url, Path(profile) if profile else None)
        event(kind="ready",endpoint=f"http://127.0.0.1:{server.server_port}{server.route}")
        # Parent exits or its pipe closes (including crashes): stop this private relay.
        def lifetime():
            sys.stdin.buffer.read()
            server.shutdown()
        threading.Thread(target=lifetime,daemon=True).start()
        try:
            server.serve_forever(poll_interval=.1)
        finally:
            server.counter.close()


if __name__ == "__main__":
    main()
