"""Test static Web checks and REA's isolated local module resolver on synthetic inputs."""
import argparse
from contextlib import chdir
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
from unittest.mock import Mock


def check_web_scratch(scripts, root):
    """Real Windows delete locks, with a deterministic release at the first backoff."""
    def imported(path):
        spec = importlib.util.spec_from_file_location(path.stem, path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    skill = imported(scripts / "rea_web.py")
    skill.backend = imported(scripts.parents[1] / "dotnet-engineering/scripts/backend.py")
    skill.web = imported(scripts / "web.py")
    assert skill.wabt() == scripts.parents[2] / "EngineeringTools/wabt/bin"
    skill.time = Mock()
    with skill.scratch(root) as work:
        lock = (work / "locked.dat").open("xb")
        skill.time.sleep.side_effect = lambda delay: lock.close()
    assert lock.closed and not work.exists()
    skill.time.sleep.assert_called_once()

    # A persistent lock must surface as a failure, never as a valid analysis.
    skill.time = Mock()
    lock = None
    try:
        with skill.scratch(root) as work:
            lock = (work / "locked.dat").open("xb")
    except skill.Refused as exc:
        assert 0 < skill.time.sleep.call_count <= 8 and str(work) not in str(exc)
    else:
        raise AssertionError("Permanent cleanup failure was suppressed")
    finally:
        if lock:
            lock.close()
    assert work.parent == root and work.name.startswith("web-rea-")
    shutil.rmtree(work)


def completeness():
    fields="scripts network_requests console_events websocket_connections websocket_frames webmcp_tools timeline_events total"
    return dict(status="complete_within_window",conditions=["complete_within_window"],policy_filtered_sections=[],
                attach_limited_sections=[],truncated_sections=[],unavailable_sections=[],excluded=[],
                dropped_events={k:0 for k in fields.split()})


def inspection(title):
    origin="https://fixture.invalid"
    now="2026-01-01T00:00:00.000Z"
    window=dict(coverage_started_at=now, prior_activity_available=False)
    return dict(inspection=dict(
        browser=dict(product="Fixture", protocol_version="1", revision="1", user_agent="Fixture", js_version="1"),
        target=dict(target_id="fixture",type="page",title=title,url=origin+"/",origin=origin,attached=None),
        capture_window=dict(started_at=now,ended_at=now,observation_ms=0),completeness=completeness(),
        frames=[],dom=dict(total_nodes=0,node_value_length_unit="utf16-code-units",nodes=[]),
        accessibility=dict(total_nodes=0,text_capture=dict(status="not_approved",retained_bytes=0,excluded_fields=0),nodes=[]),
        scripts=dict(total=0,items=[]),resources=[],network=dict(requests=[],websocket_connections=[],**window),
        console=dict(events=[],**window),workers=[],metadata=dict(responses=[],dom_urls=[],agent_hints=[],excluded_dom_urls=0,headers_allowlisted=True),
        storage=dict(origin=origin,usage_bytes=None,quota_bytes=None,local_storage_keys=[],session_storage_keys=[],
                     indexed_db_names=[],cache_names=[],content_fingerprints=[],fingerprint_algorithm="sha256",
                     fingerprints_complete=False,values_redacted=True),limitations=["Synthetic fixture"]))


def manifest(data):
    source=dict(kind="page-script",script_key="fixture",frame_id=None,is_module=True,language="JavaScript",source_map_url="source.map")
    content=dict(state="exported",relative_path="entry.js",layout="url-path",layout_reason=None,
                 sha256=hashlib.sha256(data).hexdigest(),bytes=len(data),media_type="text/javascript",redacted=False,
                 representation="debugger-source-utf8")
    return dict(capture_path=None,capture_sha256=None,capture_kind="page-inspection",source_evidence_id=None,
                capture_completeness=completeness(),output_directory="fixture",analysis_input=None,
                scripts=[dict(source=source,url="https://fixture.invalid/entry.js",content=content)], limitations=["Synthetic fixture"])


def exercise(app, root):
    scripts = app.parent / "AgentSkills/web-engineering/scripts"
    project, home = root / "project space", root / "home"
    project.mkdir()
    home.mkdir()
    with chdir(project):
        check_web_scratch(scripts, home)
    assert not list(home.iterdir())
    env = {key: value for key, value in os.environ.items() if key.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
    env.update({key: str(home) for key in ("TEMP", "TMP", "USERPROFILE", "HOME", "APPDATA", "LOCALAPPDATA")})
    env.update(PATH=str(project), NODE_OPTIONS="--require=absent", NODE_PATH=str(project),
               REA_WABT_BIN_DIRECTORY=str(project), REA_MCP_TOOL_FAMILIES="absent",
               REA_BROWSER_EXECUTABLE=str(project / "absent.exe"), REA_BROWSER_NO_SANDBOX="true",
               PLAYWRIGHT_BROWSERS_PATH=str(project), CHROME_USER_DATA_DIR=str(project))

    def write(path, value):
        file = project / path
        file.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(value, bytes):
            file.write_bytes(value)
        else:
            file.write_text(value if isinstance(value, str) else json.dumps(value), encoding="utf8")

    def snapshot():
        return {p.relative_to(project): p.read_bytes() if p.is_file() else None for p in project.rglob("*")}

    def check(operation, *args, code=0, directory=scripts):
        before = snapshot()
        script = "web.py" if args[0] == "ts-project" else "rea_web.py"
        p = subprocess.run([sys.executable, "-I", "-B", "-S", directory / script, *args],
                           cwd=project, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=90)
        assert p.returncode == code and not p.stderr, (args[0], p.returncode, p.stderr[:300], p.stdout[:450])
        body = json.loads(p.stdout)
        assert body["ok"] is (code == 0), body
        if operation:
            assert body["operation"] == operation and body["limitations"] >= 0, body
        assert len(p.stdout) <= 2048 and all(s not in str(body) for s in
            (str(project), str(app.parent), "fixture.invalid", "NeverRun", "127.0.0.1", "privateMarker", "TypeError"))
        assert snapshot() == before, "Static inspection wrote into the selected project"
        assert not list(home.iterdir()), "Temporary analysis state was retained"
        print(args[0], p.returncode, flush=True)
        return body

    write("src/tsconfig.json", dict(compilerOptions=dict(strict=True, module="ESNext", target="ES2020", skipLibCheck=True),
                                    include=["*.ts"]))
    write("src/model.ts", "export const label = 'title';")
    write("src/index.ts", "import {label} from './model'; const value:string = label; throw Error('NeverRun');")
    cfg = ("ts-project", "src/tsconfig.json")
    ts = check(None, *cfg)
    assert ts["noEmit"] and ts["files"] == 2 and ts["count"] == 0 and ts["version"] == "5.9.3"
    write("src/model.ts", "export const label = 1;")
    failure = check(None, *cfg, code=1)["diagnostics"]
    assert len(failure) == 1 and failure[0]["code"] == "TS2322" and failure[0]["file"] == "index.ts", failure
    assert failure[0]["line"] == 1 and failure[0]["column"] > 0
    write("src/tsconfig.json", dict(compilerOptions=dict(strict=True, module="CommonJS", target="ES2020",
                                                        resolveJsonModule=True, esModuleInterop=True, skipLibCheck=True),
                                    include=["*.ts"]))
    write("src/model.ts", "import config from './data/ui.json'; export const label = config.title;")
    write("src/data/ui.json", {"title": "label"})
    assert check(None, *cfg)["count"] == 0
    write("src/data/ui.json", {"title": 42})
    assert [i["code"] for i in check(None, *cfg, code=1)["diagnostics"]] == ["TS2322"]
    write("src/tsconfig.json", dict(compilerOptions=dict(plugins=[dict(name="NeverRun")])))
    assert check(None, *cfg, code=2)["diagnostic"]

    first = bytes.fromhex("0061736d010000000105016000017f03020100070501016600000a06010400412a0b")
    second = bytes.fromhex("0061736d010000000105016000017e03020100070501016600000a06010400422a0b")
    write("one.wasm", first)
    write("two.wasm", second)
    wasm = check("inspect_wasm_artifact", "wasm", "one.wasm")
    assert wasm["validation"] == "valid" and wasm["exports"] == 1 and wasm["interface"] == "complete"
    assert wasm["network_fetch"] == wasm["runtime_execution"] == "not-performed"
    delta = check("compare_wasm_interfaces", "interfaces", "one.wasm", "two.wasm", "--scope", "exports")
    assert delta["scope"] == "exports" and delta["summary"]["changed"] == 1
    assert delta["coverage"] == "complete-within-inputs" and delta["summary"]["unknown"] == 0
    write("bad.wasm", b"invalid")
    assert check(None, "wasm", "bad.wasm", code=1)["diagnostic"]

    source = "export function data() { return { count: 1 }; }\nthrow Error('NeverRun');"
    write("left/main.js", source)
    write("right/main.js", source.replace("count", "more"))
    graph = check("analyze_javascript_application", "app", "left", "--source", "main.js")
    assert graph["selected"] == 1 and graph["nodes"] and graph["edges"]
    # A single Electron entry encoded as a two-Pickle ASAR, without installing or running Electron.
    entry = (b"import { BrowserWindow } from 'electron'; const win = new BrowserWindow("
             b"{width:600, webPreferences:{sandbox:true}});throw Error('NeverRun');")
    header = json.dumps({"files": {"main.mjs": {"size": len(entry), "offset": "0"}}}).encode()
    padded = header + bytes(-len(header) % 4)
    prefix = struct.pack("<IIII", 4, len(padded) + 8, len(padded) + 4, len(header))
    write("app.asar", prefix + padded + entry)
    electron = check("analyze_javascript_application", "app", "app.asar", "--source", "main.mjs")
    assert electron["windows"] == 1 and electron["selected"] == 1, electron
    sides = ("left", "right", "--source", "main.js")
    delta = check("compare_application_versions", "versions", *sides)
    assert delta["summary"]["changed"] > 0
    shapes = check("compare_javascript_export_shapes", "exports", *sides, "--module", "main.js", "--export", "data")
    assert shapes["coverage"] == "partial" and shapes["summary"]["unknown"] > 0
    reference = check("compare_source_to_bundle", "source", "left", "--source", "main.js", "--reference", "left/main.js")
    assert reference["reference"] == reference["coverage"] == "partial" and reference["summary"]["unchanged"] == 1
    (root / "outside.js").write_text(source, encoding="utf8")
    assert check(None, "app", "left", "--source", "../../outside.js", code=1)["diagnostic"]

    code = b"export const start = key => import(key);"
    write("export/files/entry.js", code)
    write("export/manifest.json", manifest(code))
    write("source.map", dict(version=3, file="entry.js", sources=["demo.ts"], names=[], mappings="AAAA",
                             sourcesContent=["const x=1;"]))
    script = ("export/manifest.json", "--index", "0")
    location = check("trace_web_source_location", "location", *script, "--line", "1", "--column", "0",
                     "--map", "source.map", "--url", "https://fixture.invalid/source.map")
    assert location["matches"] == [dict(state="mapped", line=1, column=0)]
    assert location["execution"] == location["authenticity"] == "unknown"
    # Only the skill files, deliberately missing Chromium. Never edit the shared package.
    bare = root / "bare/AgentSkills"
    for name in ("web-engineering/scripts/web.py", "web-engineering/scripts/rea_web.py",
                 "dotnet-engineering/scripts/dotnet.py", "dotnet-engineering/scripts/backend.py",
                 "dotnet-engineering/scripts/ReaRuntime.def"):
        (bare / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(app.parent / "AgentSkills" / name, bare / name)
    bare_scripts = bare / "web-engineering/scripts"
    trace = check("trace_web_module_imports", "imports", *script, directory=bare_scripts)
    assert trace["total"] == 1 and trace["imports"][0]["state"] == "unknown"
    assert trace["engine"] is None and trace["requests"] == {"fulfilled": 0, "blocked": 0}
    assert trace["basis"] == "reported-source-url" and trace["map_sha256"] is None
    write("export/files/entry.js", b"changed")
    assert check(None, "imports", *script, code=1)["diagnostic"]
    literal = (b"import './other.js';\nimport 'mapped';\nimport 'privateMarker';\n"
               b"import('./other.js?privateMarker=1');\nimport(key);\nthrow Error('NeverRun');")
    mapping = b'{"imports":{"mapped":"./mapped.js?privateMarker=2"}}'
    write("import-map.json", mapping)
    write("export/files/entry.js", literal)
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as trap:
        trap.bind(("127.0.0.1", 0))
        trap.listen()
        base = f"http://127.0.0.1:{trap.getsockname()[1]}"
        exported = manifest(literal)
        exported["scripts"][0]["url"] = base + "/reported/entry.js"
        for index, suffix in enumerate(("/src/other.js", "/maps/mapped.js?privateMarker=2",
                                        "/maps/mapped.js?privateMarker=3", "/reported/other.js"), 1):
            candidate = manifest(b"throw Error('NeverRun');")["scripts"][0]
            candidate["source"]["script_key"] = f"candidate-{index}"
            candidate["content"]["relative_path"] = f"candidate-{index}.js"
            candidate["url"] = base + suffix
            exported["scripts"].append(candidate)
        write("export/manifest.json", exported)
        # Same import and manifest, with no caller override or import map.
        reported = check("trace_web_module_imports", "imports", *script)
        assert reported["basis"] == "reported-source-url" and reported["map_sha256"] is None
        assert reported["engine"] == dict(id="chromium-native-module-resolver", version="159.0.8154.6")
        assert reported["requests"] == dict(fulfilled=2, blocked=0)
        relative = reported["imports"][0]
        assert relative["kind"] == "static-import" and relative["state"] == "resolved"
        assert relative["execution"] == "unknown" and relative["matched"] == 1
        assert relative["candidates"] == [dict(index=4, match="exact-reported-url")]
        assert reported["imports"][1]["state"] == "rejected"
        print("Reported URL resolver", json.dumps(reported), flush=True)
        options = (*script, "--importer-url", base + "/src/entry.js", "--import-map-path", "import-map.json",
                   "--import-map-base-url", base + "/maps/config.json")
        assert "Chromium" in check(None, "imports", *options, code=1, directory=bare_scripts)["diagnostic"]
        assert check(None, "imports", *options[:-2], code=1)["diagnostic"]
        trace = check("trace_web_module_imports", "imports", *options)
        assert not select.select([trap], [], [], 0)[0], "A browser request reached the loopback origin"
    assert trace["basis"] == "caller-selected" and trace["map_sha256"] == hashlib.sha256(mapping).hexdigest()
    assert trace["engine"] == dict(id="chromium-native-module-resolver", version="159.0.8154.6")
    assert trace["requests"] == dict(fulfilled=2, blocked=0) and trace["parser"] == "parsed"
    items = trace["imports"]
    assert [i["state"] for i in items] == ["resolved", "resolved", "rejected", "resolved", "unknown"]
    assert [i["kind"] for i in items] == 3 * ["static-import"] + 2 * ["dynamic-import"]
    assert [i["line"] for i in items] == list(range(1, 6)) and all(i["execution"] == "unknown" for i in items)
    assert [i["matched"] for i in items] == [1, 1, 0, 0, 0]
    for index in (1, 2):
        assert items[index - 1]["candidates"] == [dict(index=index, match="exact-reported-url")]
    print("Local resolver", json.dumps(trace), flush=True)
    write("before.json", inspection("One"))
    write("after.json", inspection("Two"))
    compared = check("compare_web_captures", "captures", "before.json", "after.json")
    assert compared["status"] == "unknown" and compared["dimensions"]["scripts"] == "unchanged"
    assert not list(home.iterdir())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as folder:
        exercise(args.app, Path(folder))
