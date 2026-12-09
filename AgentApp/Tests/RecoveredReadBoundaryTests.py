"""Exercise receipt boundaries using the recovered-read relay fixture and its real outbound requests."""
import json

from TicketWorkStateTests import digest, fixture_path, relay_process, save


def exercise(script, root, backend):
    from RecoveredReadTests import RecoveredReadFixture, menu, tool_call, work_state

    f = RecoveredReadFixture(root, backend)
    prior, turn = "morning", "recovered"
    f.dispatch(turn, resumed_from=prior)
    f.read("prior-source", prior, 1, 120)
    compacted = [{"type": "compaction", "encrypted_content": "fixture-compaction"}, *f.opening(turn)]
    small = {"path": f.path, "start_line": 71, "line_count": 2}
    other = "src/secondary.cpp"
    text = "int independent_fixture_value = 62;"
    data = (text + "\n").encode()
    fixture_path(f.workspace / other).write_bytes(data)

    def ask(endpoint, key, name, args):
        choice = tool_call(key, name, args)
        code, body, forwarded = f.send(endpoint, turn, compacted, reply=choice)
        save(root / f"observed-{key}.json", {"status": code, "body": body, "forwarded": forwarded})
        assert code == 200 and body["output"] == [choice], (code, body)
        return forwarded

    def probe_repeat(endpoint, key, args):
        repeat = tool_call(key, "ticket_read_file", args)
        code, body, forwarded = f.send(endpoint, turn, compacted, reply=repeat)
        save(root / f"observed-{key}.json", {"status": code, "body": body, "forwarded": forwarded})
        return code, body, forwarded

    with relay_process(script, root, backend) as endpoint:
        inspect = {"next": "inspect", "reason": "Recover two exact lines not retained after restart."}
        ask(endpoint, "focus-read", "ticket_checkpoint", inspect)
        compacted.extend(f.record("focus-read", turn, "ticket_checkpoint", inspect, {"ok": True, **inspect}))
        ask(endpoint, "recover-page", "ticket_read_file", small)
        compacted.extend(f.read("recover-page", turn, 71, 72))
        code, body, forwarded = probe_repeat(endpoint, "another-covered-read", small)
        assert code == 400 and body.get("error", {}).get("message"), ("repeat missing range feedback", code, body)
        recovered, = work_state(forwarded)["reads"]
        assert recovered["path"] == f.path and recovered["version"] == f.version
        assert recovered.get("requested_range") == [71, 72] and recovered["missing_ranges"] == []
        exact = {n: line for section in recovered["exact_excerpts"]
                 for n, line in enumerate(section["text"].split("\n"), section["start_line"])}
        assert [exact[n] for n in (71, 72)] == f.lines[70:72]

        # One replayed file must not close discovery of the rest of the assignment.
        for name, args in (("ticket_list_directory", {"path": "src"}),
                           ("ticket_find_files", {"pattern": "*.cpp"}),
                           ("ticket_search_text", {"query": "independent_fixture_value"})):
            actual = ask(endpoint, name, name, args)
            assert name in menu(actual) and "ticket_apply_patch" not in menu(actual)

        # Keep the actual decision and the menu in the error, without sending the prompt again.
        before = len(backend.forwarded)
        invalid = tool_call("outside-menu", "ticket_checkpoint", inspect)
        status, body, actual = f.send(endpoint, turn, compacted, reply=invalid)
        options = menu(actual)["ticket_checkpoint"]["parameters"]["properties"]["next"]["enum"]
        diagnostic = body["error"]["message"]
        assert status == 400 and len(backend.forwarded) == before + 1, (status, diagnostic, len(backend.forwarded) - before)
        assert "inspect" not in options and all(v in diagnostic for v in ["inspect", *options]), diagnostic

        # Submit a partial report directly at the read limit, without first choosing a checkpoint or delivering.
        reason = "The observations do not establish the acceptance criterion. The item remains incomplete."
        message = {"type": "message", "role": "assistant", "content": [{"type": "output_text", "text": reason}]}
        ledger = fixture_path(root / "collaborations" / f'{f.ticket["number"]}.json')
        before_report = ledger.read_bytes()
        code, body, sent = f.send(endpoint, turn, compacted, reply=message)
        save(root / "observed-direct-report.json", {"status": code, "body": body, "forwarded": sent})
        assert code == 200 and body["output"] == [message], (code, body)
        state = work_state(sent)
        assert state["ticket"]["phase"] == "running" and "delivery" not in state and "terminal_receipt" not in state
        published = menu(sent)
        assert published["collaboration_request"]["parameters"]["properties"]["action"]["enum"] == ["deliver"], published
        sign = tool_call("invalid-signature", "collaboration_request", {"action": "sign", "number": f.ticket["number"],
                                                                      "revision": f.revision, "delivery_version": 1})
        code, body, sent = f.send(endpoint, turn, compacted, reply=sign)
        save(root / "observed-rejected-signature.json", {"status": code, "body": body, "forwarded": sent})
        assert code == 400 and body.get("error"), (code, body)
        assert ledger.read_bytes() == before_report and all(e["action"] != "sign" for e in json.loads(before_report)["events"])

        # The new interval overlaps one replayed line and extends beyond the morning's last observed line.
        fresh = {"path": other, "start_line": 1, "line_count": 1}
        sent = ask(endpoint, "other-file", "ticket_read_file", fresh)
        assert "ticket_read_file" in menu(sent)
        unobserved = {"path": f.path, "start_line": 72, "line_count": 50}
        ask(endpoint, "new-line", "ticket_read_file", unobserved)
        f.record("other-file", turn, "ticket_read_file", fresh, {"ok": True, "path": other, "version": digest(data),
                 "next_line": 0, "lines": [{"number": 1, "text": text, "truncated": False}]})
        f.read("new-line", turn, 72, 121)

        # Bytes may change while the work order is suspended. The next prompt must first lose the old text,
        # and then regain only lines authenticated by a completed receipt for the replacement file.
        previous = f.lines[70]
        replacement = "int replacement_fixture_value = 95;"
        revised_data = ("\n".join([replacement] * 140) + "\n").encode()
        fixture_path(f.workspace / f.path).write_bytes(revised_data)
        compacted = [compacted[0], *f.opening(turn)]
        sent = ask(endpoint, "new-version", "ticket_read_file", small)
        reads = work_state(sent)["reads"]
        assert text in json.dumps(reads) and previous not in json.dumps(sent) and not any(r["path"] == f.path for r in reads)
        f.record("new-version", turn, "ticket_read_file", small,
                 {"ok": True, "path": f.path, "version": digest(revised_data),
                  "next_line": 73, "lines": [{"number": n, "text": replacement, "truncated": False} for n in (71,72)]})
        gap = {"next": "report", "reason": "The source observation does not establish the acceptance criterion."}
        sent = ask(endpoint, "gap-report", "ticket_checkpoint", gap)
        updated, = [r for r in work_state(sent)["reads"] if r["path"] == f.path]
        assert updated["version"] == digest(revised_data) and replacement in json.dumps(updated["exact_excerpts"])

        # Same actor, same thread, same on-disk file version, new revision. No current-revision read has occurred.
        f.ticket["events"].extend([{"action": "deliver", "paths": [], "actor": f.actor},
                                   {"action": "return", "note": "Please collect the missing evidence."}])
        f.revision = len(f.ticket["events"])
        old_turn, turn = turn, "reopened"
        f.dispatch(turn, resumed_from=old_turn)
        compacted = [compacted[0], *f.opening(turn)]
        sent = ask(endpoint, "new-revision", "ticket_read_file", small)
        state = work_state(sent)
        assert state["ticket"]["revision"] == f.revision and not state["reads"]
        assert replacement not in json.dumps(sent) and text not in json.dumps(sent)

        # Evict this file from the visible summary, while keeping its current-revision receipts on disk.
        f.version, f.lines = digest(revised_data), revised_data.decode().splitlines()
        f.read("revision-coverage", turn, 1, 100)
        f.read("revision-reread", turn, 31, 32)
        oldest = {"path": f.path, "start_line": 31, "line_count": 2}
        for i in range(9):
            path, line = f"src/neighbor-{i}.cpp", f"int neighbor_{i};"
            contents = (line + "\n").encode()
            fixture_path(f.workspace / path).write_bytes(contents)
            f.record(f"neighbor-{i}", turn, "ticket_read_file", {"path": path, "start_line": 1, "line_count": 1},
                     {"ok": True, "path": path, "version": digest(contents), "next_line": 0,
                      "lines": [{"number": 1, "text": line, "truncated": False}]})
        file_probe = probe_repeat(endpoint, "evicted-file", oldest)

        # Bring the file back into view, pushing its oldest disjoint replay past the range display limit.
        for lo in range(35, 71, 4):
            f.read(f"subsequent-reread-{lo}", turn, lo, lo + 1)
        range_probe = probe_repeat(endpoint, "evicted-range", oldest)
        for label, (code, body, _) in (("file", file_probe), ("range", range_probe)):
            assert code == 400 and body.get("error", {}).get("message"), ("read limit lost after eviction", label, code, body)
    print("PASS: bounded repeats after file/range eviction, independent reads, version/revision isolation, unsigned gap report")
