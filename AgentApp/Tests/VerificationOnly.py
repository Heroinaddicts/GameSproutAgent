"""Exercise the authorized native tool path. Only the native peer is simulated."""
import hashlib
import json

from TicketSandboxFixture import filesystem_path
from NativeToolsFixture import host_state


def seed(root):
    base = root / "p/Service/Verify"
    base.mkdir()
    (base / "go.mod").write_bytes(b"module fixtures.local/verify\n\ngo 1.20\n")
    (base / "probe.txt").write_bytes(b"original")
    (base / "access_test.go").write_bytes(b'''package verify
import ("testing"; "os")
func TestReadOnlySource(t *testing.T) {
    if os.TempDir() != "/tmp" || os.Getenv("AGENTAPP_SCRATCH") != "/tmp" { t.Fatal("wrong test scratch") }
    got, err := os.ReadFile("probe.txt")
    if err != nil || string(got) != "original" { t.Fatal("wrong input") }
    if os.WriteFile("probe.txt", []byte("overwritten"), 0600) == nil { t.Fatal("writable source") }
    if os.WriteFile("unexpected.txt", []byte("created"), 0600) == nil { t.Fatal("writable tree") }
    if os.WriteFile(t.TempDir()+"/temporary.txt", []byte("allowed"), 0600) != nil { t.Fatal("no scratch") }
}
''')


def check_ticket_pages(root, facts, thread, turn, tool):
    reader = "ticket_read_file"
    assert facts["learnableReadControls"][reader] == {"line_count":"quantity"}
    actor = facts["session_id"]
    directory = filesystem_path(root / "profile/project-tool-runs" / hashlib.sha256(actor.encode()).hexdigest())
    def page(key, path, count, ok=True):
        response = tool(thread,turn,key,reader,dict(path=path,line_count=count))
        assert response["success"] is ok, (key,response["contentItems"][0]["text"][:120])
        identity = hashlib.sha256("\0".join((thread,turn,key)).encode()).hexdigest()
        row = json.loads((directory / (identity+".json")).read_bytes())
        assert (row["thread"],row["turn"],row["id"],row["name"]) == (thread,turn,key,reader)
        assert row["status"] == ("completed" if ok else "failed")
        public = json.loads(response["contentItems"][0]["text"])
        assert not {"effectiveReadControls","readPageEvidence"}.intersection(public)
        return row, public
    for key,path,ok in (("no-file","Service/absent.txt",False),("short","Service/Verify/probe.txt",True)):
        row,_ = page(key,path,41,ok)
        assert not {"effectiveReadControls","readPageEvidence"}.intersection(row)
    path = "Service/page.txt"
    version = hashlib.sha256((root/"p"/path).read_bytes()).hexdigest()
    for count, outcome in ((41,"output_limit"),(7,"page_limit")):
        row,public = page("page-"+str(count),path,count)
        lines = public["lines"]
        assert public["version"] == version and public["next_line"] == len(lines)+1
        assert 7 <= len(lines) < count if outcome=="output_limit" else len(lines)==count
        assert row["effectiveReadControls"] == {"line_count":count}
        assert row["readPageEvidence"] == dict(version=version,requested=count,returned=len(lines),outcome=outcome)


def exercise(root, thread, turn, route, tool, *, build, child=False):
    row, = [r for r in host_state(root / "profile", "budget/sessions.json")["agents"].values()
            if r.get("thread") == thread]
    facts = row["pinnedContext"]
    assert facts["verificationOnly"] is True and facts["sandbox"] == "read-only", thread
    assert not any(facts.get(key) for key in ("native_commands", "project_commands", "output_writable"))
    assert facts["allow_plan"] is False and "update_plan" not in route
    names = set(route)
    reader = "read_file" if child else "ticket_read_file"
    assert {"ticket_build", reader} <= names, names
    if not child and facts.get("isolated_work_order"):
        check_ticket_pages(root, facts, thread, turn, tool)
    base = "Service/Verify"
    path = base + "/probe.txt"
    reply = tool(thread, turn, "verify-read", reader, dict(path=path))
    assert reply["success"], reply
    if child:
        assert "original" in reply["contentItems"][0]["text"]
        read = {"version": "0"*64}
    else:
        read = json.loads(reply["contentItems"][0]["text"])
        assert [line["text"] for line in read["lines"]] == ["original"], read
    create = dict(path=base + "/injected.txt", content="blocked")
    forbidden = {
        "ticket_create_file": create, "create_file": dict(path="@output/result.txt", content="blocked"),
        "edit_file": dict(path=path, old_text="original", new_text="blocked"),
        "ticket_apply_patch": dict(path=path, expected_version=read["version"], old_text="original", new_text="blocked"),
        "ticket_stage_text": dict(path=path, text="blocked", part=1, final=True),
        "run_project_command": dict(command="printf unauthorized"),
        "run_isolated_command": dict(command="printf unauthorized"),
        "export_command": dict(path="@output/result.txt", command="printf unauthorized"),
        "exec_command": dict(cmd="printf unauthorized"),
    }
    assert not names.intersection(forbidden), names
    for name, args in forbidden.items():
        assert not tool(thread, turn, "stale-" + name, name, args)["success"]
    for i, args in enumerate(({}, dict(mode="default"), dict(mode="plugin"))):
        result = tool(thread, turn, f"deny-mode-{i}", "ticket_build", dict(system="go", cwd=base, **args))
        assert not result["success"], result
    if build:
        result = tool(thread, turn, "verify-go", "ticket_build", dict(system="go", cwd=base, mode="test",fresh=True))
        assert result["success"], result
        proof = json.loads(result["contentItems"][0]["text"])
        assert proof["source_read_only"] is True and proof["exit_code"] == 0, proof
        assert not {"_host_execution","child_test","input_files"}.intersection(proof)
        assert proof["mode"] == "test" and proof["reused"] is False and proof["original_call_id"] == "verify-go"
    assert (root / "p" / path).read_bytes() == b"original"
    assert {p.name for p in (root / "p" / base).iterdir()} == {"probe.txt", "access_test.go", "go.mod"}
    assert not (root / "p/Output/result.txt").exists()
