"""Count text Responses prompts with the renderer and tokenizer of the deployed Qwen."""
import json
import sys
from contextlib import redirect_stdout
from pathlib import Path


def make_counter(config_path):
    profile = json.loads(Path(config_path).read_text(encoding="utf-8-sig"))
    terminal = Path(profile["cwd"])
    sys.path[:0] = [str(terminal), str(terminal / "tools")]
    from serve import server
    from serve import responses
    import strata_tokenizer

    if profile.get("effort_position") == "end" or profile.get("codex_compaction_cache"):
        raise ValueError("The configured Strata prompt template options require a matching count service")
    directory = Path(profile["tokenizer"])
    load = lambda name: json.loads((directory / name).read_text(encoding="utf-8"))
    vocabulary = load("vocab.json")
    tokens = [None] * len(vocabulary)
    for word, token_id in vocabulary.items():
        tokens[token_id] = word
    config = load("tokenizer.json")
    tokenizer = strata_tokenizer.Tokenizer(tokens, (directory / "merges.txt").read_text(encoding="utf-8").split("\n"),
        load("token_type.json"), config.get("pre") or "qwen35", config.get("special_ids") or None)
    # No inference: this object supplies the context-size interface to Service.prepare.
    engine = server.MockEngine(tokenizer, "", max_context=2**30)
    service = server.Service(engine, tokenizer, server.ChatTemplate(directory / "chat_template.jinja"),
                             model_name=profile["model_name"])
    service.offline = True

    def count(req):
        if req.get("model") != profile["model_name"]:
            raise ValueError("Model differs from the local tokenizer profile")
        messages = responses.input_messages(req)
        for message in messages:
            parts = message.get("content")
            if isinstance(parts, list) and any(p.get("type") != "text" for p in parts):
                raise ValueError("This context budget supports Qwen text inputs only")
        tools, _, _ = responses.request_tools(req)
        force = service.force_text(server.forced_call(req.get("tool_choice"), tools))
        messages, _ = server.prepare_format(responses.text_format(req), messages, with_tools=bool(tools))
        # The gateway explicitly sets reasoning.effort before counting and forwarding.
        kw = responses.template_kwargs(req, {})
        ids, _, _ = service.prepare(messages, tools, kw, 1, force=force, req=req)
        return len(ids)
    return count


if __name__ == "__main__":
    with redirect_stdout(sys.stderr):
        count = make_counter(sys.argv[1])
    for line in sys.stdin.buffer:
        try:
            with redirect_stdout(sys.stderr):
                result = {"input_tokens": count(json.loads(line))}
        except Exception as exc:
            result = {"error": str(exc)}
        print(json.dumps(result, ensure_ascii=True), flush=True)
