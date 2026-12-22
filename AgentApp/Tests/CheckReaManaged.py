"""Offline assembly + material exercises. Never load or execute a fixture assembly."""
from contextlib import chdir
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

VERIFY = "verify_managed_native_boundaries"
IMPORT = "import_managed_reconstruction"
VIEWS = {VERIFY, IMPORT}
INTEROP = "Service/Interop.dll"
ASSEMBLY = "Service/Calculator.dll"
OBSERVATIONS = "Service/Native.json"
MATERIAL = "Service/Reconstruction.json"
IL = "Service/Prepared.json"

# The Windows host has no native Mach-O backend. Use REA's own schema and
# Evidence builder with an explicitly synthetic provider, no command provenance
# and no addresses. Only the real REA verifier decides whether names match.
SYNTHETIC_EXPORT = """
import { createEvidence } from "./dist/domain/evidence.js";
import { inspectMachoSchema } from "./dist/domain/native/nativeInspection.js";
const rows = (items=[]) => ({items, total:items.length, exhaustive:true, limitations:[]});
const note = "Synthetic AgentApp declaration fixture, no native backend invoked";
const result = inspectMachoSchema.parse({
    format:"mach-o", selected_architecture:{name:"x86_64", container_file_offset:0},
    endian:"little", word_size:64, file_type:"object", flags:[], uuid:null,
    entrypoints:rows(), architectures:rows(), build_metadata:rows(), load_commands:rows(),
    dependencies:rows(), imports:rows(), segments:rows(), encryption:rows(),
    provenance:[], limitations:[note],
    exports:rows([{name:"OmittedSum", runtime_name:"OmittedSum", address:null,
                   weak:false, reexport:false, source:"fixture"}])
});
const evidence = createEvidence({format:"mach-o", path:process.argv[1], sha256:process.argv[2]},
    {id:"agentapp.test.fixture", name:"Synthetic fixture", version:"1"},
    {operation:"inspect_macho", authority:"analyst-inference", parameters:{}, result, limitations:[note]});
console.log(JSON.stringify(evidence));
"""


def digest(data):
    return hashlib.sha256(data).hexdigest()


def encoded(obj):
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def check_sdk(script, node, package, work, env, assembly, reference):
    """Compare the installed client to the independent REA stdio result."""
    spec = importlib.util.spec_from_file_location("rea_mcp", script)
    sdk = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sdk)
    operation = "inspect_managed_members"
    home = work / "home"
    home.mkdir()
    original = assembly.read_bytes()
    sha = digest(original)
    with chdir(work), sdk.Service(node, package, work, home, env=env, allowed={operation}) as client:
        def denied(action):
            try:
                action()
            except sdk.Refused as error:
                assert str(work) not in str(error) and "Omitted" not in str(error)
                return
            raise AssertionError("SDK accepted an unauthorized operation, path or identity")

        denied(lambda: client.call("inspect_analysis_settings"))
        outside = work.parent / "p" / ASSEMBLY
        assert outside.read_bytes() == original
        denied(lambda: client.call(operation, path=str(outside)))
        denied(lambda: client.evidence(operation, "0" * 64, path=str(assembly)))
        record = client.evidence(operation, sha, path=str(assembly))
        assert record["normalized_result"]["methods"] == reference["normalized_result"]["methods"]
    assert assembly.read_bytes() == outside.read_bytes() == original and not list(home.iterdir())


