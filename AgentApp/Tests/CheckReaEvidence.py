"""Check the deployed managed evidence skill against the packaged REA, offline."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from ReaManagedChecks import api_sample
from ReaInspection import managed_sample


def exercise(project, invoke):
    def produce(operation, name, *arguments):
        path = project / name
        assert not path.exists()
        summary = invoke(*arguments, "--output", name)
        assert summary["operation"] == operation and summary["bytes"] == path.stat().st_size
        data = json.loads(path.read_bytes())
        if "operation" in data:
            assert data["operation"] == operation and data["evidence_format"] == 2
        if "status" in summary:
            assert summary["status"] == data.get("normalized_result", data)["status"]
        return data

    def document(name, body):
        (project / name).write_text(json.dumps(body), encoding="utf-8")
        return name

    def record(bundle, operation):
        match, = [row for row in bundle["records"] if row["operation"] == operation]
        return match

    params = ("bundle", "Library.dll", "--candidate", "New library.dll")
    left = produce("get_evidence_bundle", "left.json", "bundle", "Library.dll", "--candidate", "Library.dll")
    right = produce("get_evidence_bundle", "right.json", *params)
    interop = produce("get_evidence_bundle", "interop.json", "bundle", "Interop.dll", "--candidate", "Interop.dll")
    graph = record(interop, "project_managed_application_graph")
    assert graph["normalized_result"]["summary"]["pinvoke_imports"] == 1
    for source in ("managed_artifact", "managed_members", "managed_native_boundaries"):
        item = record(interop, "inspect_" + source)
        assert item["subject"]["identity"]["sha256"] == hashlib.sha256((project / "Interop.dll").read_bytes()).hexdigest()
        assert graph["parameters"][source + "_evidence_id"] == item["evidence_id"]

    pair = dict(left_evidence_id=record(left, "compare_artifacts")["evidence_id"],
                right_evidence_id=record(right, "compare_artifacts")["evidence_id"])
    pairs = document("pairs.json", dict(record_pairs=[pair]))
    delta = produce("compare_bundles", "delta.json", "compare", "left.json", "right.json",
                    "--request", pairs)["normalized_result"]
    assert delta["left_bundle_sha256"] != delta["right_bundle_sha256"]
    # Membership in just one bundle has no inventory-completeness guarantee.
    assert delta["status"] == "unknown" and delta["summary"]["unresolved"] > 0
    assert delta["summary"]["records_added"] == delta["summary"]["records_removed"] == 0
    assert delta["summary"]["records_changed"] == 1
    change, = [item for item in delta["changes"] if item["classification"] == "changed"]
    assert change["left_evidence_ids"] == [pair["left_evidence_id"]]
    assert change["right_evidence_ids"] == [pair["right_evidence_id"]]
    for stem, bundle, verdict in (("left", left, "pass"), ("right", right, "fail"), ("interop", interop, "unknown")):
        comparison = record(bundle, "compare_artifacts")
        claim = dict(kind="structural-artifact", claim_id="shape", dimension="overall",
                     title="Same structure", comparison_evidence_id=comparison["evidence_id"])
        request = document(stem + "-spec.json", dict(specification=dict(name="Library", claims=[claim])))
        proof = produce("verify_reconstruction", stem + "-proof.json", "verify", stem + ".json", "--request", request)
        assert proof["normalized_result"]["status"] == verdict
        assert proof["normalized_result"]["claims"]["items"][0]["comparison_evidence_id"] == comparison["evidence_id"]

    items = produce("list_unknowns", "unknowns.json", "unknowns", "interop.json")
    assert items["total"] == len(items["items"]) > 0 and items["next_offset"] is None
    question = items["items"][0]
    assert question["status"] == "open"
    resolution = document("resolution.json", dict(unknown_id=question["unknown_id"]))
    check = produce("verify_unknown_resolution", "check.json", "resolve", "interop.json", "--request", resolution)
    assert check["unknown"] == question and check["truthVerified"] is False and check["valid"] is False

    ledger = produce("build_reconstruction_obligation_ledger", "ledger.json", "ledger", "interop.json")
    facts = ledger["normalized_result"]
    assert facts["status"] == "open" and facts["summary"]["required_open"] > 0 and not facts["summary"]["verified"]
    assert any(item["family"] == "managed-pinvoke" and item["status"] == "unowned" for item in facts["obligations"])
    empty = produce("build_reconstruction_obligation_ledger", "empty.json", "ledger", "left.json")["normalized_result"]
    assert empty["status"] == "unknown" and empty["summary"]["total"] == 0

    boundary = dict(boundary_id="cs", title="Library", required_surface_ids=["api"], required_claim_ids=["match"],
                    required_package_proof_kinds=["build"], allowed_dispositions=[], allowed_unknown_ids=[])
    coverage = dict(artifacts=[], surfaces=[], owners=[], claims=[], verifier_contracts=[], verifier_results=[],
                    residual_unknown_ids=[], contradictions=[], package_proofs=[], boundaries=[boundary])
    req = document("coverage.json", dict(boundary_id="cs", coverage=coverage))
    result = produce("evaluate_reconstruction_coverage", "partial.json", "coverage", "left.json", "--request", req)
    assert result["boundary_id"] == "cs" and result["status"] == "partial"
    assert {item["code"] for item in result["reasons"]} == {"surface-missing", "claim-missing", "package-proof-missing"}

    before = (project / "left.json").read_bytes()
    invoke(*params, "--output", "left.json", ok=False)
    assert (project / "left.json").read_bytes() == before
    invoke(*params, "--output", "../outside.json", ok=False)
    assert not (project.parent / "outside.json").exists()
    (project.parent / "Outside.dll").write_bytes(api_sample())
    invoke("bundle", "../Outside.dll", "--output", "denied.json", ok=False)
    (project / "incomplete.json").write_text('{"kind":"retained-evidence"}', encoding="utf-8")
    invoke("compare", "left.json", "incomplete.json", "--output", "denied.json", ok=False)
    invoke("verify", "right.json", "--request", "left-spec.json", "--output", "denied.json", ok=False)
    record(left, "compare_artifacts")["normalized_result"]["status"] = "changed"
    damaged = document("damaged.json", left)
    invoke("unknowns", damaged, "--output", "denied.json", ok=False)
    invoke("ledger", damaged, "--output", "denied.json", ok=False)
    swapped = document("substitute.json", dict(boundary_id="cs", coverage=dict(coverage, evidence_bundle=right)))
    invoke("coverage", "left.json", "--request", swapped, "--output", "denied.json", ok=False)
    assert not (project / "denied.json").exists()
    assert (project / "left.json").read_bytes() == before
    print("REA 7.1 verified seven evidence operations, pass/fail/unknown, partial coverage and refused inputs")


def check(app, base):
    script = app.parent / "AgentSkills/dotnet-engineering/scripts/evidence.py"
    assert script.is_file(), script
    project, home = base / "project", base / "home"
    project.mkdir()
    home.mkdir()
    inputs = {"Library.dll": managed_sample(), "New library.dll": managed_sample(symbol="NewIdentity"),
              "Interop.dll": api_sample(interop=True)}
    for name, data in inputs.items():
        (project / name).write_bytes(data)
    env = {k: v for k, v in os.environ.items() if k.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
    env.update({key: str(home) for key in ("TEMP", "TMP", "TMPDIR", "USERPROFILE", "HOME", "APPDATA", "LOCALAPPDATA")})
    env.update(PATH=str(project), NODE_PATH=str(project), NODE_OPTIONS="--require=absent")

    def invoke(*args, ok=True):
        result = subprocess.run([sys.executable, "-I", "-S", "-B", script, *args], cwd=project, env=env,
                                stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        assert result.returncode == (0 if ok else 1) and not result.stderr, (args[0], result.returncode, result.stderr[:240])
        text = result.stdout.decode("utf-8")
        assert len(text) < 2048 and all(key not in text for key in (*inputs, "Omitted", "ev_", str(base)))
        summary = json.loads(text)
        assert summary["ok"] is ok, summary
        return summary

    exercise(project, invoke)
    assert all((project / name).read_bytes() == data for name, data in inputs.items())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as directory:
        check(args.app, Path(directory))
