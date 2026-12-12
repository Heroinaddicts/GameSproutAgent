"""Check when an official fine count may run, and when the relay must withhold inference."""


def check_boundaries(guard, root):
    from DeepSeekFineCountTests import FINE_PATH, MODEL, harness

    window, reserve = 131072, 16384
    input_limit = window - reserve - 8
    raw = input_limit - 1
    long_text = "合成文字" * 12000
    large = {"model": MODEL, "input": [{"role": "user", "content": [{"type": "input_text", "text": long_text}]}]}
    count_path, inference_path = "/v1/responses/input_tokens", "/v1/responses"

    def send(peer, label, payload, expected_status, paths):
        before, first_event = len(peer.records), len(peer.events)
        status, body = peer.request(payload)
        actual = [r["path"] for r in peer.records[before:]]
        print(f"{label}: HTTP {status}, upstream {actual}", flush=True)
        assert status == expected_status and actual == paths, (label, status, actual, body.get("error"))
        if status >= 400:
            assert body["error"]["message"], (label, body)
        return peer.events[first_event:]

    with harness(guard, root / "third-party", origin="https://api.deepseek.com.example.invalid/v1",
                 target=window, window=window) as peer:
        peer.count_status, peer.count_body = 404, {"error": {"type": "not_found_error", "message": "Not Found"}}
        rejected = send(peer, "third-party count unavailable", large, 400, [count_path])
        third_party, = [e for e in rejected if e.get("kind") == "checked"]
        assert third_party["rejected"] and third_party["input"] > input_limit, third_party
        recorded = {"type": "reasoning", "summary": [], "encrypted_content": "other-service-state"}
        peer.count_status, peer.count_body = 200, {"input_tokens": 30}
        send(peer, "other provider retains native history", {"model": MODEL, "input": [recorded, large["input"][0]]},
             200, [count_path, inference_path])
        assert recorded in peer.records[-1]["body"]["input"] and recorded in peer.records[-2]["body"]["input"]

    with harness(guard, root / "official", target=window, window=window) as peer:
        small = {"model": MODEL, "input": "Read the synthetic record."}
        events = send(peer, "small official request", small, 200, [inference_path])
        small_check, = [e for e in events if e.get("kind") == "checked"]
        assert not small_check["rejected"] and 0 < small_check["input"] < input_limit, small_check
        # Compaction can contain the only copy of prior messages and cannot be omitted like optional reasoning.
        snapshot = {"type": "compaction", "encrypted_content": "indispensable-history"}
        send(peer, "opaque compaction is retained and rejected by fixed-budget counting",
             {"model": MODEL, "input": [snapshot, {"role": "user", "content": "Continue."}]}, 400, [])

        for external in ({"type": "input_image", "image_url": "https://fixture.invalid/synthetic-image.png"},
                         {"type": "input_file", "file_id": "file-synthetic-reference"}):
            content = [*large["input"][0]["content"], external]
            payload = {"model": MODEL, "input": [{"role": "user", "content": content}]}
            refused = send(peer, external["type"], payload, 400, [])
            assert any(e["kind"] == "error" for e in refused) and all(e["kind"] != "checked" for e in refused), refused

        peer.fine_body = {"input_tokens": raw}
        events = send(peer, "fine count plus margin exceeds input budget", large, 400, [FINE_PATH])
        checked, = [e for e in events if e.get("kind") == "checked"]
        assert checked["rejected"] and checked["effective"] == window and checked["reserve"] == reserve, checked
        assert checked["countMode"] == "estimate" and checked["estimateSource"] == "service", checked
        assert raw <= input_limit < checked["input"], (raw, input_limit, checked)

        for code, message in ((401, "Invalid fixture key"), (429, "Rate limit exceeded"), (503, "Service unavailable")):
            peer.fine_status, peer.fine_body = code, {"error": {"message": message}}
            send(peer, f"fine count returned {code}", large, code, [FINE_PATH])
            assert peer.records[-1]["auth_matches"] and peer.records[-1]["response"] == peer.fine_body
        peer.fine_status, peer.fine_body = 200, {"input_tokens": 0}
        send(peer, "fine count returned zero for a nonempty request", large, 502, [FINE_PATH])
        assert third_party["estimateSource"] == small_check["estimateSource"] == "local"
