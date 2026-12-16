"""Resolve the live desktop fixture's upstream before starting an actor proxy or Qt."""
import http.client
import json
import os
import re
import time
from urllib.parse import urlsplit

from TestModelFixture import write_model


LOCAL_ENDPOINT = re.compile(r"(?i:http://(?:127\.0\.0\.1|localhost|\[::1\])):(8081|8082)/v1/?")


def model_environment(profile=None):
    env = dict(os.environ)
    env.pop("AGENTAPP_CODEX_EXE", None)
    env.pop("AGENTAPP_QWEN_BASE_URL", None)
    env.pop("AGENTAPP_QWEN_MODEL", None)
    base = env.setdefault("AGENT_TEST_LIVE_BASE_URL", "http://127.0.0.1:8082/v1")
    local = LOCAL_ENDPOINT.fullmatch(base)
    basalt = local and local[1] == "8082"
    env.setdefault("AGENT_TEST_LIVE_MODEL", "qwen3.8-flash-next-basalt" if basalt else "qwen3.8-flash-next")
    if profile is not None:
        write_model(profile, base, env["AGENT_TEST_LIVE_MODEL"])
    return env


def connection(url, timeout):
    if url.scheme not in ("http", "https") or not url.hostname or url.query or url.fragment:
        raise ValueError("Invalid AGENT_TEST_LIVE_BASE_URL")
    client = http.client.HTTPSConnection if url.scheme == "https" else http.client.HTTPConnection
    return client(url.hostname, url.port, timeout=timeout)


def wait_for_model(env):
    base = env["AGENT_TEST_LIVE_BASE_URL"]
    url = urlsplit(base)
    local = LOCAL_ENDPOINT.fullmatch(base)
    path = "/health" if local else url.path.rstrip("/") + "/models"
    model = env["AGENT_TEST_LIVE_MODEL"]
    deadline = time.monotonic() + int(env.get("AGENT_LAB_WAIT_READY", "20"))
    while True:
        client = connection(url, timeout=3)
        try:
            client.request("GET", path)
            response = client.getresponse()
            # A custom Responses endpoint can omit the model catalog.
            if not local and response.status in (404, 405, 501):
                return
            if response.status == 200:
                body = json.loads(response.read())
                if isinstance(body, dict):
                    if local and body.get("loaded") is True:
                        return
                    if not local:
                        models = body.get("data")
                        if isinstance(models, list) and any(
                            isinstance(row, dict) and row.get("id") == model for row in models
                        ):
                            return
        except (OSError, http.client.HTTPException, ValueError):
            pass
        finally:
            client.close()
        if time.monotonic() >= deadline:
            host = url.netloc.rsplit("@", 1)[-1]
            raise RuntimeError(f"{model} was not ready at {host}{path}")
        time.sleep(3)
