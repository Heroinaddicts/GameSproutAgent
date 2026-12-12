"""Offline app-server workload. Commands are protocol records only."""
import time


def emit_commands(thread, turn, label, root, send, wait, stop):
    wait("ready")
    total = 60 if label == "interrupt" else int(label.split("-")[1])
    output = "return value // 数据库连接、任务完成回调及网络线程\n" * 35
    envelope = {"threadId": thread, "turnId": turn}
    for index in range(total):
        if stop.is_set():
            return
        key = f"{label}-item-{index}"
        command = {"id": key, "type": "commandExecution", "cwd": str(root / "project"),
                   "command": f"inspect {key} " + ("文件名/目录/第三方接口 " * 15)}
        send({"method": "item/started", "params": {**envelope, "item": {**command, "status": "inProgress"}}})
        for part in (output[:70], output[70:]):
            send({"method": "item/commandExecution/outputDelta",
                  "params": {**envelope, "itemId": key, "delta": part}})
        send({"method": "item/completed", "params": {**envelope, "item": {
            **command, "aggregatedOutput": output, "exitCode": 0, "status": "completed"}}})
        if index % 10 == 9:
            time.sleep(.02)
    if label == "interrupt":
        return  # Keep this turn live until the desktop sends turn/interrupt.
    send({"method": "item/completed", "params": {**envelope, "item": {
        "id": f"answer-{turn}", "type": "agentMessage", "phase": "final_answer", "text": "verified " + label}}})
    send({"method": "turn/completed", "params": {"threadId": thread, "turn": {"id": turn, "status": "completed"}}})
