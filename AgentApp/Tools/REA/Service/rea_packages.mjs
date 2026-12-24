// Render only declared identifiers and versions. Never return parser diagnostics,
// member paths, authors, URLs, descriptions, commands, Go modules or build flags.
async function packageView(data, request, artifact, format, add) {
    const unsupported = { ok: false, code: "UNSUPPORTED_FORMAT" };
    const limited = { ok: false, code: "PARSE_LIMIT" };
    if (request.view !== "packages") return unsupported;
    const opaque = /password|passwd|secret|api[_-]?key|access[_-]?token|authorization|bearer|private[_-]?key|[a-z0-9+_-]{48,}/i;
    const identifier = /^[A-Za-z0-9_.-]{1,128}$/;
    const version = /^[vV]?\d[\d.]{0,31}(?:[-+][A-Za-z0-9.+-]{1,64})?$/;
    const range = /^[\[(0-9*][0-9A-Za-z.*, +\[\]()-]{0,95}$/;
    function display(text, pattern) {
        if (typeof text !== "string" || !pattern.test(text) || opaque.test(text)) return "[已省略]";
        return text;
    }
    try {
        const source = bufferByteSource(data);
        if (["pe", "elf", "mach-o"].includes(format)) {
            const { readGoBinaryImageFromHandle } = await import("./dist/go/GoBinaryImage.js");
            const info = await readGoBinaryImageFromHandle(source, {
                includeStringLiterals: false, structureBytes: 8 * 1024 * 1024,
                budgets: { max_build_info_bytes: 262144, max_header_search_bytes: 32 * 1024 * 1024 }
            }, async () => {});
            if (!info.build_info) return unsupported;
            const compiler = display(info.build_info.go_version, /^go\d{1,3}(?:\.\d{1,4}){1,2}(?:(?:beta|rc)\d{1,4})?$/);
            if (add("Go compiler · " + compiler))
                add(format.toUpperCase() + " · " + info.architecture + " · " + info.bits + "-bit");
            return { summary: "Go · 编译版本与架构", goModuleComplete: info.build_info.module.complete };
        }
        if (format !== "zip") return unsupported;
        const { zipEndOfCentralDirectoryCandidates } = await import("./dist/domain/zipEndOfCentralDirectory.js");
        const maxEntries = 4096, manifestBytes = 256 * 1024;
        // Bound decoded directory names as well as the number of members.
        for (const end of zipEndOfCentralDirectoryCandidates(data))
            if (end.directorySize > 2 * 1024 * 1024 || end.totalEntries > maxEntries) return limited;

        // The NuGet reader also returns the ZIP directory. Use actual manifest
        // records to select a package family, without trusting a file suffix.
        const { parseNugetNupkg } = await import("./dist/nuget/NugetNupkgParser.js");
        const nuget = await parseNugetNupkg(source, artifact, {
            max_entries: maxEntries, max_nuspec_bytes: manifestBytes
        });
        const vsix = nuget.contents.some(member => member.path === "extension.vsixmanifest");
        if (nuget.nuspec && vsix) throw Error();
        if (nuget.nuspec) {
            const { identity, dependency_groups: groups } = nuget;
            if (!identity?.id || !identity.version) throw Error();
            const dependencies = groups.reduce((n, group) => n + group.dependencies.length, 0);
            const result = { summary: "NuGet · 清单声明 " + dependencies + " 项依赖",
                zipListingStatus: nuget.coverage.status };
            if (!add("NuGet " + display(identity.id, identifier) + " · Version " + display(identity.version, version)))
                return result;
            for (const group of groups) {
                const target = group.target_framework ? display(group.target_framework, identifier) : "";
                if (target && !add("TargetFramework " + target)) break;
                for (const dep of group.dependencies) {
                    const value = dep.version ? " " + display(dep.version, range) : "";
                    if (!add("Dependency " + display(dep.id, identifier) + value + (target ? " · " + target : "")))
                        return result;
                }
            }
            return result;
        }
        if (!vsix) return unsupported;
        const { parseVsixPackage } = await import("./dist/vsix/VsixPackageParser.js");
        const report = await parseVsixPackage(data, artifact, {
            // The byte parser accepts a zero allowance for optional member hashing.
            max_entries: maxEntries, max_manifest_bytes: manifestBytes, max_member_bytes: 0
        });
        const { vsix_identity: identity, package_identity: pkg } = report;
        if (!identity?.id || !identity.version) throw Error();
        const result = { zipListingStatus: report.coverage.status, summary: "VSIX · 扩展清单" +
            (report.identity_disagreements.length ? " · 两份清单的标识信息不一致" : "") };
        if (!add("VSIX " + display(identity.id, identifier) + " · Version " + display(identity.version, version)))
            return result;
        if (identity.target_platform && !add("TargetPlatform " + display(identity.target_platform, identifier)))
            return result;
        if (pkg?.name && pkg.version)
            add("package.json " + display(pkg.name, identifier) + " · Version " + display(pkg.version, version));
        return result;
    } catch (error) {
        if (error?.failure?.kind === "limit" || error?.reason === "limit") return limited;
        if (["unsupported", "unrecognized"].includes(error?.failure?.kind)) return unsupported;
        return { ok: false, code: "PARSE_FAILED" };
    }
}
