// Embedded in the tool plugin and evaluated with the pinned REA package as cwd.
// Only the host supplies the module paths. The target has no path in this process.
import { createHash } from "node:crypto";
import { isUtf8 } from "node:buffer";
import { parseExecutableHeader } from "./dist/domain/binaryTarget.js";
import { printableAscii } from "./dist/domain/printableAscii.js";
import { bufferByteSource } from "./dist/domain/byteSource.js";

const maxBytes = 32 * 1024 * 1024;
const maxItem = 240;

const clean = value => value.replace(/[\p{C}\u2028\u2029]/gu, " ").trim();

// Member and IL pages share REA's layout, ownership, nesting and decode budget.
// Read only declaration rows here. A body is requested only by the IL detail view.
async function managedDeclarations(bytes) {
    if (bytes?.[0] !== 0x4d || bytes[1] !== 0x5a) return null;
    const { readManagedPeLayout } = await import("./dist/domain/managed/managedPeReader.js");
    const { readManagedMetadataLayout } = await import("./dist/domain/managed/managedMetadataLayout.js");
    const { managedDecodeBudget } = await import("./dist/domain/managed/managedDecodeBudget.js");
    const { readTypeMemberListFacts } = await import("./dist/domain/managed/managedTypeMemberLists.js");
    const { readTypeDefinitions, parseTypes } = await import("./dist/domain/managed/managedMemberInspectorCore.js");
    const { memberDeclaringTypeRowLookup } = await import("./dist/domain/managed/managedMemberOwnership.js");
    const pe = readManagedPeLayout(bytes);
    if (pe.cliIssue) throw Error();
    if (!pe.cli) return null;
    const { rva, size } = pe.cli.metadata;
    const layout = readManagedMetadataLayout(bytes, pe.rvaToOffset(rva, size, "cli.metadata"), size);
    const count = table => layout.table(table)?.rowCount ?? 0;
    if (count(0) !== 1 || count(32) > 1) throw Error();
    const budget = managedDecodeBudget(layout);
    const issues = [];
    const members = readTypeMemberListFacts(bytes, layout);
    const defs = readTypeDefinitions(bytes, layout, issues, members);
    const parsed = parseTypes(bytes, layout, defs);
    if (issues.length || parsed.issues.length || parsed.unresolvedDefinitions.length) throw Error();
    const ownerFor = table => memberDeclaringTypeRowLookup(bytes, layout, table, members);
    return { bytes, pe, layout, count, budget, issues, defs, parsed, ownerFor };
}

