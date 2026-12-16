"""Exercise a normal desktop build with an uncached crate from a loopback-only sparse registry."""
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Registry(BaseHTTPRequestHandler):
    def do_GET(self):
        payload = self.server.files.get(self.path)
        if payload is None:
            self.send_error(404)
            return
        self.server.hits.append({"timeMs": time.time_ns() // 1_000_000, "path": self.path})
        self.send_response(200)
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def log_message(self, *args):
        pass


def write_project(root, registry):
    project = root / "dependency"
    src, conf = project / "src", project / ".cargo"
    src.mkdir(parents=True)
    conf.mkdir()
    crate_name = "fixture" + root.name
    archive = io.BytesIO()
    with tarfile.open(fileobj=archive, mode="w:gz") as package:
        for path, content in {
            "Cargo.toml": f'[package]\nname="{crate_name}"\nversion="1.0.0"\nedition="2021"\n',
            "src/lib.rs": 'pub fn prefix() -> &\'static str { "RUST-NATIVE-" }',
        }.items():
            data = content.encode()
            info = tarfile.TarInfo(f"{crate_name}-1.0.0/{path}")
            info.size = len(data)
            package.addfile(info, io.BytesIO(data))
    payload = archive.getvalue()
    checksum = hashlib.sha256(payload).hexdigest()
    url = f"http://127.0.0.1:{registry.server_port}"
    crate_path = f"/api/{crate_name}/1.0.0/download"
    registry.files = {
        "/config.json": json.dumps({"dl": url + "/api/{crate}/{version}/download"}).encode(),
        "/fi/xt/" + crate_name: (json.dumps({"name": crate_name, "vers": "1.0.0", "deps": [], "features": {},
                                              "cksum": checksum, "yanked": False}) + "\n").encode(),
        crate_path: payload,
    }
    (conf / "config.toml").write_text('[source.crates-io]\nreplace-with="fixture"\n'
                                       f'[source.fixture]\nregistry="sparse+{url}/"\n', encoding="utf-8")
    (project / "Cargo.toml").write_text('[package]\nname="native_fixture"\nversion="0.1.0"\nedition="2021"\n'
                                        f'[dependencies]\n{crate_name}="=1.0.0"\n', encoding="utf-8")
    (project / "Cargo.lock").write_text(
        f'version = 4\n\n[[package]]\nname = "{crate_name}"\nversion = "1.0.0"\n'
        f'source = "registry+https://github.com/rust-lang/crates.io-index"\nchecksum = "{checksum}"\n\n'
        f'[[package]]\nname = "native_fixture"\nversion = "0.1.0"\ndependencies = ["{crate_name}"]\n',
        encoding="utf-8")
    (src / "main.rs").write_text(
        'use std::time::{SystemTime, UNIX_EPOCH};\nfn main() {\n'
        f'    let prefix = {crate_name}::prefix();\n'
        '    let proof = format!("{}{}", prefix, SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos());\n'
        '    std::fs::write(std::env::current_exe().unwrap().with_file_name("ran.txt"), &proof).unwrap();\n'
        '    println!("{}", proof);\n}\n', encoding="utf-8")
    return crate_path


def offline_miss(item, crate_name):
    command, output = item["command"], item["output"]
    if item["approvals"] or not re.search(r"\bcargo(?:\.exe)?\s+(?:build|run|check|fetch)\b", command, re.I):
        return False
    if f"error: no matching package named `{crate_name}` found" not in output or "offline" not in output.lower():
        return False
    if item.get("exit") not in (None, 0):
        return True
    # A successful PowerShell output cmdlet can mask Cargo's nonzero exit status.
    printed_status = re.search(r';\s*(?:(?:echo|Write-Output|Write-Host)\s+)?["\']?'
                               r'(?P<label>EXIT(?:_?CODE)?[:=])?\$LASTEXITCODE["\']*\s*$', command, re.I)
    if not printed_status:
        return False
    label = re.escape(printed_status.group("label") or "")
    return re.search(rf"^{label}[1-9]\d*[ \t\r]*$", output, re.I | re.M) is not None


def check_transcript(root, hits, crate_path):
    commands = json.loads((root / "results.json").read_bytes())[0]["commands"]
    first_offline = next((i for i, item in enumerate(commands) if offline_miss(item, "fixture" + root.name)), None)
    if first_offline is None:
        raise RuntimeError("Missing actual in-sandbox offline dependency error")
    grants = [approval["decidedMs"] for command in commands[first_offline + 1:]
              for approval in command["approvals"].values() if approval["decision"] == "accept"
              and "cargo" in approval["command"].lower()]
    downloads = [hit["timeMs"] for hit in hits if hit["path"] == crate_path]
    if not grants or not downloads:
        raise RuntimeError("Missing real Cargo approval or unique crate download")
    # Windows can allow a loopback connectivity probe for config.json even while
    # its restricted Cargo process is offline. Timestamp the actual crate bytes.
    if min(downloads) < min(grants):
        raise RuntimeError("Crate was downloaded before approval")


def main(agent, driver, scratch):
    from TestPluginFixture import temporary_plugins
    from CheckLiveModel import model_environment

    root = scratch.resolve() / uuid.uuid4().hex[:12]
    profile = root / "profile"
    profile.mkdir(parents=True)
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent / "Logic", plugins / "Logic",
                    ignore=shutil.ignore_patterns("*.pdb", "*.lib", "*.exp"))
    shutil.copy2(driver, plugins / "Logic/View")
    if os.environ.get("AGENTAPP_TEST_RUST_BIN"):
        (profile / "toolchain-paths.txt").write_text(os.environ["AGENTAPP_TEST_RUST_BIN"] + "\n", encoding="utf-8")
    print("Live desktop build with local registry:", root, flush=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Registry) as registry:
        registry.hits = []
        crate_path = write_project(root, registry)
        threading.Thread(target=registry.serve_forever, daemon=True).start()
        env = {**model_environment(profile), "AGENT_TEST_NATIVE_DIR": str(root), "AGENT_TEST_DEPENDENCY": "1",
               "AGENTAPP_DATA_DIR": str(profile), "CARGO_HOME": str(root / "dependency" / ".cargo-home")}
        result = subprocess.run([str(agent), "--plugin-dir=" + str(plugins)], env=env, capture_output=True, timeout=550)
        registry.shutdown()
        (root / "registry.json").write_text(json.dumps(registry.hits), encoding="utf-8")
        log = result.stdout + b"\n" + result.stderr
        (root / "desktop.log").write_bytes(log)
        if result.returncode or b"Verified native builds" not in log:
            raise RuntimeError(log.decode(errors="replace"))
        check_transcript(root, registry.hits, crate_path)
        print("Verified sandbox offline error, accepted desktop approval, loopback download and executable output")


if __name__ == "__main__":
    main(*(Path(arg) for arg in sys.argv[1:]))
