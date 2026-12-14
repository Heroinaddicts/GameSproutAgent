// Part of the embedded REA runner. Only names, sizes and directory facts
// reach add(). Names are untrusted labels and are never resolved as paths.
async function formatView(data, request, artifact, format, add) {
    const { view } = request;
    const unsupported = { ok: false, code: "UNSUPPORTED_FORMAT" };
    const failed = { ok: false, code: "PARSE_FAILED" };
    const limited = { ok: false, code: "PARSE_LIMIT" };
    const structureBytes = 4 * 1024 * 1024;
    const hex = value => "0x" + value.toString(16);
    const sensitive = /password|passwd|secret|credential|api[_-]?key|token|authorization|bearer\s|private.key|keystore|wallet|[a-z0-9+_-]{48,}/i;
    const privatePath = /(?:^|[\\/])(?:\.\.|\.env|\.ssh|\.aws|\.gnupg|\.netrc|\.npmrc|id_rsa|id_ed25519|id_ecdsa)(?:[.\\/]|$)|\.(?:pem|key|pfx|p12|jks|kdbx|ppk)$|^[\\/]|[:\p{C}]/iu;
    const name = text => !text ? "?" : text.length > 4096 || sensitive.test(text) || privatePath.test(text)
        ? "[已隐藏]" : text;

    try {
        if (view === "sections") {
            let image, base = 0, label = format.toUpperCase();
            if (format === "pe") {
                const { readPeImage } = await import("./dist/domain/native/peImage.js");
                image = readPeImage(data);
            } else if (format === "elf") {
                const { readElfDirectoryFromBuffer, assertElfDeclaredRangesFromBuffer } =
                    await import("./dist/domain/native/nativeSectionDirectory.js");
                image = readElfDirectoryFromBuffer(data, "rea_inspect", { structureBytes });
                assertElfDeclaredRangesFromBuffer(data);
                // The null entry can hold extended counts, never a payload.
                image.sections = image.sections.filter(section => section.type !== 0);
            } else if (format === "mach-o" || format === "mach-o-universal") {
                const { readMachoImage } = await import("./dist/domain/apple/machoImage.js");
                let bytes = data;
                if (format === "mach-o-universal") {
                    const slice = parseExecutableHeader(data, process.arch).value?.universalSlice;
                    if (!slice) return failed;
                    base = slice.offset;
                    bytes = data.subarray(base, base + slice.size);
                }
                image = readMachoImage(bytes, structureBytes);
                label = "Mach-O · " + image.architecture + (base ? " 切片" : "");
            } else return unsupported;
            if (image.sections.length > 65536) return limited;
            for (const [index, section] of image.sections.entries()) {
                const range = section.declared_range ?? section;
                const size = section.raw_size ?? range.size;
                const stored = section.on_disk ?? section.file_backed;
                const offset = stored && size > 0 ? hex(base + Number(range.offset)) : "-";
                const row = "#" + (section.index ?? index) + " " + name(section.name) +
                    " · offset=" + offset + " · size=" + size + " bytes";
                if (!add(row)) break;
            }
            return { summary: label + " · " + image.bits + " 位 · " + image.sections.length + " 个节" };
        }
        if (view === "pe_resources" && format === "pe") {
            const { parsePeResourcesFromSource } = await import("./dist/domain/pe/peResourceInventory.js");
            const { resources } = await parsePeResourcesFromSource(bufferByteSource(data), artifact,
                { max_entries: 16384, max_metadata_bytes: structureBytes });
            const identity = field => field.kind === "id" ? "#" + field.id : name(field.name);
            for (const row of resources) {
                if (!add("type=" + identity(row.type) + " · name=" + identity(row.name) +
                    " · lang=" + identity(row.language) + " · " + row.payload.location.bytes + " bytes")) break;
            }
            return { summary: "PE · " + resources.length + " 个资源条目" };
        }
        if (view === "elf_notes" && format === "elf") {
            // Use the build-ID reader alone. Other notes can contain private
            // process state and are never projected into the result.
            const { readElfBuildIds } = await import("./dist/native/elf/ElfNoteParser.js");
            const report = readElfBuildIds(data, { max_entries: 4096, max_file_bytes: data.length + structureBytes }, 64);
            if (report.oversized) return limited;
            if (report.unreadableStorage) return unsupported;
            const ids = new Set(report.sources.map(source => source.hex));
            for (const id of ids) if (!add("GNU Build ID " + id)) break;
            return { summary: "ELF · " + ids.size + " 个不同的 GNU Build ID" };
        }
        if (view === "archive" && format === "zip") {
            // scanZipDirectory validates all records, skips directories and
            // retains a bounded set of central headers. Never open a member.
            const { scanZipDirectory } = await import("./dist/domain/desktop/zipDirectory.js");
            const directory = scanZipDirectory(data, 16384);
            if (!directory || directory.start !== directory.declaredOffset) return failed;
            if (directory.records.length !== directory.count) return limited;
            const { BinaryReader } = await import("./dist/domain/binaryContainer.js");
            const { ZIP_CENTRAL_HEADER: layout, readZipCentralExtent } = await import("./dist/domain/zip/zipCentralHeader.js");
            const { ZIP_EXTRA_FIELD, lastZipExtraField } = await import("./dist/domain/zip/zipExtraFields.js");
            const { decodeZipCp437 } = await import("./dist/domain/zip/zipEntryText.js");
            const { crc32 } = await import("node:zlib");
            for (const record of directory.records) {
                const reader = BinaryReader.fromView(record, true, "zip");
                const { name: start, extra, comment } = readZipCentralExtent(reader, 0, record.length).value;
                const raw = record.subarray(start, extra);
                const field = kind => lastZipExtraField(reader, extra, comment, kind).value;
                let utf8 = reader.u16(8) & 0x800 ? raw : null;
                const path = field(ZIP_EXTRA_FIELD.unicodePath);
                if (!utf8 && path && path.end - path.start >= 5 && record[path.start] === 1 &&
                    reader.u32(path.start + 1) === crc32(raw))
                    utf8 = record.subarray(path.start + 5, path.end);
                const filename = utf8 ? utf8.toString("utf8") : decodeZipCp437(raw);
                let size = reader.u32(layout.uncompressedSizeOffset);
                if (size === 0xffffffff) {
                    const wide = field(ZIP_EXTRA_FIELD.zip64);
                    if (!wide || wide.end - wide.start < 8) return failed;
                    size = reader.word(wide.start, 64);
                }
                if (!add(name(filename) + " · " + size + " bytes")) break;
            }
            return { summary: "ZIP 中央目录 · " + directory.count + " 个文件 · 未解压" };
        }
        if (view === "wasm" && format === "wasm") {
            // REA's Rust-specific Wasm reader only returns data/dependency
            // slices. Use its preamble and bounded integer reader to list the
            // core section frames, without compiling or decoding any body.
            const { hasWasmPreamble } = await import("./dist/rust/RustWasmImage.js");
            const { readLeb128, ULEB32 } = await import("./dist/domain/leb128.js");
            if (!hasWasmPreamble(data) || data.length < 8) return failed;
            if (data.readUInt32LE(4) !== 1) return unsupported;
            const kinds = ["Custom", "Type", "Import", "Function", "Table", "Memory", "Global",
                "Export", "Start", "Element", "Code", "Data", "DataCount", "Tag"];
            const order = [1, 2, 3, 4, 5, 13, 6, 7, 8, 9, 12, 10, 11];
            const rows = [];
            let at = 8, previous = -1;
            function u32(end) {
                const value = readLeb128(data, at, end, ULEB32);
                if (value.failure) throw Error();
                at = value.next;
                return Number(value.value);
            }
            while (at < data.length) {
                if (rows.length >= 4096) return limited;
                const id = data[at++], size = u32(data.length), end = at + size;
                if (end > data.length) return failed;
                let title = kinds[id];
                if (id === 0) {
                    const length = u32(end);
                    if (length > end - at || !isUtf8(data.subarray(at, at + length))) return failed;
                    if (length > 4096) return limited;
                    title += " " + name(data.toString("utf8", at, at + length));
                } else {
                    const rank = order.indexOf(id);
                    if (rank < 0) return unsupported;
                    if (rank <= previous) return failed;
                    previous = rank;
                    const count = u32(end);
                    if (id === 8 || id === 12) {
                        if (at !== end) return failed;
                    } else {
                        if (count > end - at || (!count && at !== end)) return failed;
                        title += " · count=" + count;
                    }
                }
                rows.push(title + " · " + size + " bytes");
                at = end;
            }
            for (const row of rows) if (!add(row)) break;
            return { summary: "WebAssembly v1 · " + rows.length + " 个节 · 仅显示目录" };
        }
        return unsupported;
    } catch (error) {
        if (error?.failure?.kind === "limit") return limited;
        if (error?.failure?.kind === "unsupported") return unsupported;
        return failed;
    }
}