async function inspect() {
    const chunks = [];
    let size = 0;
    for await (const chunk of process.stdin) {
        size += chunk.length;
        if (size > 2 * maxBytes + 2048) throw Error();
        chunks.push(chunk);
    }
    const packet = Buffer.concat(chunks);
    const split = packet.indexOf(10);
    if (split < 1 || split > 2048) throw Error();
    const request = JSON.parse(packet.toString("utf8", 0, split));
    chunks.length = 0;
    const { view, limit, query, length, other_length: otherLength = 0, offset: pageStart = 0 } = request;
    if (![length, otherLength, pageStart].every(n => Number.isInteger(n) && n >= 0 && n <= maxBytes) ||
        (view === "compare") !== Object.hasOwn(request, "other_length") ||
        packet.length !== split + 1 + length + otherLength ||
        !Number.isInteger(limit) || limit < 1 || limit > 64 ||
        typeof query !== "string" || query.length > 128) throw Error();
    const data = packet.subarray(split + 1, split + 1 + length);
    const other = view === "compare" ? packet.subarray(split + 1 + length) : null;

    if (view === "il") return inspectIl(data, request);
    const artifact = { path: "input", bytes: length, sha256: createHash("sha256").update(data).digest("hex") };
    const managed = typeof managedView === "function";
    const header = managed ? null : parseExecutableHeader(data, process.arch);
    let format = header?.ok ? header.value.format : null;
    if (!managed && !format && data.length >= 4 && data.readUInt32LE() === 0x6d736100) {
        const { hasWasmPreamble } = await import("./dist/rust/RustWasmImage.js");
        if (hasWasmPreamble(data)) format = "wasm";
    }
    if (!managed && !format) {
        const { recognizeBoundedArtifactFormat } = await import("./dist/domain/artifactFormatRecognition.js");
        format = recognizeBoundedArtifactFormat({ prefix: data.subarray(0, 65536), fileSize: length }) ??
            (length && isUtf8(data) && !data.includes(0) ? "text" : "raw");
    }
    const label = managed ? null : [format.toUpperCase(), header.ok ? header.value.architecture : null, length + " bytes"]
        .filter(Boolean).join(" · ");
    const needle = query.toLowerCase();
    const items = [];
    const directions = view === "compare" ? [] : undefined;
    let truncated = false, matched = 0, next;
    let summary;
    function add(value, direction) {
        if (!value) return true;
        const line = clean(value);
        const folded = needle ? line.toLowerCase() : line;
        const hit = folded.indexOf(needle);
        if (!line || hit < 0) return true;
        if (matched++ < pageStart) return true;
        if (items.length === limit) {
            truncated = true;
            next = pageStart + items.length;
            return false;
        }
        if (line.length > maxItem) truncated = true;
        let start = 0;
        if (line.length > maxItem && hit + needle.length > maxItem) {
            // Lowercasing a Unicode symbol name can expand it. Recover the original
            // offset only when necessary, without allocating a per-character map.
            let offset = hit;
            if (folded.length !== line.length) {
                offset = 0;
                let remaining = hit;
                for (const ch of line) {
                    remaining -= ch.toLowerCase().length;
                    if (remaining < 0) break;
                    offset += ch.length;
                }
            }
            const before = Math.max(0, Math.floor((maxItem - needle.length) / 2));
            start = Math.max(0, Math.min(offset - before, line.length - maxItem));
        }
        items.push(line.slice(start, start + maxItem).toWellFormed());
        if (directions) directions.push(direction);
        return true;
    }
    if (managed || typeof formatView === "function" || typeof packageView === "function") {
        const result = managed
            ? await managedView(data, request, other, add, artifact)
            : typeof packageView === "function" ? await packageView(data, request, artifact, format, add)
            : await formatView(data, request, artifact, format, add, header.value?.universalSlice);
        if (result.ok === false) return result;
        summary = result.summary;
    } else if (view === "overview") {
        add(label);
        add("SHA-256 " + artifact.sha256);
        let image;
        if (format === "pe") {
            const { readPeImage } = await import("./dist/domain/native/peImage.js");
            image = readPeImage(data);
        } else if (format === "elf") {
            const { readElfImage } = await import("./dist/domain/native/elfImage.js");
            image = readElfImage(data, "rea_inspect");
        }
        if (image) {
            add(image.bits + "-bit · " + image.byte_order + " endian · " + image.sections.length + " sections");
            for (const section of image.sections) if (!add(section.name)) break;
        }
    } else if (view === "strings") {
        // Project the package's printable-ASCII decoder into bounded, literal matches.
        // Skip credential-shaped rows and long opaque payloads before filtering.
        const sensitive = /(?:password|passwd|secret|api[_-]?key|access[_-]?token|authorization|bearer\s|private key|:\/\/[^/\s]*:.*@|[a-z0-9+/_-]{48,})/i;
        let start = 0;
        for (let end = 0; end <= length; ++end) {
            if (end < length && data[end] >= 32 && data[end] <= 126) continue;
            if (end - start > 4096) truncated = true;
            else if (end - start >= 4) {
                const line = printableAscii(data.subarray(start, end));
                if (!sensitive.test(line) && !add(line)) break;
            }
            start = end + 1;
        }
    } else {
        if (format !== "pe" && format !== "elf") return { ok: false, code: "UNSUPPORTED_FORMAT" };
        let report;
        if (view === "exports") {
            const { parseNativeExports } = await import("./dist/domain/native/nativeExportParser.js");
            report = parseNativeExports(data, artifact, { rows: 65536, textBytes: 4194304, structureBytes: 8388608 });
            for (const row of report.exports) if (!add(row.name ?? (row.ordinal != null ? "#" + row.ordinal : ""))) break;
        } else if (view === "imports" && format === "pe") {
            const { parsePeImportsFromHandle } = await import("./dist/native/pe/PeImportParser.js");
            report = await parsePeImportsFromHandle(bufferByteSource(data), artifact,
                { max_dlls: 4096, max_functions: 65536, max_text_bytes: 4194304 }, new AbortController().signal);
            libraries: for (const dll of [...report.imports, ...report.delay_imports]) {
                if (!dll.functions.length && !add(dll.name)) break;
                for (const fn of dll.functions)
                    if (!add((dll.name ?? "?") + "!" + (fn.name ?? "#" + fn.ordinal))) break libraries;
            }
        } else if (view === "imports") {
            const { parseElfDependenciesFromHandle } = await import("./dist/native/elf/ElfDependencyParser.js");
            report = await parseElfDependenciesFromHandle(bufferByteSource(data), artifact,
                { max_needed: 4096, max_versions: 16384, max_imports: 65536 }, async () => {});
            for (const row of [...report.needed, ...report.imports]) if (!add(row.name)) break;
        } else throw Error();
        if (report.coverage?.status === "partial") truncated = true;
    }
    return { ok: true, summary: summary ?? (label + " · " + view + " · " + items.length + " shown"), items, directions, truncated, next_offset: next };
}

try {
    process.stdout.write(JSON.stringify(await inspect()));
} catch (error) {
    // Never include exceptions, environment details or runtime paths in a receipt.
    const limit = error?.failure?.kind === "limit" || error?.issue?.code === "resource-limit";
    process.stdout.write(JSON.stringify({ ok: false, code: limit ? "PARSE_LIMIT" : "PARSE_FAILED" }));
}
