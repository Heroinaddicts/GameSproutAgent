"""Round-trip saved services through the desktop plugins and a private App Server peer."""
import json
import os
from pathlib import Path
import tempfile

from DesktopFixture import arguments, run


def verify(args, root):
    (root / "workspace").mkdir()
    profile = root / "profile"
    state = profile / "model-services.json"
    audit = root / "provider-audit.jsonl"
    marker = root / "model-pass"
    expected = []
    providers = {}

    def launch(phase, *requests):
        (root / "phase").write_text(phase, encoding="ascii")
        marker.unlink(missing_ok=True)
        result = run(args, root, Path(__file__).with_name("ModelSettingsServer.py"), env={
            "AGENT_MODEL_SETTINGS_PASS": phase,
            "OPENAI_API_KEY": "ambient-openai", "CODEX_API_KEY": "ambient-codex",
            "OPENAI_BASE_URL": "https://ignored.invalid/v1",
            "AGENTAPP_QWEN_BASE_URL": "https://ignored.invalid/v1",
            "AGENTAPP_QWEN_MODEL": "ignored-model",
        })
        if marker.read_text(encoding="ascii") != phase or (root / "provider-violation").exists():
            raise AssertionError(f"Desktop model check failed during {phase}")
        for data in (result.stdout, result.stderr):
            if b"isolated-model-fixture-key-" in data:
                raise AssertionError("A model credential reached a desktop log")
        for path in profile.rglob("*"):
            if not path.is_file() or (os.name != "nt" and path.name.startswith("model-credentials-")):
                continue
            if b"isolated-model-fixture-key-" in path.read_bytes():
                raise AssertionError("Unprotected model credential found in the profile")
        if (profile / "budget").exists() or (profile / "output").exists():
            raise AssertionError("Unexpected desktop relay or delivery state")
        expected.extend([[phase, method, name] for method, name in requests])
        rows = [json.loads(line) for line in audit.read_text(encoding="ascii").splitlines()] if audit.exists() else []
        if [row[:3] for row in rows] != expected:
            raise AssertionError(f"Unexpected provider selection or replay during {phase}")
        for _, _, name, provider in rows:
            if providers.setdefault(name, provider) != provider:
                raise AssertionError("A key change altered the native provider identity")
        if len(set(providers.values())) != len(providers):
            raise AssertionError("Providers with the same model slug were conflated")

    launch("seed")
    original = state.read_bytes()
    if os.name == "nt":
        insecure = json.loads(original)
        insecure["profiles"][0]["baseUrl"] = "http://fixture.invalid/openai/v1"
        credential = profile / insecure["credentialFile"]
        encrypted = credential.read_bytes()
        try:
            state.write_bytes(json.dumps(insecure).encode())
            credential.write_bytes((root / "http-credential").read_bytes())
            launch("invalid")
        finally:
            state.write_bytes(original)
            credential.write_bytes(encrypted)
    for field, value in (("baseUrl", "https://other.invalid/v1"), ("outputBudgetTokens", 20)):
        invalid = json.loads(original)
        invalid["profiles"][0][field] = value
        data = json.dumps(invalid).encode()
        try:
            state.write_bytes(data)
            launch("invalid")
            if state.read_bytes() != data:
                raise AssertionError("Invalid model settings were silently rewritten")
        finally:
            state.write_bytes(original)
    launch("cold", ("thread/start", "remote"), ("thread/resume", "remote"), ("thread/start", "local"))
    launch("rotated", ("thread/resume", "remote"))
    launch("cleared", ("thread/start", "local"), ("thread/start", "remote"))


if __name__ == "__main__":
    options = arguments()
    with tempfile.TemporaryDirectory(dir=options.scratch, prefix="model-") as scratch:
        verify(options, Path(scratch).resolve())
