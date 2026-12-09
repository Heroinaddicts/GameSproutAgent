"""Exercise a 128K budget on a Responses endpoint with no input-count API."""
import itertools
import json


def budget_request(material, output_limit):
    return {
        "model": "optional-count-model",
        "instructions": "Follow these instructions. " + material["instructions"],
        "input": [
            {"role": "developer", "content": "Keep source identifiers."},
            {"role": "user", "content": "Inspect the previous result."},
            {"type": "function_call", "name": "lookup_source", "call_id": "previous-lookup",
             "arguments": json.dumps({"selector": material["arguments"]})},
            {"type": "function_call_output", "call_id": "previous-lookup",
             "output": "START " + material["receipt"] + " END"},
            {"role": "user", "content": [{"type": "input_text", "text": "Summarize: " + material["text"]}]},
        ],
        "tools": [{"type": "function", "name": "lookup_source",
                   "description": "Look up a source. " + material["schema"],
                   "parameters": {"type": "object", "properties": {"selector": {"type": "string"}},
                                  "required": ["selector"], "additionalProperties": False}}],
        "max_output_tokens": output_limit,
    }


def check_budget(guard, root):
    from OptionalRemoteCountTests import relay, upstream

    window = 131072
    material = dict.fromkeys(("instructions", "arguments", "receipt", "schema", "text"), "")
    # Distinct service-reported usage lets us match each response to its preflight receipt.
    service_usage = itertools.count(701)

    def response(_payload):
        return {"status": "completed", "output": [],
                "usage": {"input_tokens": next(service_usage), "output_tokens": 7}}

    missing = {"error": {"type": "not_found_error", "message": "Not Found"}}
    with upstream(root, "budget", count_status=404, count_body=missing, response_body=response) as peer, \
            relay(guard, root, peer, target=window, window=window) as r:
        def accepted(payload):
            before = len(peer.records)
            status, reply = r.request(payload)
            assert status == 200, (status, reply)
            inference, = [record for record in peer.records[before:] if record["path"].endswith("/responses")]
            sent = inference["body"]
            actual = inference["response"]["usage"]
            assert reply["usage"] == actual, (reply, actual)
            usage = r.wait_event("usage", input=actual["input_tokens"], output=actual["output_tokens"])
            checked = r.wait_event("checked", requestId=usage["requestId"])
            assert checked["countMode"] == "estimate" and not checked["rejected"], checked
            assert checked["effective"] == window, checked
            assert 0 < checked["input"] <= window - checked["reserve"], checked
            assert checked["input"] != actual["input_tokens"], (checked, usage)
            assert sent["max_output_tokens"] == min(payload["max_output_tokens"], checked["reserve"]), checked
            return sent, checked

        previous = 0
        # Grow one field at a time. Checking only forwarded content could miss a field omitted by the estimator.
        for name, kib in ((None, 0), ("instructions", 4), ("arguments", 8), ("receipt", 8),
                          ("schema", 8), ("text", 16), ("unicode", 16)):
            if name == "unicode":
                # Same number of characters as the preceding ASCII request, with a larger UTF-8 representation.
                material["text"] = "验收🌲🚦" * (256 * kib)
            elif name:
                material[name] = "0123456789ABCDEF" * (64 * kib)
            payload = budget_request(material, window if name in ("text", "unicode") else 37)
            sent, checked = accepted(payload)
            assert checked["input"] > previous, (name, previous, checked)
            previous = checked["input"]
            assert sent["instructions"] == payload["instructions"] and sent["tools"] == payload["tools"]
            # The relay pins the current host context immediately after the developer message.
            assert sent["input"][:1] + sent["input"][2:] == payload["input"], name
            assert checked["trimmed"] == 0 and 0 < sent["max_output_tokens"] < window, checked

        oversized = "0123456789ABCDEF" * 131072
        payload = budget_request({**material, "receipt": oversized}, 37)
        sent, checked = accepted(payload)
        original = payload["input"]
        history = sent["input"][:1] + sent["input"][2:]
        assert history[:3] == original[:3] and history[4:] == original[4:]
        receipt = history[3]
        assert receipt["type"] == "function_call_output" and receipt["call_id"] == history[2]["call_id"]
        assert checked["trimmed"] > 0 and len(receipt["output"]) < len(original[3]["output"]), checked
        assert receipt["output"].startswith("START ") and receipt["output"].endswith(" END")

        before = len(peer.records)
        status, reply = r.request(budget_request({**material, "text": oversized}, 37))
        assert status == 400, (status, reply)
        assert all(not record["path"].endswith("/responses") for record in peer.records[before:])
        rejected = r.wait_event("checked", rejected=True)
        assert rejected["countMode"] == "estimate", rejected
        assert rejected["input"] + rejected["reserve"] > rejected["effective"] == window, rejected

        payload = budget_request(material, 37)
        payload["input"][-1]["content"].append({"type": "input_file", "file_id": "file-fixture-reference"})
        before = len(peer.records)
        status, reply = r.request(payload)
        assert status == 400, (status, reply)
        assert all(not record["path"].endswith("/responses") for record in peer.records[before:])
        error = r.wait_event("error")
        assert error["decision"] and error["requestId"] != rejected["requestId"], error