def inputs(runtime, work, script):
    from ReaFormatChecks import macho_sample
    from ReaInspection import managed_sample, sample

    node = runtime / ("node.exe" if os.name == "nt" else "node")
    package = runtime / "node_modules/rea-agents"
    command = [node, "--permission", f"--allow-fs-read={package}", f"--allow-fs-read={work}",
               "--no-addons", "--no-global-search-paths", "--disallow-code-generation-from-strings",
               "--max-old-space-size=192"]
    env = {k: v for k, v in os.environ.items() if k.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
    env.update({k: str(work) for k in ("HOME", "USERPROFILE", "LOCALAPPDATA", "APPDATA", "TMP", "TEMP", "TMPDIR")})
    env["PATH"] = str(runtime)
    library, native, assembly = work / "OmittedNative.dylib", work / "OmittedExports.dll", work / "Omitted.dll"
    library.write_bytes(macho_sample())
    native.write_bytes(sample())
    assembly.write_bytes(managed_sample())
    simulated = subprocess.run([*command, "--input-type=module", "--eval", SYNTHETIC_EXPORT,
                                library, digest(library.read_bytes())], cwd=package, env=env,
                               stdin=subprocess.DEVNULL, capture_output=True, timeout=15, check=True)
    supported = json.loads(simulated.stdout)
    assert supported["provider"]["id"] == "agentapp.test.fixture"

    # Genuine complete REA export Evidence is accepted as a record, but is not
    # a supported verification source in REA 7.1.0. Do not turn it into a match.
    requests = [
        dict(id=0, method="initialize", params=dict(protocolVersion="2025-06-18", capabilities={},
                                                   clientInfo=dict(name="AgentApp-Test", version="1.0"))),
        dict(method="notifications/initialized", params={}),
        dict(id=1, method="tools/call", params=dict(name="inspect_native_exports", arguments=dict(path=str(native)))),
        dict(id=2, method="tools/call", params=dict(name="inspect_managed_members", arguments=dict(path=str(assembly)))),
    ]
    packet = b"".join(encoded(dict(jsonrpc="2.0", **req)) + b"\n" for req in requests)
    child = subprocess.run([*command, package / "scripts/rea.mjs", "mcp"], cwd=work, env=env,
                           input=packet, capture_output=True, timeout=25, check=True)
    replies = {}
    for line in child.stdout.splitlines():
        answer = json.loads(line)
        if "id" in answer:
            assert answer["id"] not in replies and "error" not in answer
            replies[answer["id"]] = answer["result"]
    assert replies.keys() == {0, 1, 2} and replies[0]["serverInfo"]["version"] == "7.1.0"
    for i, path in ((1, native), (2, assembly)):
        assert not replies[i].get("isError")
        evidence = replies[i]["structuredContent"]
        assert evidence["operation"] == requests[i + 1]["params"]["name"]
        assert evidence["subject"]["identity"]["sha256"] == digest(path.read_bytes())
    if os.name == "nt":
        check_sdk(script, node, package, work, env, assembly, replies[2]["structuredContent"])
    method = replies[2]["structuredContent"]["normalized_result"]["methods"][0]
    assert method["token"] == "0x06000001" and method["body"]["normalized_il_sha256"]
    # An inference produced by this fixture, not a claim that an external
    # decompiler ran. Both locks come from the matching native observation.
    text = "Omitted 示例 — return forty two"
    reconstruction = dict(kind="semantic-pseudocode", language="pseudocode", text=text,
                          text_sha256=digest(text.encode()), source_path="Omitted/HiddenSource.cs")
    item = dict(token=method["token"], signature_sha256=method["signature"]["raw_sha256"],
                normalized_il_sha256=method["body"]["normalized_il_sha256"], reconstruction=reconstruction)
    doc = dict(decompiler=dict(name="OmittedFixture", family="other", options=["HIDDEN_OPTION"]),
               methods=[item], notes=["HIDDEN_NOTE"])
    return supported, replies[1]["structuredContent"], doc


def prepare_documents(project, script, supported):
    """Exercise the installed Windows skill; synthetic coverage also runs without ILDasm."""
    with tempfile.TemporaryDirectory(dir=project.parent, prefix="skill-") as home:
        env = {k: v for k, v in os.environ.items() if k.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
        env.update({k: home for k in ("HOME", "USERPROFILE", "LOCALAPPDATA", "APPDATA", "TMP", "TEMP", "TMPDIR")})

        def invoke(*args, status=0):
            result = subprocess.run([sys.executable, "-I", "-B", "-S", script, *args], cwd=project, env=env,
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=45)
            assert result.returncode == status, (args[0], result.returncode)
            return json.loads(result.stdout)

        evidence = project / "Service/Synthetic.json"
        evidence.write_bytes(encoded(supported))
        reply = invoke("prepare-observations", INTEROP, "--evidence", "Service/Synthetic.json", "--output", OBSERVATIONS)
        assert reply == dict(ok=True, operation=VERIFY, accepted=1)
        evidence.unlink()
        if invoke("probe")["ildasm"]:
            command = ("prepare-import", ASSEMBLY, "--method", "0x06000001", "--output", IL)
            assert invoke(*command) == dict(ok=True, operation=IMPORT, accepted=1)
            data = (project / IL).read_bytes()
            item, = json.loads(data)["methods"]
            assert item["reconstruction"]["kind"] == "decompiled-il" and item["reconstruction"]["text"].strip()
            assert invoke(*command, status=1)["ok"] is False and (project / IL).read_bytes() == data
            return IL
        assert invoke("prepare-import", ASSEMBLY, "--method", "0x06000001", "--output", IL, status=1)["ok"] is False
        assert not (project / IL).exists()
        print("ILDasm unavailable, confirmed refusal. Testing REA import with locked fixture.", flush=True)
        return MATERIAL


def prepare(root, runtime, agent):
    from ReaInspection import managed_sample
    from ReaManagedChecks import api_sample

    project = root / "p"
    scripts = agent.parent / "AgentSkills/dotnet-engineering/scripts"
    (project / INTEROP).write_bytes(api_sample(interop=True))
    (project / ASSEMBLY).write_bytes(managed_sample())
    (project / "Service/Other.dll").write_bytes(managed_sample(answer=b"\x1f\x2b\x2a"))
    with tempfile.TemporaryDirectory(dir=root, prefix="sources-") as temp:
        supported, unsupported, doc = inputs(runtime, Path(temp), scripts / "rea_mcp.py")
    # Remove all referenced source files before the host opens the two JSON
    # documents. Their embedded paths are descriptive only.
    if os.name == "nt":
        material = prepare_documents(project, scripts / "dotnet.py", supported)
    else:
        (project / OBSERVATIONS).write_bytes(encoded(dict(native_observations=[supported])))
        material = MATERIAL
    assert json.loads((project / OBSERVATIONS).read_bytes()) == dict(native_observations=[supported])
    (root / "material").write_text(material, encoding="ascii")
    (project / "Service/Exports.json").write_bytes(encoded(dict(native_observations=[unsupported])))
    (project / MATERIAL).write_bytes(encoded(doc))



def private(reply):
    text = str(reply)
    assert "path" not in reply and "other" not in reply
    assert not any(word in text for word in (
        "Omitted", "HIDDEN", "HiddenSource", "0x0600", ".method", "ldc.i4", "forty two", "ILDasm",
        "normalized_result", "ev_", "source_path", "Service/", "Synthetic fixture", "pseudocode_text",
    )), "A managed receipt included a private input"


def exercise(root, inspect, reject):
    project = root / "p"
    verify = dict(view=VERIFY, path=INTEROP, other=OBSERVATIONS, limit=64)
    import_ = dict(view=IMPORT, path=ASSEMBLY, other=MATERIAL, limit=64)
    source = project / OBSERVATIONS
    original = source.read_bytes()
    document = project / MATERIAL
    original_doc = document.read_bytes()
    material = (root / "material").read_text(encoding="ascii")
    assert material in (MATERIAL, IL)
    protected = {p: (digest(p.read_bytes()), p.stat().st_mtime_ns) for p in project.rglob("*") if p.is_file()
                 and p not in (source, document)}

    def receipt(label, args, *, cached=False):
        body = inspect(label, args)
        private(body)
        assert body["provider"] == "rea-mcp" and body["view"] == body["official_tool"] == args["view"]
        assert body["cache_hit"] is cached and body["offset"] == 0 and body["effective_limit"] == args["limit"]
        assert body["items"][:2] == [
            "程序集 SHA-256 " + digest((project / args["path"]).read_bytes()),
            "资料 SHA-256 " + digest((project / args["other"]).read_bytes())]
        return body

    def stats(label, accepted, unsupported):
        body = receipt(label, verify)
        assert body["evidence_reused"] is False, "different observations reused the previous verification"
        coverage = "partial" if unsupported else "complete-within-inputs"
        assert "coverage=" + coverage in body["summary"] and body["truncated"] is bool(unsupported)
        assert "next_offset" not in body
        assert body["items"][2:14] == [
            "coverage=" + coverage, f"total={accepted + unsupported}", f"accepted={accepted}",
            f"unsupported={unsupported}", f"symbols={accepted}", "pinvoke_imports_total=1",
            "native_implementations_total=6", f"verified={accepted}", "inferred=0", f"unresolved={1-accepted}",
            "contradicted=0", "native_body_unresolved=0"]
        issues = body["items"][14:]
        assert len(issues) == 1 - accepted
        if issues:
            assert issues[0] == "P/Invoke #1 · unresolved · unsupported-native-evidence · candidates=0"
            tail = inspect("unsupported-tail", dict(verify, limit=1, offset=14))
            assert tail["items"] == issues and "next_offset" not in tail and tail["offset"] == 14
            assert tail["truncated"] and "未核实" in tail["summary"] and not tail["cache_hit"]
            assert tail["evidence_reused"] is True
        assert ("1/1" if accepted else "未核实") in body["summary"]

    stats("supported", 1, 0)
    assert source.read_bytes() == original
    observations = json.loads(original)["native_observations"]
    unsupported = (project / "Service/Exports.json").read_bytes()
    native = json.loads(unsupported)["native_observations"]
    try:
        source.write_bytes(unsupported)
        stats("unsupported", 0, 1)
        filtered = inspect("unsupported-page", dict(verify, query="unsupported", limit=1))
        assert filtered["items"] == ["unsupported=1"] and "未核实" in filtered["summary"]
        source.write_bytes(encoded(dict(native_observations=observations + native)))
        stats("mixed", 1, 1)
        forged = json.loads(original)
        forged["native_observations"][0]["normalized_result"]["exports"]["items"][0]["name"] = "HIDDEN"
        ref = dict(kind="retained-evidence", evidence_id=observations[0]["evidence_id"])
        for index, bad in enumerate((
                forged, dict(native_observations=[ref]), dict(native_observations=[]),
                dict(native_observations=observations * 2),
                dict(native_observations=observations, managed_boundaries=ref),
                dict(native_observations=[{"path": "Service/Exports.json"}]))):
            source.write_bytes(encoded(bad))
            reject(f"bad-observations-{index}", verify, "INVALID_MATERIAL")
    finally:
        source.write_bytes(original)

    for label, args in (("verify", verify), ("import", import_)):
        reject(label + "-missing", dict(view=args["view"], path=args["path"]), "INVALID_ARGUMENT")
        reject(label + "-unreadable", dict(args, other="Service/Absent.json"), "UNREADABLE")
        reject(label + "-outside", dict(args, other="../q/outside.bin"), "OUT_OF_SCOPE")
        reject(label + "-outside-dll", dict(args, path="../q/outside.bin"), "OUT_OF_SCOPE")
        reject(label + "-override", dict(args, source=ref), "INVALID_ARGUMENT")
    reject("observations-as-reconstruction", dict(import_, other=OBSERVATIONS), "INVALID_MATERIAL")
    reject("reconstruction-as-observations", dict(verify, other=MATERIAL), "INVALID_MATERIAL")
    reject("wrong-method-body", dict(import_, path="Service/Other.dll"), "INVALID_MATERIAL")
    for relative, label, kind in ((MATERIAL, "inference", "pseudocode"), (IL, "prepared-il", "decompiled_il")):
        if relative == IL and material != IL:
            continue
        args = dict(import_, other=relative)
        body = receipt(label, args)
        method, = json.loads((project / relative).read_bytes())["methods"]
        size = len(method["reconstruction"]["text"].encode("utf-8"))
        assert body["items"][2:] == ["imported_methods=1", "decompiled_csharp_methods=0",
            f"decompiled_il_methods={int(kind == 'decompiled_il')}", f"pseudocode_methods={int(kind == 'pseudocode')}",
            f"total_text_bytes={size}"]
        assert "推断" in body["summary"] and "未编译或执行" in body["summary"]
    assert document.read_bytes() == original_doc
    try:
        # Keep the document size, assembly and relative paths identical. The cache
        # must bind both inputs, even for fields not shown in the projection.
        changed = original_doc.replace(b"HIDDEN_NOTE", b"HIDDEN_EDIT")
        assert len(original_doc) == len(changed) and changed != original_doc
        document.write_bytes(changed)
        receipt("edited", import_)
        doc = json.loads(changed)
        for key in ("signature_sha256", "normalized_il_sha256"):
            bad = json.loads(changed)
            bad["methods"][0][key] = "0" * 64
            document.write_bytes(encoded(bad))
            reject(key, import_, "INVALID_MATERIAL")
        for index, data in enumerate((b"{", b"\xff", encoded(dict(doc, static_members=ref)),
                                      encoded(dict(doc, methods=[])), encoded(dict(doc, path="../q/outside.bin")))):
            document.write_bytes(data)
            reject(f"bad-import-{index}", import_, "INVALID_MATERIAL")
        with document.open("wb") as stream:
            stream.truncate(4 * 1024 * 1024 + 1)
        reject("material-size", import_, "SIZE_LIMIT")
    finally:
        document.write_bytes(original_doc)
    assert all((digest(p.read_bytes()), p.stat().st_mtime_ns) == state for p, state in protected.items())
    assert not list((root / "profile").glob("rea-*"))


def verify(completed, root):
    expected = {"supported", "unsupported", "mixed", "unsupported-page", "unsupported-tail", "inference", "edited"}
    if (root / "material").read_text(encoding="ascii") == IL:
        expected.add("prepared-il")
    assert completed.keys() == {"rea-" + key for key in expected}
    for _, body in completed.values():
        private(body)


if __name__ == "__main__":
    from CheckRea import check
    from DesktopFixture import arguments

    args = arguments()
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="rea-managed-") as folder:
        check(args, Path(folder), "managed")
