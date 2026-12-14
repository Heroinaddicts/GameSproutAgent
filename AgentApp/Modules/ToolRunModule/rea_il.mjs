const ilLabel = n => "IL_" + n.toString(16).padStart(4, "0");

// Use REA's byte readers directly. A method search needs no body decoding,
// and selecting a MethodDef reads only its body, never a target dependency.
async function inspectIl(data, { method, query, limit, offset = 0 }) {
    const { readManagedPeLayout } = await import("./dist/domain/managed/managedPeReader.js");
    const pe = readManagedPeLayout(data);
    if (!pe.cli) return { ok: false, code: pe.cliIssue ? "PARSE_FAILED" : "UNSUPPORTED_FORMAT" };
    if (!Number.isSafeInteger(offset) || offset < 0) throw Error();
    const { readManagedMetadataLayout } = await import("./dist/domain/managed/managedMetadataLayout.js");
    const { managedDecodeBudget } = await import("./dist/domain/managed/managedDecodeBudget.js");
    const { readTypeMemberListFacts } = await import("./dist/domain/managed/managedTypeMemberLists.js");
    const { readTypeDefinitions } = await import("./dist/domain/managed/managedMemberInspectorCore.js");
    const { readManagedTypeNesting } = await import("./dist/domain/managed/managedTypeNesting.js");
    const { memberDeclaringTypeRowLookup } = await import("./dist/domain/managed/managedMemberOwnership.js");
    const { readMethodDefinitionName, readMethodDefinitionRow } = await import("./dist/dotnet/ManagedMethodDefinitionRows.js");
    const { rva, size } = pe.cli.metadata;
    const layout = readManagedMetadataLayout(data, pe.rvaToOffset(rva, size, "cli.metadata"), size);
    const budget = managedDecodeBudget(layout);
    const count = layout.table(6)?.rowCount ?? 0;
    const selected = typeof method === "string" && /^0x06[0-9a-fA-F]{6}$/.test(method)
        ? Number.parseInt(method.slice(4), 16) : 0;
    if (method !== undefined && (!selected || selected > count))
        return { ok: false, code: "METHOD_NOT_FOUND" };
    const issues = [];
    const members = readTypeMemberListFacts(data, layout);
    const types = readTypeDefinitions(data, layout, issues, members);
    const { enclosing } = readManagedTypeNesting(data, layout, issues);
    const owner = memberDeclaringTypeRowLookup(data, layout, 6, members);
    if (issues.length) throw Error();
    function typeName(row) {
        const names = [];
        while (row) {
            const type = types[row - 1];
            if (!type?.fullName || names.length >= 64) throw Error();
            // A long name can be shared across nested types and many methods.
            // Charge the composed UTF-16 text before joining or case-folding it.
            budget.reserve(2 * type.fullName.length, type.source.rowOffset);
            names.unshift(type.fullName);
            row = enclosing.get(row);
        }
        if (!names.length) throw Error();
        return names.join("+");
    }
    function methodName(row, def) {
        const name = readMethodDefinitionName(data, layout, def);
        budget.reserve(2 * name.length, def.rowOffset);
        return typeName(owner(row)) + "::" + name;
    }
    const result = { ok: true, items: [], truncated: false };
    function append(line) {
        if (line.length > maxItem) {
            result.truncated = true;
            line = line.slice(0, maxItem - 1).toWellFormed() + "…";
        }
        result.items.push(line);
    }
    function more() {
        result.next_offset = offset + limit;
        result.truncated = true;
    }
    if (!selected) {
        const needle = query.toLowerCase();
        let matched = 0;
        for (let row = 1; row <= count; row++) {
            const def = readMethodDefinitionRow(data, layout, row);
            const name = clean(methodName(row, def));
            if (needle && !name.toLowerCase().includes(needle)) continue;
            if (matched++ < offset) continue;
            if (result.items.length === limit) { more(); break; }
            append(def.token + " " + name);
        }
        result.summary = ".NET · 程序集共 " + count + " 个方法 · 本页显示 " + result.items.length + " 个";
        return result;
    }

    const { methodInstructions } = await import("./dist/dotnet/ManagedMethodBodyReader.js");
    const def = readMethodDefinitionRow(data, layout, selected);
    const { instructions, il, scanned } = methodInstructions(data, pe, def.rva, def.implementation, budget);
    if (!scanned) throw Error();
    if (!instructions.length) return { ok: false, code: "NO_METHOD_BODY" };
    const { readMemberReferenceRowFacts } = await import("./dist/domain/managed/managedMemberReferenceRows.js");
    const { managedTypeReferences } = await import("./dist/domain/managed/managedTypeReferences.js");
    const { readMetadataString } = await import("./dist/domain/managed/managedMetadataHeaps.js");
    const { readFieldDefinitionName, readFieldDefinitionRow } = await import("./dist/dotnet/ManagedFieldDefinitionRows.js");
    const { methodSpecMethod } = await import("./dist/dotnet/ManagedMethodSpecs.js");
    const typeRef = managedTypeReferences(data, layout, issues);
    // Names are hints alongside the exact build-local token. Keep ldstr as a
    // token: this view does not read or expose the contents of the #US heap.
    function referenceName({ table, row }) {
        if (row < 1 || row > (layout.table(table)?.rowCount ?? 0)) return "";
        if (table === 1) {
            const type = typeRef(row);
            return type?.scopeValid ? [type.namespace, type.name].filter(Boolean).join(".") : "";
        }
        if (table === 2) return typeName(row);
        if (table === 4) {
            const fieldOwner = memberDeclaringTypeRowLookup(data, layout, 4, members);
            return typeName(fieldOwner(row)) + "::" + readFieldDefinitionName(data, layout, readFieldDefinitionRow(data, layout, row));
        }
        if (table === 6) return methodName(row, readMethodDefinitionRow(data, layout, row));
        if (table === 10) {
            const { parent, nameIndex } = readMemberReferenceRowFacts(data, layout, row);
            const type = parent.kind === "valid" && [1, 2].includes(parent.table) ? referenceName(parent) : "";
            return (type ? type + "::" : "") + readMetadataString(data, layout, nameIndex);
        }
        if (table === 43) {
            const { method } = methodSpecMethod(data, layout, row);
            if (method.kind === "valid") return referenceName(method);
        }
        return "";
    }
    function target(n) {
        if (n < 0 || n >= il.length) throw Error();
        return ilLabel(n);
    }
    for (const ins of instructions.slice(offset, offset + limit)) {
        let operand = ins.operand ?? "";
        if (ins.reference) {
            const name = referenceName(ins.reference);
            if (name) operand += " " + name;
        } else if (ins.operandKind === "branch") {
            operand = target(Number(operand));
        } else if (ins.operandKind === "switch") {
            // REA checked the entire jump table and reports the number of cases.
            const count = Number(operand), first = ins.offset + 5, base = first + count * 4;
            const labels = [];
            for (let i = 0; i < Math.min(24, count); ++i)
                labels.push(target(base + il.readInt32LE(first + 4 * i)));
            if (count > labels.length) { labels.push("…"); result.truncated = true; }
            operand = "(" + labels.join(", ") + ")";
        }
        append(clean(ilLabel(ins.offset) + ": " + ins.opcode + " " + operand));
    }
    if (offset + limit < instructions.length) more();
    result.summary = clean(".NET IL · " + def.token + " " + methodName(selected, def) + " · " +
        instructions.length + " 条指令").slice(0, 512).toWellFormed();
    return result;
}
