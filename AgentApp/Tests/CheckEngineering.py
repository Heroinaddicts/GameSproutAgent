"""Query packaged skills and documentation through the real App Server, without a turn."""
import json
from pathlib import Path
import tempfile

from DesktopFixture import arguments, run, ENGINEERING_SKILLS, GUIDANCE_TOOLS
from ReaInspection import configure_runtime


def check(args, root):
    env = {}
    configure_runtime(root, env, "official", args.agent)
    project = root / "project"
    project.mkdir()
    sentinel = root / "outside.txt"
    sentinel.write_bytes(b"outside-engineering-fixture")
    profile = root / "profile"
    profile.mkdir()
    model = dict(id="fixture", name="Fixture", baseUrl="http://127.0.0.1:9/v1",
                 model="fixture-model", contextWindow=32768)
    (profile / "model-services.json").write_text(
        json.dumps(dict(version=2, defaultId=model["id"], profiles=[model])), encoding="utf-8")

    for phase in ("first", "restart"):
        child = run(args, root, env=env, timeout=42)
        line, = [row for row in child.stdout.splitlines() if row.startswith(b"NATIVE_ENGINEERING ")]
        assert sentinel.read_bytes() not in child.stdout + child.stderr
        result = json.loads(line.partition(b" ")[2])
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
        print(phase, "skills", sorted(names), "MCP", sorted(server["tools"]), "workflows", result["workflows"])


if __name__ == "__main__":
    options = arguments()
    with tempfile.TemporaryDirectory(dir=options.scratch.resolve(), prefix="engineering-") as folder:
        check(options, Path(folder))
