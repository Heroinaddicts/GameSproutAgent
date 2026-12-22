"""Ordered, independently verified REA documents for approved Windows interop pairs."""
from hashlib import sha256
import json
import os
from pathlib import Path
import tempfile


def unique(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("Duplicate manifest key")
    return result


def inputs(api, args):
    host = api.dotnet
    manifest = host.data_path(args.manifest, {".json"})
    output = host.data_path(args.output, None, new=True)
    for path in (manifest, output):
        api.backend.check_directory(path.parent)
    raw = host.read_input(manifest, 1024 * 1024)
    plan = json.loads(raw.decode("utf-8"), object_pairs_hook=unique)
    if (not isinstance(plan, dict) or set(plan) != {"pairs"} or not isinstance(plan["pairs"], list)
            or not 1 <= len(plan["pairs"]) <= 16 or not 1 <= args.batch_size <= 256):
        raise api.Refused("Use 1-16 input pairs and a batch size of 1-256 observations")
    jobs, identities = [], set()
    count = total = 0
    for pair in plan["pairs"]:
        if (not isinstance(pair, dict) or set(pair) != {"assembly", "library", "exports"}
                or not all(isinstance(pair[k], str) for k in ("assembly", "library"))):
            raise api.Refused("Each pair requires only assembly, library and exports")
        names = pair["exports"]
        api.check_names(names, 1024)
        count += len(names)
        left = host.data_path(pair["assembly"], {".dll", ".exe"})
        right = host.data_path(pair["library"], {".dll"})
        for path in (left, right):
            api.backend.check_directory(path.parent)
            total += host.standalone(path).st_size
        if left == right or count > 1024 or total > 256 * 1024 * 1024:
            raise api.Refused("Select distinct files within the 1024-export and 256 MiB limits")
        hashes = tuple(sha256(host.read_input(p, host.ASSEMBLY_LIMIT)).hexdigest() for p in (left, right))
        if hashes in identities or hashes[0] == hashes[1]:
            raise api.Refused("Use each distinct managed and native input pair once")
        identities.add(hashes)
        jobs.append((left, right, names, hashes))
    return manifest, raw, output, jobs


def write(path, payload):
    with path.open("xb") as stream:
        stream.write(payload)
        stream.flush()
        os.fsync(stream.fileno())


def prepare(api, args, package, installed, plan):
    manifest, raw, output, jobs = plan
    host = api.dotnet
    parent = api.private_parent(host.ROOT, installed.parent)
    index = dict(manifestSha256=sha256(raw).hexdigest(), pairs=[])
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".publish-") as draft:
        bundle = Path(draft) / "documents"
        bundle.mkdir()
        api.backend.check_directory(bundle)
        with tempfile.TemporaryDirectory(dir=parent, prefix="interop-") as private:
            tools = Path(private) / "tools"
            node = api.stage(installed, tools)
            for no, (left, right, names, hashes) in enumerate(jobs, 1):
                pair = dict(pair=no, managedSha256=hashes[0], nativeSha256=hashes[1], batches=[])
                index["pairs"].append(pair)
                work = Path(private) / str(no)
                files, home = work / "input", work / "home"
                files.mkdir(parents=True)
                home.mkdir()
                assembly, library = files / "assembly.bin", files / right.name
                for src, dst, digest in zip((left, right), (assembly, library), hashes):
                    data = host.read_input(src, host.ASSEMBLY_LIMIT)
                    if sha256(data).hexdigest() != digest:
                        raise api.Refused("An input changed before verification")
                    write(dst, data)

                def emit(payload, facts, receipt, indexes):
                    number = len(pair["batches"]) + 1
                    filename = f"pair-{no:02}-batch-{number:04}.json"
                    if not 0 < len(payload) <= host.DOCUMENT_LIMIT:
                        raise api.Refused("An individual document exceeds the publication limit")
                    write(bundle / filename, payload)
                    pending = (facts["coverage"] != "complete-within-inputs" or facts["unresolved"] > 0
                               or facts["native_body_unresolved"] > 0 or facts["accepted"] < len(indexes))
                    pair["batches"].append(dict(batch=number, exportIndexes=indexes, file=filename,
                                                bytes=len(payload), sha256=sha256(payload).hexdigest(),
                                                verificationId=receipt, pending=pending, **facts))

                with api.service_for(package, node, tools, files, home) as service:
                    api.collect(service, assembly, hashes[0], library, hashes[1], names,
                                emit=emit, batch_size=args.batch_size)
                if sorted(i for part in pair["batches"] for i in part["exportIndexes"]) != list(range(1, len(names) + 1)):
                    raise api.Refused("Incomplete batch coverage")
        for left, right, _, hashes in jobs:
            for path, digest in zip((left, right), hashes):
                if sha256(host.read_input(path, host.ASSEMBLY_LIMIT)).hexdigest() != digest:
                    raise api.Refused("An input changed during verification")
        if host.read_input(manifest, 1024 * 1024) != raw:
            raise api.Refused("The input plan changed during verification")
        index_bytes = api.encode(index)
        write(bundle / "index.json", index_bytes)
        api.backend.check_directory(bundle)
        api.backend.check_directory(output.parent)
        bundle.rename(host.data_path(args.output, None, new=True))  # Windows: no replace.
    return dict(ok=True, operation="verify_managed_native_boundaries", indexSha256=sha256(index_bytes).hexdigest(),
                pairs=len(jobs), batches=sum(len(pair["batches"]) for pair in index["pairs"]),
                pending=any(row["pending"] for pair in index["pairs"] for row in pair["batches"]))
