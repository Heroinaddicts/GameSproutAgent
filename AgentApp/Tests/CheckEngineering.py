"""Exercise packaged guidance, skill injection and disconnects with a loopback-only provider."""
from http.server import ThreadingHTTPServer
import json
from pathlib import Path
import tempfile
import threading

from CheckRealClient import Responses, message
from DesktopFixture import arguments, run, ENGINEERING_SKILLS, GUIDANCE_TOOLS
from ReaInspection import configure_runtime


PHASES = ("first", "reconnected", "restart")
DOTNET_COMMANDS = {"prepare-import", "prepare-observations", "reconstruct", "verify-build", "--export"}


class SkillResponses(Responses):
    def next_items(self, request, tools):
        peer = self.server
        assert peer.sentinel not in json.dumps(request), "outside resource leaked into input"
        metadata = request["client_metadata"]
        thread, turn = metadata["thread_id"], metadata["turn_id"]
        assert thread and turn
        with peer.lock:
            assert len(peer.seen) < len(PHASES), "extra Responses request"
            phase = PHASES[len(peer.seen)]
            assert all(thread != old_thread and turn != old_turn for old_thread, old_turn in peer.seen)
            peer.seen.append((thread, turn))
        texts = [part["text"].replace("\r\n", "\n") for entry in request["input"]
                 if entry.get("role") == "user" for part in entry["content"]
                 if part.get("type") == "input_text"]
        prompts = [text for text in texts if text.startswith("Check the supplied engineering guidance: ")]
        assert prompts == ["Check the supplied engineering guidance: " + phase], "replayed or wrong user input"
        selected, = [text for text in texts if "<skill>\n<name>dotnet-engineering</name>" in text]
        assert DOTNET_COMMANDS.issubset(selected.split()), f"missing .NET command instructions in {phase}"
        assert peer.body in selected and "</skill>" in selected, "missing packaged skill body"
        if phase == "first":
            # No reply is sent. The view requests a reconnect only after this
            # exchange is observed, and the old App Server must close its socket.
            self.connection.settimeout(35)
            (peer.root / "in-flight").touch(exist_ok=False)
            try:
                assert not self.connection.recv(1), "unexpected request bytes"
            except (ConnectionResetError, ConnectionAbortedError):
                pass
            peer.closed.set()
            return None
        return [message("msg_" + phase, "skill-ok-" + phase)]


def exercise(args, root, peer):
    env = {}
    configure_runtime(root, env, "official", args.agent)
    project = root / "project"
    project.mkdir()
    sentinel = root / "outside.txt"
    sentinel.write_bytes(b"outside-engineering-fixture")
    profile = root / "profile"
    profile.mkdir()
    model = dict(id="fixture", name="Fixture", baseUrl=f"http://127.0.0.1:{peer.server_port}/v1",
                 model="gpt-5.4", contextWindow=32768)
    (profile / "model-services.json").write_text(
        json.dumps(dict(version=2, defaultId=model["id"], profiles=[model])), encoding="utf-8")

    records = []
    for launch in ("first", "restart"):
        env["AGENT_ENGINEERING_PHASE"] = launch
        child = run(args, root, env=env, timeout=75)
        line, = [row for row in child.stdout.splitlines() if row.startswith(b"NATIVE_ENGINEERING ")]
        assert sentinel.read_bytes() not in child.stdout + child.stderr
        summary = json.loads(line.partition(b" ")[2])
        expected = 1 if launch == "first" else 0
        assert summary["disconnects"] == summary["reconnects"] == summary["rejected"] == expected
        records.extend(summary["records"])
        assert len(records) == (2 if launch == "first" else 3)
        assert peer.closed.is_set(), "old connection not closed"
        assert peer.seen == [(r["thread"], r["turn"]) for r in records], "unexpected or repeated model turn"
    assert tuple(r["phase"] for r in records) == PHASES
    for result in records:
        names = set()
        for skill in result["skills"]:
            name = skill["name"]
            if name in ENGINEERING_SKILLS:
                assert name not in names and skill["description"].strip(), name
                file = Path(skill["path"])
                assert file.is_absolute() and file.samefile(args.agent.parent / "AgentSkills" / name / "SKILL.md"), name
                names.add(name)
        assert names == ENGINEERING_SKILLS, names
        status = result["status"]
        assert not status.get("nextCursor")
        server, = status["data"]
        assert server["name"] == "rea" and set(server["tools"]) == GUIDANCE_TOOLS, server.keys()
        assert server["resources"] == []
        template, = server["resourceTemplates"]
        assert template["uriTemplate"] == "rea://evidence/{evidence_id}", template
        assert result["deniedTool"] and result["deniedResource"]
        search, section = result["search"], result["section"]
        assert search["status"] == "matches" and search["query"] == "managed"
        assert search["content_kind"] == "documentation" and search["total_matches"] > 0
        match, = search["matches"]
        assert section["status"] == "section" and match["content_length"] == section["length"] > 0
        assert section["source"] == search["source"] == "installed_rea_guidance"
        assert section["bundle_sha256"] == search["bundle_sha256"] and len(section["bundle_sha256"]) == 64
        assert all(section[key] == match[key] and section[key] for key in ("guide", "heading"))
        assert result["workflows"] == result["confirmed"] > 0
        assert not list(project.iterdir()) and sentinel.read_bytes() == b"outside-engineering-fixture"
        print(result["phase"], "skills", sorted(names), "MCP", sorted(server["tools"]), "workflows", result["workflows"])


def check(args, root):
    source = (args.agent.parent / "AgentSkills/dotnet-engineering/SKILL.md").read_text(encoding="utf-8")
    _, _, body = source.partition("\n---\n")
    assert body.strip(), "missing packaged skill instructions"
    assert DOTNET_COMMANDS.issubset(body.split()), "installed .NET skill lacks preparation instructions"
    with ThreadingHTTPServer(("127.0.0.1", 0), SkillResponses) as peer:
        peer.daemon_threads = False
        peer.root, peer.body = root, body.strip()
        peer.sentinel = "outside-engineering-fixture"
        peer.lock, peer.closed = threading.Lock(), threading.Event()
        peer.workspace, peer.seen, peer.steps, peer.failures = False, [], [], []
        worker = threading.Thread(target=peer.serve_forever)
        worker.start()
        try:
            exercise(args, root, peer)
        finally:
            peer.shutdown()
            worker.join()
            peer.server_close()
            if peer.failures:
                raise peer.failures[0]
    assert len(peer.steps) == 2 and len(peer.seen) == len(PHASES)


if __name__ == "__main__":
    options = arguments()
    with tempfile.TemporaryDirectory(dir=options.scratch.resolve(), prefix="engineering-") as folder:
        check(options, Path(folder))
