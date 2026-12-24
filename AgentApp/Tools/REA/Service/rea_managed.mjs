// Compiled into the same module as rea_inspect.mjs. Both inputs are snapshots.
// No paths, assembly loading, method bodies, constant values or resource payloads.
async function managedView(data, request, other, add) {
    const { view } = request;
    const unsupported = { ok: false, code: "UNSUPPORTED_FORMAT" };
    async function declarations({ bytes, layout, count, budget, issues, defs, parsed, ownerFor }) {
        const { metadataSignature, memberTargetIdentity } =
            await import("./dist/domain/managed/managedMemberInspectorCore.js");
        const { managedSignatureTypeNames } = await import("./dist/domain/managed/managedSignatureTypeNames.js");
        const { managedTypeReferences } = await import("./dist/domain/managed/managedTypeReferences.js");
        const { readMetadataBlob } = await import("./dist/domain/managed/managedMetadataHeaps.js");
        const names = managedSignatureTypeNames(layout, issues, parsed, managedTypeReferences(bytes, layout, issues));
        const compare = view === "compare";
        const api = new Map();
        const occurrences = new Map();
        function record(key, text) {
            if (!key) throw Error();
            // The same nominal signature can occur multiple times when two
            // AssemblyRefs declare equally named types. Match by multiplicity
            // and retain source order for the unmatched occurrences.
            budget.reserve(384 + 2 * text.length, null);
            const index = occurrences.get(key) ?? 0;
            occurrences.set(key, index + 1);
            api.set(key + "#" + index, text);
        }
        const typeAccess = ["internal", "public", "nested public", "nested private", "nested protected",
            "nested internal", "nested private protected", "nested protected internal"];
        const visible = new Set();
        for (const { row, type } of parsed.types) {
            // TypeDefOrRef encodes a TypeDef row with two zero tag bits.
            const name = names.displayName({ value: row * 4, coordinate: { table: 2, row } });
            if (!name || issues.length) throw Error();
            defs[row - 1].fullName = name;
            const access = type.flags & 7;
            if (view === "types") {
                if (!add(type.token + " " + typeAccess[access] + " " + name +
                    " · fields " + type.field_list.count + " · methods " + type.method_list.count)) break;
            } else if (compare) {
                // REA resolved and bounded this nesting chain above. Every enclosing
                // type must also be externally visible, regardless of table order.
                let root = row;
                while ((defs[root - 1].source.flags & 7) === 2) root = parsed.nesting.enclosing.get(root);
                if ((defs[root - 1].source.flags & 7) !== 1) continue;
                visible.add(row);
                record("type:" + names.declaration(2, row).toString("hex"), "type " + name);
            }
        }
        if (view === "types") return { summary: ".NET · " + count(2) + " 个类型定义" };

        const { readMethodDefinitionName, readMethodDefinitionRow } = await import("./dist/dotnet/ManagedMethodDefinitionRows.js");
        const { readFieldDefinitionName, readFieldDefinitionRow } = await import("./dist/dotnet/ManagedFieldDefinitionRows.js");
        const table = compare ? 6 : 4;
        const owner = ownerFor(table);
        const fieldAccess = ["compilercontrolled", "private", "private protected", "internal",
            "protected", "protected internal", "public"];
        for (let row = 1; row <= count(table); ++row) {
            const def = compare ? readMethodDefinitionRow(bytes, layout, row) : readFieldDefinitionRow(bytes, layout, row);
            const access = def.flags & 7;
            const parent = owner(row);
            if (!parent || access === 7) throw Error();
            if (compare && (access !== 6 || !visible.has(parent))) continue;
            const name = compare ? readMethodDefinitionName(bytes, layout, def) : readFieldDefinitionName(bytes, layout, def);
            const declaring = defs[parent - 1].fullName;
            const blob = readMetadataBlob(bytes, layout, def.signatureIndex);
            budget.reserve(blob.length + 2 * (name.length + declaring.length), def.rowOffset);
            const sig = budget.withTransientScope(() => {
                budget.admitTransient(blob.length * 256, def.rowOffset);
                return metadataSignature(blob, {
                    layout, issues, scope: def.token, blobOffset: blob.byteOffset - bytes.byteOffset,
                    expectedKind: compare ? "method" : "field", typeName: names.operand,
                    displayTypeName(operand, copies) {
                        const label = names.displayName(operand);
                        if (label) budget.admitTransient((label.length * 6 + 2) * copies, def.rowOffset);
                        return label;
                    }
                });
            });
            if (issues.length || sig.parse_status !== "decoded") throw Error();
            const qualified = declaring + "::" + name;
            if (compare) {
                // The digest resolves type operands across builds. Never match by
                // MethodDef row, display string, or an unresolved raw signature.
                const key = memberTargetIdentity(name, { table: 2, row: parent }, sig, names.declaration);
                const arity = sig.generic_parameter_count === null ? "" : "``" + sig.generic_parameter_count;
                record(key, "method " + qualified + arity + "(" + sig.parameter_types.join(", ") + ") -> " +
                    sig.return_type + " · " + sig.calling_convention);
            } else {
                budget.reserve(2 * sig.field_type.length, def.rowOffset);
                const flags = (def.flags & 64) ? "const " :
                    ((def.flags & 16) ? "static " : "") + ((def.flags & 32) ? "readonly " : "");
                if (!add(def.token + " " + fieldAccess[access] + " " + flags + qualified + " : " + sig.field_type)) break;
            }
        }
        return compare ? api : { summary: ".NET · " + count(4) + " 个字段 · 仅字段声明" };
    }

    try {
        const left = await managedDeclarations(data);
        if (!left) return unsupported;
        if (view === "types" || view === "fields") return await declarations(left);
        if (view !== "compare") return unsupported;
        const right = await managedDeclarations(other);
        if (!right || !left.count(32) || !right.count(32)) return unsupported;
        const before = await declarations(left);
        const after = await declarations(right);
        let common = 0;
        for (const key of before.keys()) if (after.has(key)) ++common;
        function differences(source, target, direction) {
            for (const [key, line] of source)
                if (!target.has(key) && !add(line, direction)) return false;
            return true;
        }
        if (differences(before, after, "removed")) differences(after, before, "added");
        return { summary: ".NET · 首个程序集 → 第二个程序集 · 删除 " + (before.size - common) +
            " 项 · 新增 " + (after.size - common) +
            " 项 · 仅比较公开类型名和公开方法签名，忽略引用程序集归属、字段、约束及方法体。兼容性请用 ApiCompat 核验" };
    } catch (error) {
        if (error?.issue?.code === "unsupported-metadata") return unsupported;
        const exhausted = error?.issue?.code === "resource-limit" || error?.failure?.kind === "limit";
        return { ok: false, code: exhausted ? "PARSE_LIMIT" : "PARSE_FAILED" };
    }
}
