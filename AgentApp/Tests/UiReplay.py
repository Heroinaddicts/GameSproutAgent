"""Offline app-server workload. Commands are protocol records only."""
import json
import time

from NativeToolsFixture import native_item


def parallel_commands(root, envelope, send, wait):
    """Leave a command on the previous page while a later one finishes first."""
    def emit(method, **fields):
        send({"method":method, "params":{**envelope, **fields}})

    def start(key, command, output):
        item = {"id":key, "type":"commandExecution", "cwd":str(root / "project"), "command":command}
        emit("item/started", item={**item, "status":"inProgress"})
        emit("item/commandExecution/outputDelta", itemId=key, delta=output)
        return item

    first = start("parallel-build", "cmake --build engine", "Compiling engine 10%\rCompiling engine 40%")
    for i in range(24):
        emit("item/completed", item={"id":f"note-{i}", "type":"agentMessage", "phase":"commentary",
                                     "text":f"Inspecting module {i+1} of 24"})
    second = start("parallel-test", "ctest --test-dir core", "Checking core 5%\rChecking core 80%")
    wait("parallel-pair")
    emit("item/completed", item={**second, "status":"failed", "exitCode":17,
                                 "aggregatedOutput":"Checking core\nCore test failed"})
    wait("parallel-single")
    emit("item/completed", item={**first, "status":"completed", "exitCode":0,
                                 "aggregatedOutput":"Compiling engine\nEngine built"})
    wait("parallel-cleared")


def publish_parts(root, envelope, send, wait, tool):
    """Keep the same turn open while the UI observes real staging receipts."""
    wait("publication-start")
    groups = json.loads((root / "publication-plan.json").read_bytes())
    for group in groups:
        for key, name, args, ok in group:
            if args.get("final"):
                wait("publication-progress")
            reply = tool(envelope["threadId"], envelope["turnId"], key, name, args)
            assert reply["success"] is ok, (key, reply)
            text = reply["contentItems"][0]["text"]
            if "part" in args:
                part = args["part"]
                result = json.loads(text)
                assert result["ok"] and result["path"] == args["path"]
                if not args["final"]:
                    assert result["staged"] and result["part"] == part and result["next_part"] == part+1
                else:
                    assert result["output_path"]
            item = native_item(key, name, args, text, ok)
            send({"method": "item/completed", "params": {**envelope, "item": item}})


def emit_commands(thread, turn, label, root, send, wait, stop, tool):
    wait("ready")
    live = label == "inline"
    output = "return value // 数据库连接、任务完成回调及网络线程\n" * 35
    envelope = {"threadId": thread, "turnId": turn}
    publication = label == "请导出报告到 progress.md。"
    if publication or label in ("inline","parallel"):
        send({"method": "item/completed", "params": {**envelope, "item": {
            "id":"user-"+turn, "type":"userMessage", "content":[{"type":"text","text":label}]}}})
    if publication:
        publish_parts(root, envelope, send, wait, tool)
        total = 0
    elif label == "parallel":
        parallel_commands(root, envelope, send, wait)
        total = 0
    else:
        total = 2 if live else 60 if label == "interrupt" else int(label.split("-")[1])
    for index in range(total):
        if stop.is_set():
            return
        key = f"{label}-item-{index}"
        command = {"id": key, "type": "commandExecution", "cwd": str(root / "project"),
                   "command": f"inspect {key} " + ("文件名/目录/第三方接口 " * 15)}
        parts = (output[:70], output[70:])
        if live:
            # A distinct, untimed turn. The server cannot complete the command
            # until the visible timeline acknowledges each cumulative update.
            command["command"] = (
                r'"C:\Program Files\PowerShell\7\pwsh.exe" -NoProfile -Command cmake --build build --config Release'
                + "\n" + "\n".join(f'Write-Output "Checking build artifacts in component {i}"' for i in range(24))
                + '\nWrite-Output "end-of-script"',
                "git diff --check",
            )[index]
            parts = ("Compiling engine.cpp\n", "Linking sample.exe\n") if index == 0 else ()
            output = "".join(parts) + "Build complete." if parts else ""
        send({"method": "item/started", "params": {**envelope, "item": {**command, "status": "inProgress"}}})
        for number, part in enumerate(parts):
            send({"method": "item/commandExecution/outputDelta",
                  "params": {**envelope, "itemId": key, "delta": part}})
            if live:
                wait(f"inline-delta-{number}")
        send({"method": "item/completed", "params": {**envelope, "item": {
            **command, "aggregatedOutput": output, "exitCode": 0, "status": "completed"}}})
        if index % 10 == 9:
            time.sleep(.02)
    if label == "interrupt":
        return  # Keep this turn live until the desktop sends turn/interrupt.
    send({"method": "item/completed", "params": {**envelope, "item": {
        "id": f"answer-{turn}", "type": "agentMessage", "phase": "final_answer", "text": "verified " + label}}})
    send({"method": "turn/completed", "params": {"threadId": thread, "turn": {"id": turn, "status": "completed"}}})
