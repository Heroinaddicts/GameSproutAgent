// Embedded in the tool plugin and evaluated with the pinned REA package as cwd.
// Only the host supplies the module paths. The target has no path in this process.
import { createHash } from "node:crypto";
import { isUtf8 } from "node:buffer";
import { parseExecutableHeader } from "./dist/domain/binaryTarget.js";
import { printableAscii } from "./dist/domain/printableAscii.js";
import { bufferByteSource } from "./dist/domain/byteSource.js";

const maxBytes = 32 * 1024 * 1024;
const maxItem = 240;

async function inspect() {
    const chunks = [];
    let size = 0;
    for await (const chunk of process.stdin) {
        size += chunk.length;
        if (size > maxBytes + 2048) throw Error();
        chunks.push(chunk);
    }
    const packet = Buffer.concat(chunks);
    const split = packet.indexOf(10);
    if (split < 1 || split > 2048) throw Error();
    const { view, limit, query, length } = JSON.parse(packet.toString("utf8", 0, split));
    const data = packet.subarray(split + 1);
    if (length !== data.length || length > maxBytes || !Number.isInteger(limit) || limit < 1 || limit > 64 ||
        typeof query !== "string" || query.length > 128) throw Error();

    const artifact = { path: "input", bytes: length, sha256: createHash("sha256").update(data).digest("hex") };
    const header = parseExecutableHeader(data, process.arch);
    let format = header.ok ? header.value.format : null;
    if (!format) {
        const { recognizeBoundedArtifactFormat } = await import("./dist/domain/artifactFormatRecognition.js");
        format = recognizeBoundedArtifactFormat({ prefix: data.subarray(0, 65536), fileSize: length }) ??
            (length && isUtf8(data) && !data.includes(0) ? "text" : "raw");
    }
    const label = [format.toUpperCase(), header.ok ? header.value.architecture : null, length + " bytes"]
        .filter(Boolean).join(" · ");
    const needle = query.toLowerCase();
    const items = [];
    let truncated = false;
    function add(value) {
        if (!value) return true;
        const line = value.replace(/[\p{C}\u2028\u2029]/gu, " ").trim();
        const folded = needle ? line.toLowerCase() : line;
        const hit = folded.indexOf(needle);
        if (!line || hit < 0) return true;
        if (items.length === limit) { truncated = true; return false; }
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
        return true;
    }
    if (view === "overview") {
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
    return { ok: true, summary: label + " · " + view + " · " + items.length + " shown", items, truncated };
}

try {
    process.stdout.write(JSON.stringify(await inspect()));
} catch (error) {
    // Never include exceptions, environment details or runtime paths in a receipt.
    process.stdout.write(JSON.stringify({ ok: false, code: error?.failure?.kind === "limit" ? "PARSE_LIMIT" : "PARSE_FAILED" }));
}
