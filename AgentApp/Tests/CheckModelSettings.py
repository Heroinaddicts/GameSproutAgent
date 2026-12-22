"""Round-trip saved services through the desktop plugins and a private App Server peer."""
import hashlib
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
    catalog_path = root / "peer-providers.json"
    catalog_audit = root / "catalog-audit.jsonl"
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
        operations = [op for tag, op in map(json.loads, catalog_audit.read_text(encoding="ascii").splitlines())
                      if tag == phase]
        if phase != "invalid" and (not operations or operations[0] != "modelProvider/list"
                                   or operations[-1] != "modelProvider/list"):
            raise AssertionError("Missing native catalog lookup or write confirmation")
        if phase == "seed" and "config/batchWrite" not in operations:
            raise AssertionError("Native provider records were not registered")
        if phase in {"register-failure", "register-drift", "cleanup-drift"}:
            assert operations == ["modelProvider/list"] * 2 + ["config/batchWrite", "modelProvider/list"]
        elif phase != "seed" and "config/batchWrite" in operations:
            raise AssertionError("An unchanged or conflicting native provider was overwritten")
        if phase == "inspect-failure":
            assert operations == ["modelProvider/list"] * 3
        if phase.startswith("lookup-"):
            assert operations == ["modelProvider/list"] * 2
        if phase != "seed" and operations.count("modelProvider/default/set") != int(phase in {"rotated", "reject"}):
            raise AssertionError("Unexpected native default change")
        catalog = json.loads(catalog_path.read_bytes())
        if b"isolated-model-fixture-key-" in catalog_path.read_bytes():
            raise AssertionError("A model credential reached the public provider catalog")
        if not any(row["id"] == "openai" for row in catalog["data"]):
            raise AssertionError("The native provider list lost an unrelated provider")
        if providers:
            target = "remote" if phase in {"cold", "native"} else "local"
            if catalog["defaultProviderId"] != ("openai" if phase == "locked" else providers[target]):
                raise AssertionError("Native and desktop defaults disagree")

    launch("seed")
    catalog = json.loads(catalog_path.read_bytes())
    assert sorted(row["baseUrl"] for row in catalog["data"] if row["id"] != "openai") == [
        "http://127.0.0.1:8082/v1", "https://fixture.invalid/openai/v1"]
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
    launch("cold", ("thread/start", "remote"), ("thread/resume", "remote"),
           ("thread/start", "local"), ("thread/resume", "local"))
    assert not (root / "catalog-queries").exists(), "A private bearer was bypassed during catalog lookup"
    launch("rotated", ("thread/resume", "remote"))
    launch("cleared", ("thread/start", "local"), ("thread/start", "remote"))
    if (root / "catalog-queries").read_text(encoding="ascii").splitlines() != [
            "remote-first", "remote-last", "local-only", "default-capabilities"]:
        raise AssertionError("Unexpected model discovery requests or default-provider capability scope")
    catalog = json.loads(catalog_path.read_bytes())
    # A local selection request must not override a verified native choice on restart.
    saved = state.read_bytes()
    launch("reject")
    assert state.read_bytes() == saved, "Rejected settings replaced the previous local selection"
    for phase in ("inspect-failure", "register-failure", "register-drift",
                  "lookup-address", "lookup-auth", "lookup-duplicate", "lookup-missing"):
        launch(phase)
        assert state.read_bytes() == saved and json.loads(catalog_path.read_bytes()) == catalog
    extended = json.loads(saved)
    retained = {}
    protected = json.loads(catalog_path.read_bytes())
    for key in ("busy", "past", "other"):
        url = f"https://{key}.invalid/v1"
        provider = "agentapp_" + hashlib.sha256(json.dumps([key, url], separators=(",", ":")).encode()).hexdigest()
        retained[key] = provider
        extended["profiles"].append(dict(extended["profiles"][-1], id=key, name=key, baseUrl=url))
        protected["data"].append(dict(id=provider, name=provider, baseUrl=url, canEdit=True,
                                      settings=dict(type="customGateway", auth=dict(mode="none"))))
    (root / "retain.json").write_text(json.dumps(retained), encoding="ascii")
    state.write_bytes(json.dumps(extended).encode())
    catalog_path.write_bytes(json.dumps(protected).encode())
    launch("retained")
    assert json.loads(catalog_path.read_bytes()) == protected and json.loads(state.read_bytes()) == json.loads(saved)
    state.write_bytes(json.dumps(extended).encode())
    launch("cleanup-drift")
    assert json.loads(catalog_path.read_bytes()) == catalog and json.loads(state.read_bytes()) == json.loads(saved)
    state.write_bytes(saved)
    catalog_path.write_bytes(json.dumps(dict(catalog, defaultProviderId="openai", canChangeDefault=False)).encode())
    launch("locked", ("thread/start", "local"), ("thread/start", "remote"))
    catalog_path.write_bytes(json.dumps(dict(catalog, defaultProviderId=providers["remote"])).encode())
    launch("native", ("thread/start", "remote"), ("thread/start", "local"))
    if state.read_bytes() != saved:
        raise AssertionError("A native default change rewrote the local provider definitions")
    remote = next(row for row in catalog["data"] if row["id"] == providers["remote"])
    remote["settings"]["auth"] = {"mode": "environmentVariable", "envKey": "OPENAI_API_KEY"}
    conflict = json.dumps(catalog).encode()
    catalog_path.write_bytes(conflict)
    launch("conflict", ("thread/start", "local"))
    if catalog_path.read_bytes() != conflict:
        raise AssertionError("The client replaced a conflicting native credential source")


if __name__ == "__main__":
    options = arguments()
    with tempfile.TemporaryDirectory(dir=options.scratch, prefix="model-") as scratch:
        verify(options, Path(scratch).resolve())
