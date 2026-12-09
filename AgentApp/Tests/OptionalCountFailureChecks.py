"""Verify that optional remote counting preserves failures and real token budgets."""
import json
from urllib.parse import urlsplit


def check_failures(guard, root):
    from OptionalRemoteCountTests import relay, upstream

    root.mkdir(parents=True, exist_ok=True)
    statuses = []
    request = {"model": "optional-count-model", "input": "Read the synthetic inventory record."}
    with upstream(root, "strict", count_status=200, count_body={"input_tokens": 6136}) as peer:
        count_path = urlsplit(peer.url).path.rstrip("/") + "/responses/input_tokens"
        inference_path = urlsplit(peer.url).path.rstrip("/") + "/responses"
        with relay(guard, root, peer, target=8192, window=65536) as service:
            failures = [(401, "Invalid API key"), (402, "Insufficient credit"), (403, "Permission denied"),
                        (404, "Model not found"), (429, "Rate limit exceeded"), (500, "Internal server error"),
                        (501, "Upstream engine failed"), (502, "Upstream proxy failure"),
                        (503, "Service unavailable"), (550, "Unclassified upstream error")]
            for http, reason in failures:
                error_type = "not_found_error" if http == 404 else "http_error"
                peer.count_status, peer.count_body = http, {"error": {"type": error_type, "message": reason}}
                start = len(peer.records)
                status, result = service.request(request)
                records = peer.records[start:]
                assert status >= 400 and (status == http or str(http) in result["error"]["message"]), (http, status, result)
                assert [(r["path"], r["status"]) for r in records] == [(count_path, http)], (http, records)
                statuses.append({"count_status": http, "reason": reason, "result": status, "inferences": 0})

            # The short prompt cannot reach this boundary under a byte or character estimate.
            # For an 8192 target, the relay reserves 2048 output tokens and eight tokens of overhead.
            for count, accepted in ((6136, True), (6137, False)):
                peer.count_status, peer.count_body = 200, {"input_tokens": count}
                start = len(peer.records)
                status, result = service.request(request)
                records = peer.records[start:]
                assert (status == 200 if accepted else status >= 400 and result.get("error")), (count, status, result)
                paths = [r["path"] for r in records]
                assert paths == ([count_path, inference_path] if accepted else [count_path]), (count, paths)
                checked = service.wait_event("checked", input=count, effective=8192, reserve=2048, rejected=not accepted)
                assert checked.get("countMode") == "exact", checked
                if accepted:
                    assert records[-1]["body"]["max_output_tokens"] == 2048
                statuses.append({"input_tokens": count, "mode": "exact", "result": status, "inferences": int(accepted)})

            peer.count_status = 501
            peer.count_body = {"error": {"code": "unsupported_endpoint", "message": "Token counting is not implemented"}}
            start = len(peer.records)
            status, reply = service.request(request)
            records = peer.records[start:]
            assert status == 200 and [(r["path"], r["status"]) for r in records] == [
                (count_path, 501), (inference_path, 200)], (status, reply, records)
            service.wait_event("checked", countMode="estimate", rejected=False)
            statuses.append({"count_status": 501, "reason": "unsupported_endpoint", "mode": "estimate",
                             "result": status, "inferences": 1})
    (root / "strict-outcomes.json").write_text(json.dumps(statuses, indent=2), encoding="utf-8")
