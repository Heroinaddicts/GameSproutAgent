"""Exercise a mapped project with the packaged Codex, an offscreen host and loopback responses."""

import argparse
from contextlib import contextmanager
import ctypes
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import secrets
import shutil
import stat
import tempfile
import threading

from SessionTaskFixture import temporary_directory
from CheckNativeBudgetWindows import Responses, encode, prepare_driver, run_round


def require(condition, message):
    if not condition:
        raise AssertionError(message)


class MappedPeer(Responses):
    def do_POST(self):
        peer = self.server
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/a/v1/responses/input_tokens":
            peer.counted.append(body["input"])
            return self.reply(encode({"input_tokens": 316}))
        if self.path != "/a/v1/responses" or len(peer.sent) >= 2:
            return self.send_error(400, "Unexpected request")
        peer.sent.append(body)
        label = peer.label
        if len(peer.sent) == 1:
            item = dict(type="function_call", status="completed", id="fc_" + label,
                        name="read_file", call_id="call_" + label,
                        arguments=json.dumps(dict(path="proof.txt", line_count=7)))
        else:
            item = dict(type="message", role="assistant", id="msg_" + label, status="completed",
                        content=[dict(type="output_text", text="ack-" + label)])
        result = dict(id="resp_" + item["id"], status="completed", output=[item],
                      usage=dict(input_tokens=316, output_tokens=7, total_tokens=323))
        if not body.get("stream"):
            return self.reply(encode(result))
        events = [{"type": "response.created", "response": {"id": result["id"]}},
                  {"type": "response.output_item.done", "item": item},
                  {"type": "response.completed", "response": result}]
        self.reply(b"".join(b"data: " + encode(event) + b"\n\n" for event in events), "text/event-stream")


def drive_type(path):
    require(path.is_absolute() and len(path.drive) == 2 and path.drive[1] == ":" and ".." not in path.parts,
            "Expected an absolute drive-letter path")
    return ctypes.windll.kernel32.GetDriveTypeW(path.anchor)


def checked_parent(parent):
    require(drive_type(parent) == 4, "Expected an existing mapped network drive")
    for entry in (*reversed(parent.parents), parent):
        info = entry.lstat()
        require(stat.S_ISDIR(info.st_mode) and not info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT,
                "The test parent must not traverse reparse points")
    # resolve() can change Z: into a UNC path. Use the latter only for comparison.
    share = Path(parent.anchor).resolve(strict=True)
    require(share.drive.startswith("\\\\") and parent.resolve(strict=True) == share / parent.relative_to(parent.anchor),
            "Could not verify the mapped drive identity")
    return share


@contextmanager
def mapped_project(parent):
    share = checked_parent(parent)
    folder = Path(tempfile.mkdtemp(prefix="agentapp-mapped-", dir=parent))
    identity = folder.lstat()

    def check():
        current = folder.lstat()
        require(checked_parent(parent) == share and os.path.samestat(identity, current) and
                not current.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT,
                "Mapped test project changed; refusing to access a replacement")

    try:
        check()
        yield folder, share.as_posix().rstrip("/"), check
    finally:
        check()
        shutil.rmtree(folder)


def check_host(agent, driver, root, peer, project):
    folder, share, verify = project
    command, env = prepare_driver(agent, driver, agent.parent / "codex-runtime/codex.exe", root)
    profile = root / "profile"
    home = profile / "codex"
    home.mkdir()
    (folder / ".fixture").touch(exist_ok=False)
    config = ('check_for_update_on_startup=false\nproject_root_markers=[".fixture"]\n'
              '[analytics]\nenabled=false\n[features]\nplugins=false\n'
              f'[projects.{json.dumps(str(folder), ensure_ascii=False)}]\ntrust_level="trusted"\n')
    (home / "config.toml").write_text(config, encoding="utf-8")
    projects = [dict(id="a", name="a", path=folder.as_posix())]
    registry = profile / "projects.json"
    registry.write_bytes(encode(dict(version=1, activeProject="a", executionMode="serial", projects=projects)))
    model = dict(id="provider-a", name="a", model="fixture-a", contextWindow=131072, maxOutputTokens=16384,
                 baseUrl=f"http://127.0.0.1:{peer.server_port}/a/v1")
    (profile / "model-services.json").write_bytes(encode(dict(version=2, defaultId=model["id"], profiles=[model])))

    thread = None
    turns = set()
    for number, label in enumerate(("check-a-first", "check-a-resume"), 1):
        verify()
        marker = secrets.token_hex(20)
        with (folder / "proof.txt").open("x", encoding="ascii") as output:
            output.write(marker + "\n")
        peer.sent, peer.counted, peer.label = [], [], label
        env["AGENT_BATCH_PROMPT"] = label
        run_round(command, env, root, peer, number)
        verify()
        (folder / "proof.txt").unlink()
        require(len(peer.sent) == 2 and peer.counted == [body["input"] for body in peer.sent],
                "Expected one tool call and one final answer, each counted once")
        first, second = peer.sent
        require(label in str(first["input"]) and any(tool.get("name") == "read_file" for tool in first["tools"]),
                "Missing user message or native read_file registration")
        if thread:
            require("ack-check-a-first" in str(first["input"]), "Missing prior turn in resumed native input")
        require(any(item.get("type") == "function_call_output" and item.get("call_id") == "call_" + label
                    and marker in str(item["output"]) for item in second["input"]), "Missing fresh read_file receipt")
        session, = json.loads((profile / "sessions.json").read_bytes())["sessions"]
        require(session["projectId"] == "a" and session["threadId"] and thread in (None, session["threadId"]),
                "The original native thread was not retained")
        thread = session["threadId"]
        entry, = json.loads(registry.read_bytes())["projects"]
        require(Path(entry["path"]) == folder and entry["rootDriveIdentity"].casefold() == share.casefold(),
                "Project drive spelling or share identity was lost")
        records = [json.loads(p.read_bytes()) for p in (profile / "project-tool-runs").glob("*/*.json")]
        require(len(records) == number, "Unexpected or replayed tool execution")
        call, = [record for record in records if record["id"] == "call_" + label]
        require(call["thread"] == thread and call["turn"] and call["turn"] not in turns and
                call["name"] == "read_file" and call["status"] == "completed" and marker in call["output"] and
                Path(call["cwd"]) == folder and call["rootDriveIdentity"].casefold() == share.casefold(),
                "Tool receipt does not match its native turn, mapped workspace and file")
        turns.add(call["turn"])
        print("PASS mapped main session", label, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent", type=Path)
    parser.add_argument("driver", type=Path)
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--mapped-root", type=Path, required=True)
    args = parser.parse_args()
    if os.name != "nt" or not __debug__:
        parser.error("Requires Windows and enabled Python assertions")
    agent, driver = args.agent.resolve(strict=True), args.driver.resolve(strict=True)
    require(agent.name.casefold() == "agentapptesthost.exe" and driver.name.casefold() == "znativememoryisolationview.dll",
            "Expected the isolated test host and its memory isolation fixture")
    scratch = args.scratch.resolve()
    require(drive_type(scratch) == 3, "The scratch directory must be on a local fixed drive")
    scratch.mkdir(parents=True, exist_ok=True)
    with temporary_directory(dir=scratch) as local, mapped_project(args.mapped_root) as project:
        with ThreadingHTTPServer(("127.0.0.1", 0), MappedPeer) as peer:
            worker = threading.Thread(target=peer.serve_forever, daemon=True)
            worker.start()
            try:
                check_host(agent, driver, Path(local), peer, project)
            finally:
                peer.shutdown()
                worker.join()


if __name__ == "__main__":
    main()
