"""Compare Responses counting with inference usage on Basalt's CPU-only scripted test server."""
from pathlib import Path
import sys


def check(source):
    sys.path.insert(0, str(source))
    from serve.tests.test_responses import Server

    tool = {"type": "function", "name": "lookup_record", "description": "Read a synthetic inventory record.",
            "parameters": {"type": "object", "properties": {"key": {"type": "string"}}, "required": ["key"]}}
    question = {"role": "user", "content": "Inspect the synthetic inventory."}
    followup = {"role": "user", "content": "Summarize the receipt."}
    history = [
        {"type": "function_call", "call_id": "qa_call", "name": tool["name"], "arguments": '{"key":"q17"}'},
        {"type": "function_call_output", "call_id": "qa_call", "output": "Synthetic record q17: quantity 4."},
    ]
    request = {"model": "basalt", "instructions": "Use only these synthetic inventory receipts.",
               "input": [question, *history, followup], "tools": [tool], "tool_choice": "auto",
               "reasoning": {"effort": "low"}, "parallel_tool_calls": False,
               "text": {"format": {"type": "text"}}, "max_output_tokens": 64}
    cases = {"full": request, "without_tools": {key: value for key, value in request.items() if key != "tools"},
             "without_history": {**request, "input": [question, followup]}}
    # Basalt's Responses HTTP fixture binds port zero and uses ByteTokenizer + MockEngine.
    fixture = Server()
    fixture.setUp()
    counts = {}
    try:
        for name, body in cases.items():
            status, count = fixture.post(body, "/v1/responses/input_tokens")
            assert status == 200, (name, status, count)
            status, response = fixture.post(body, "/v1/responses")
            assert status == 200, (name, status, response)
            usage = response["usage"]["input_tokens"]
            counts[name] = count["input_tokens"]
            print(f"{name}: counter={counts[name]}, usage.input_tokens={usage}", flush=True)
            assert counts[name] == usage, (name, counts[name], usage)
        assert counts["full"] > counts["without_tools"], counts
        assert counts["full"] > counts["without_history"], counts
    finally:
        fixture.tearDown()
        fixture.svc.stop()


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve())
