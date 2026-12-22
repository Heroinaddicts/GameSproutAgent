"""Explicit, offline, read-only REA comparison of a managed library and its rebuild."""
import argparse
import hashlib
import json
from pathlib import Path
import tempfile

from CheckReaManaged import VERIFY


COMPARE = "compare_managed_members"
INPUTS = ("Original.dll", "Rebuilt.dll", "Observations.json")


def counts(rows, expected):
    result = {}
    for row in rows:
        key, separator, value = row.partition("=")
        assert separator and key in expected and key not in result and value.isascii() and value.isdecimal()
        result[key] = int(value)
    assert result.keys() == set(expected)
    return result


def exercise(root, tools, call):
    spec, = tools
    assert spec["name"] == "rea_inspect"
    assert {VERIFY, COMPARE} <= set(spec["inputSchema"]["properties"]["view"]["enum"])
    original, rebuilt, material = INPUTS
    digests = {name: hashlib.sha256((root / "p" / name).read_bytes()).hexdigest() for name in INPUTS}

    def inspect(operation, other, labels):
        reply = call(operation, dict(view=operation, path=original, other=other, limit=64), False)
        assert reply["engine"] == "REA" and reply["provider"] == "rea-mcp"
        assert reply["view"] == reply["official_tool"] == operation
        assert reply["offset"] == 0 and "next_offset" not in reply and reply["cache_hit"] is False
        items = reply["items"]
        assert items[:2] == [f"{label} SHA-256 {digests[key]}" for label, key in zip(labels, (original, other))]
        return items[2:]

    rows = inspect(VERIFY, material, ("程序集", "资料"))
    coverage = rows[0].removeprefix("coverage=")
    assert rows[0].startswith("coverage=") and coverage in {"partial", "complete-within-inputs", "unknown"}
    boundary = counts(rows[1:], ("total", "accepted", "unsupported", "symbols", "pinvoke_imports_total",
                                 "native_implementations_total", "verified", "inferred", "unresolved",
                                 "contradicted", "native_body_unresolved"))
    assert boundary["accepted"] + boundary["unsupported"] == boundary["total"] == len(
        json.loads((root / "p" / material).read_bytes())["native_observations"])
    assert boundary["accepted"] >= 1 and boundary["verified"] >= 1, boundary
    classified = sum(boundary[k] for k in ("verified", "inferred", "unresolved", "contradicted"))
    assert classified == boundary["pinvoke_imports_total"]
    rows = inspect(COMPARE, rebuilt, ("基准", "对比"))
    assert rows[0].startswith(".NET")
    comparison = counts(rows[1:6], ("unchanged", "changed", "added", "removed", "unknown"))
    assert len(rows) == 6 or (len(rows) == 7 and rows[-1].startswith("Coverage "))
    assert comparison["unchanged"] + comparison["changed"] > 0, comparison
    return dict(sha256=digests, coverage=coverage, boundaries=boundary, members=comparison)


if __name__ == "__main__":
    from CheckRea import check
    from DesktopFixture import test_host

    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("agent", "driver", "peer", "scratch", "assembly", "rebuilt", "observations"):
        parser.add_argument("--" + option, type=Path, required=True)
    args = parser.parse_args()
    if any(path.drive.startswith("\\") for path in vars(args).values()):
        parser.error("Use local paths for the test host, scratch directory and inputs")
    args.agent = test_host(args.agent)
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="rea-project-") as folder:
        root = Path(folder)
        (root / "p").mkdir()
        sources = (args.assembly, args.rebuilt, args.observations)
        assert not args.assembly.samefile(args.rebuilt), "Provide the new assembly separately"
        snapshots = {}
        for name, path in zip(INPUTS, sources):
            path = path.absolute()
            info = path.lstat()
            limit = 4 if name.endswith(".json") else 32
            if (path.resolve(strict=True) != path or not path.is_file() or info.st_nlink != 1
                    or path.suffix.lower() != Path(name).suffix or not 0 < info.st_size <= limit * 1024 * 1024):
                parser.error("Expected standalone local managed files and an observations document")
            data = path.read_bytes()
            assert len(data) == info.st_size
            (root / "p" / name).write_bytes(data)
            snapshots[path] = (name, hashlib.sha256(data).digest(), info.st_mtime_ns)
        try:
            check(args, root, "managed-project")
        finally:
            for path, (name, digest, stamp) in snapshots.items():
                assert path.stat().st_mtime_ns == stamp and hashlib.sha256(path.read_bytes()).digest() == digest
                assert hashlib.sha256((root / "p" / name).read_bytes()).digest() == digest
