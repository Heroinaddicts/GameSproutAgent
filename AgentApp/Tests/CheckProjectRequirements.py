"""Run real project, session, collaboration, task and desktop plugins against a recording adapter."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import uuid
from TestPluginFixture import temporary_plugins


def write(path, data):
    path.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")


def main(agent, driver, adapter, scratch):
    scratch.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="requirements-", dir=scratch.resolve()))
    print(root, flush=True)
    profile = root / "profile"
    profile.mkdir()
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent / "Logic", plugins / "Logic",
                    ignore=shutil.ignore_patterns("*.pdb", "CodexAdapterModule.*"))
    shutil.copy2(adapter, plugins / "Logic/Module")
    shutil.copy2(driver, plugins / "Logic/View")
    git_env = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
    git_env.update(HOME=str(profile), USERPROFILE=str(profile), XDG_CONFIG_HOME=str(profile), GIT_TERMINAL_PROMPT="0")
    projects, sessions, selected = [], [], {}
    for pid in ("direct", "orders"):
        workspace = root / pid
        workspace.mkdir()
        if pid == "direct":
            subprocess.run(["git", "-C", workspace, "init", "-q"], env=git_env, check=True)
        projects.append(dict(id=pid, name=pid, path=workspace.as_posix()))
        lead = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), pid))
        selected[pid] = lead
        sessions.append(dict(id=lead, projectId=pid, name="Lead", threadId="thread-" + lead,
                             parentSessionId="", responsibility="Coordinate work",
                             relativeDirectory=".", relativeDirectories=["."]))
        if pid == "orders":
            (workspace / "Records").mkdir()
            sessions.append(dict(id="reviewer", projectId=pid, name="Inventory", threadId="",
                                 parentSessionId=lead, responsibility="Read the inventory",
                                 relativeDirectory="Records", relativeDirectories=["Records"]))
    write(profile / "projects.json", dict(version=1, activeProject="direct", projects=projects))
    write(profile / "sessions.json", dict(version=1, selected=selected, sessions=sessions))
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", AGENTAPP_DATA_DIR=str(profile),
               AGENTAPP_CODEX_EXE=str(root / "no-native-process"))
    ledger = profile / "fixture-rollouts.json"
    for stage in ("create", "resume", "restore"):
        if stage == "restore":
            # The host strips GIT_* before enumeration. An unknown repository-local
            # fsync component makes Git warn while still listing all source files.
            project = root / "direct"
            subprocess.run(["git", "-C", project, "config", "--local", "core.fsync", "fixtureUnknown"],
                           env=git_env, check=True)
            probe = subprocess.run(["git", "--no-optional-locks", "-c", "core.fsmonitor=false",
                                    "--literal-pathspecs", "-C", project, "ls-files", "-z",
                                    "--cached", "--others", "--exclude-standard", "--exclude=.agentapp-scratch/", "--"],
                                   env=git_env, check=True, capture_output=True)
            assert probe.stderr and probe.stdout == b"main.go\0"
        result = subprocess.run([str(agent), "--plugin-dir=" + str(plugins)],
                                env=dict(env, AGENT_REQUIREMENTS_PASS=stage), capture_output=True, timeout=65)
        print(stage, result.returncode, (result.stdout + result.stderr).decode("utf-8", "replace")[-3000:], flush=True)
        assert result.returncode == 0 and b"Verified project requirements" in result.stdout, stage
        # Every Send, including an unintended automatic turn, is persisted by DispatchAdapter.
        sent = json.loads(ledger.read_bytes()) if ledger.exists() else {}
        if stage == "create":
            assert not sent, "Creating or browsing requirements started a turn"
            missing = {"debug": "hypothesis", "spec": "items"}
            for path in (profile / "session-work/history").glob("*.json"):
                record = json.loads(path.read_bytes())
                turn = record.get("turnId")
                if turn not in missing:
                    continue
                assert record["completed"] and record["workflow"]["mode"] == turn
                assert record["workflow"].pop(missing.pop(turn))
                write(path, record)
            assert not missing, missing
        elif stage == "resume":
            assert set(sent) == {selected["direct"]} and len(sent[selected["direct"]]) == 1, sent
            confirmed = sent
        else:
            assert sent == confirmed, "Restart replayed or changed the explicitly resumed turn"


if __name__ == "__main__":
    main(*map(Path, sys.argv[1:]))
