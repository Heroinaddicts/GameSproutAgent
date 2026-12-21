"""Stage the macOS release from CMake's product targets, never a test or developer tree."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile


MINIMUM_MACOS = "27.2"
HELPERS = {"AgentPlatformProbe", "AgentIsolationHost"}
PLUGINS = {
    "Module": {"AgentRunModule", "AgentTaskModule", "ApprovalModule", "ChangeSetModule",
               "CodexAdapterModule", "CollaborationModule", "ContextBudgetModule", "ProjectExecutionModule",
               "ProjectModule", "SessionModule", "ToolRunModule"},
    "View": {"AgentInspectorUI", "ApprovalUI", "CollaborationUI", "HierarchyUI", "ProjectUI", "SessionUI"},
}


def run(*command, capture=False):
    return subprocess.run(command, check=True, text=True, env={}, stdout=subprocess.PIPE if capture else None).stdout


def direct(path):
    if not path.is_absolute() or path.resolve(strict=True) != Path(os.path.abspath(path)):
        raise ValueError(f"Expected an absolute path without symbolic links: {path}")
    return path


def regular(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
        raise ValueError(f"Expected a regular, unlinked file: {path}")


def digest(path):
    with path.open("rb") as stream:
        sha = hashlib.sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            sha.update(block)
        return sha.digest()


python_ignored = shutil.ignore_patterns("site-packages", "pkgconfig", "__pycache__", "*.pyc", "*.a")


def tree_digest(root, entries, ignore=None):
    # Same ordered file digest as Tools/REA/install.py. Never follow a link
    # in an input tree, even if the link currently resolves inside the tree.
    result = hashlib.sha256()

    def visit(path):
        if stat.S_ISDIR(path.lstat().st_mode):
            names = sorted(os.listdir(path))
            excluded = ignore(path, names) if ignore else ()
            for name in names:
                if name not in excluded:
                    visit(path / name)
        else:
            regular(path)
            result.update(path.relative_to(root).as_posix().encode("utf-8") + b"\0")
            result.update(digest(path))

    for entry in sorted(entries):
        visit(direct(root / entry))
    return result.hexdigest()


def dependencies(args):
    pins = json.loads(Path(__file__).with_name("MacDependencies.json").read_text(encoding="utf-8"))
    if args.arch != pins["arch"]:
        raise ValueError(f"No approved release dependencies for {args.arch}")

    def check(name, actual):
        if actual != pins[name]["tree_sha256"]:
            raise ValueError(f"Unexpected {name} deployment files, SHA-256 {actual}. See MacDependencies.md")

    # The only permitted interpreter alias is part of this exact distribution.
    alias = direct(args.python / "bin") / "python3"
    if not alias.is_symlink() or os.readlink(alias) != "python3.12":
        raise ValueError(f"Expected python3 -> python3.12: {alias}")
    check("python", tree_digest(args.python, ["bin/python3.12", "lib", "share/licenses"], python_ignored))
    check("node", tree_digest(args.node, ["bin/node", "LICENSE"]))
    package = direct(args.rea / "node_modules/rea-agents")
    check("rea", tree_digest(package, ["."]))
    qt = direct(args.qt).parents[1]
    if args.qt != qt / "bin/macdeployqt":
        raise ValueError(f"Unexpected Qt deployment tool: {args.qt}")
    files = ["bin/macdeployqt", "bin/qt.conf", "plugins", "translations"]
    for framework in direct(qt / "lib").glob("Qt*.framework"):
        version = direct(framework / "Versions/A")
        for name in ("Headers", "Resources", framework.stem):
            if os.readlink(framework / name) != "Versions/Current/" + name:
                raise ValueError(f"Unexpected Qt framework alias: {framework / name}")
        if os.readlink(framework / "Versions/Current") != "A":
            raise ValueError(f"Unexpected Qt framework version: {framework}")
        files.append(version.relative_to(qt).as_posix())
    check("qt", tree_digest(qt, files))


def copy(source, target):
    regular(direct(source))
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)
    shutil.copymode(source, target)


def resources(args, dest):
    # The standalone distribution uses an in-bin python3 -> python3.X link.
    # Install a regular executable at the exact path used by the relay.
    python = dest / "python/bin/python3"
    copy(args.python / "bin/python3.12", python)
    shutil.copytree(args.python / "lib", dest / "python/lib", symlinks=True,
                    ignore=python_ignored)
    shutil.copytree(args.python / "share/licenses", dest / "python/share/licenses", symlinks=True)
    node = dest / "node/bin/node"
    copy(args.node / "bin/node", node)
    copy(args.node / "LICENSE", dest / "node/LICENSE")
    package = Path("node_modules/rea-agents")
    metadata = json.loads((args.rea / package / "package.json").read_text(encoding="utf-8"))
    if (metadata["name"], metadata["version"]) != ("rea-agents", "7.1.0"):
        raise ValueError("Expected rea-agents 7.1.0")
    if not (args.rea / package / "scripts/rea.mjs").is_file():
        raise ValueError("Missing rea-agents/scripts/rea.mjs")
    cpu = "arm64" if args.arch == "arm64" else "x64"

    def foreign_modules(folder, names):
        ignored = set()
        if Path(folder).name in ("@lydell", "@napi-rs"):
            ignored.update(n for n in names if n.startswith(("node-pty-", "lzma-"))
                           and not n.endswith("-darwin-" + cpu))
        if Path(folder) == args.rea / package / "native":
            ignored.add("windows")
        return ignored

    shutil.copytree(args.rea / package, dest / "rea" / package, symlinks=True, ignore=foreign_modules)
    for path in dest.rglob("*"):
        if path.is_symlink():
            raise ValueError(f"Unexpected resource link: {path}")
        if path.suffix in (".node", ".dylib", ".so") or path.name == "spawn-helper":
            run("/usr/bin/lipo", path, "-verify_arch", args.arch)
        if path.suffix == ".node":
            # Some npm binaries carry an absolute LC_ID_DYLIB from the build
            # machine. Only rewrite the staged copy, never the original package.
            ids = run("/usr/bin/otool", "-D", path, capture=True).splitlines()[1:]
            if any(entry.startswith("/") for entry in ids):
                run("/usr/bin/install_name_tool", "-id", "@loader_path/" + path.name, path)
                sign(path)
            run("/usr/bin/codesign", "--verify", "--strict", path)
    run("/usr/bin/lipo", python, "-verify_arch", args.arch)
    run("/usr/bin/lipo", node, "-verify_arch", args.arch)
    run(python, "-I", "-S", "-B", "-c",
        "import hashlib,http.client,json,os,sqlite3,ssl,sys,urllib.request; "
        "from pathlib import Path; root=Path(sys.executable).resolve().parents[1]; "
        "assert Path(sys.prefix).resolve()==root and all(Path(p).resolve().is_relative_to(root) for p in sys.path)")
    run(node, "--version")


def isolation(source, dest, arch, guest_header):
    # vfkit is separately signed with its virtualization entitlements.
    regular(direct(guest_header))
    header = guest_header.read_text(encoding="utf-8").splitlines()
    for name, key in (("Image", "KERNEL"), ("initramfs.gz", "INITRD"), ("vfkit", "VFKIT")):
        copy(source / name, dest / name)
        expected = f'#define VM_{key}_SHA "{digest(dest / name).hex()}"'
        if not (dest / name).stat().st_size or expected not in header:
            raise ValueError(f"Invalid isolation resource: {name}")
    run("/usr/bin/lipo", dest / "vfkit", "-verify_arch", arch)
    run("/usr/bin/codesign", "--verify", "--strict", dest / "vfkit")


def sign(path):
    run("/usr/bin/codesign", "--force", "--sign", "-", "--timestamp=none", path)


def product_inputs(args):
    # A fixture can have the same basename as the real Codex adapter. Only
    # accept the named release targets from this launcher's build directory.
    root = args.app.parent
    plugins = {(kind, root / "Logic" / kind / (name + ".so"))
               for kind, names in PLUGINS.items() for name in names}
    if (args.app.name != "AgentApp" or args.foundation.name != "libFoundation.dylib" or
            len(args.helper) != len(HELPERS) or set(args.helper) != {root / name for name in HELPERS} or
            len(args.plugin) != len(plugins) or set(args.plugin) != plugins):
        raise ValueError("Unexpected or incomplete macOS production targets")
    for path in (args.app, args.foundation, *args.helper, *(source for _, source in args.plugin)):
        regular(direct(path))


def check_minimum(path, arch, *, product):
    commands = run("/usr/bin/otool", "-arch", arch, "-l", direct(path), capture=True)
    versions = re.findall(r"cmd LC_BUILD_VERSION\s+cmdsize \d+\s+platform (?:1|macos)\s+minos ([\d.]+)\s",
                          commands, re.IGNORECASE)
    versions += re.findall(r"cmd LC_VERSION_MIN_MACOSX\s+cmdsize \d+\s+version ([\d.]+)\s", commands)
    if len(versions) != 1 or not re.fullmatch(r"\d+(?:\.\d+){1,2}", versions[0]):
        raise ValueError(f"Missing or ambiguous macOS deployment target: {path}")
    actual = tuple(map(int, versions[0].split(".")))
    minimum = tuple(map(int, MINIMUM_MACOS.split(".")))
    actual = actual + (0,) * (3 - len(actual))
    expected = minimum + (0,) * (3 - len(minimum))
    if actual > expected or (product and actual != expected):
        raise ValueError(f"Deployment target {versions[0]} conflicts with macOS {MINIMUM_MACOS}: {path}")


def check_binaries(contents, arch):
    mac = direct(contents / "MacOS")
    logic = direct(mac / "Logic")
    if {p.name for p in mac.iterdir()} != {"AgentApp", "Logic", *HELPERS} or \
            {p.name for p in logic.iterdir()} != set(PLUGINS):
        raise ValueError("Unexpected macOS host or plugin directory")
    frameworks = contents / "Frameworks"
    product = [mac / "AgentApp", frameworks / "libFoundation.dylib", *(mac / name for name in HELPERS)]
    for kind, names in PLUGINS.items():
        paths = list(direct(logic / kind).iterdir())
        if {p.name for p in paths} != {name + ".so" for name in names}:
            raise ValueError(f"Unexpected production {kind} inventory")
        product.extend(paths)
    for path in product:
        regular(direct(path))
        check_minimum(path, arch, product=True)
    # A copied test executable must not pass by being renamed AgentApp.
    if b"AGENTAPP_DATA_DIR" in (mac / "AgentApp").read_bytes():
        raise ValueError("Test profile bootstrap embedded in the production launcher")
    resources = contents / "Resources"
    external = [resources / name for name in ("codex-runtime/codex", "isolation/vfkit",
                                               "node/bin/node", "python/bin/python3")]
    external.extend(p / "Versions/A" / p.stem for p in frameworks.glob("*.framework"))
    external.extend((contents / "PlugIns").rglob("*.dylib"))
    for path in contents.rglob("*"):
        if "AgentAppTestHost" in path.name or path.name.startswith(("ZAgent", "ZNative", "ZUiReplay")):
            raise ValueError(f"Test artifact in production bundle: {path}")
        if path.is_relative_to(resources) and (path.name == "spawn-helper" or path.suffix in (".node", ".dylib", ".so")):
            external.append(path)
    for path in external:
        check_minimum(path, arch, product=False)


def check_product(contents, arch):
    with direct(contents / "Info.plist").open("rb") as stream:
        info = plistlib.load(stream)
    if info.get("LSMinimumSystemVersion") != MINIMUM_MACOS or info.get("CFBundleExecutable") != "AgentApp":
        raise ValueError("Incorrect macOS production Info.plist")
    check_binaries(contents, arch)


def localize(path, frameworks, arch):
    run("/usr/bin/lipo", path, "-verify_arch", arch)
    # macdeployqt may leave an SDK rpath in non-Qt plugins or the Foundation loader.
    commands = run("/usr/bin/otool", "-arch", arch, "-l", path, capture=True)
    rpaths = re.findall(r"cmd LC_RPATH\s+cmdsize \d+\s+path (.*?) \(offset", commands)
    roots = {"@loader_path": path.parent, "@executable_path": frameworks.parent / "MacOS"}
    change = []
    can_load_frameworks = False
    for entry in rpaths:
        if entry.startswith("/"):
            change.extend(["-delete_rpath", entry])
            continue
        marker, _, suffix = entry.partition("/")
        resolved = (roots[marker] / suffix).resolve() if marker in roots else None
        if not resolved or not resolved.is_relative_to(frameworks.parent):
            raise ValueError(f"External library search path: {path} -> {entry}")
        can_load_frameworks |= resolved == frameworks
    dependencies = run("/usr/bin/otool", "-arch", arch, "-L", path, capture=True)
    roots["@rpath"] = frameworks
    for line in dependencies.splitlines()[1:]:
        library = line.strip().split(" (compatibility version")[0]
        if library.startswith(("/System/Library/", "/usr/lib/")):
            continue
        marker, _, suffix = library.partition("/")
        resolved = (roots[marker] / suffix).resolve() if marker in roots else None
        if not resolved or not resolved.is_relative_to(frameworks) or not resolved.is_file():
            raise ValueError(f"Unbundled dependency: {path} -> {library}")
    relative = "@executable_path/../Frameworks"
    if "@rpath/" in dependencies and not can_load_frameworks and path.parent != frameworks:
        change.extend(["-add_rpath", relative])
    if change:
        run("/usr/bin/install_name_tool", *change, path)


def deploy_qt(args, contents):
    mac = contents / "MacOS"
    frameworks = contents / "Frameworks"
    app = mac / args.app.name
    copy(args.app, app)
    plugins = []
    for kind, source in args.plugin:
        target = mac / "Logic" / kind / source.name
        copy(source, target)
        plugins.append(target)
    helpers = []
    for helper in args.helper:
        copy(helper, mac / helper.name)
        helpers.append(mac / helper.name)
    with (contents / "Info.plist").open("wb") as stream:
        plistlib.dump(dict(CFBundleExecutable=app.name, CFBundleName="GameSprout Agent",
                           CFBundleIdentifier="com.gamesprout.AgentApp", CFBundlePackageType="APPL",
                           CFBundleVersion=args.version, CFBundleShortVersionString=args.version,
                           LSMinimumSystemVersion=MINIMUM_MACOS, NSHighResolutionCapable=True), stream)
    # Include plugins that link frameworks the launcher itself never references.
    run(args.qt, contents.parent, "-no-strip", "-no-codesign",
        *(f"-executable={path}" for path in [*helpers, *plugins]))
    # A fresh bundle does not inherit the Qt SDK's plugin search paths.
    (contents / "Resources").mkdir(exist_ok=True)
    (contents / "Resources/qt.conf").write_text(
        "[Paths]\nPlugins=PlugIns\nLibraries=Frameworks\nTranslations=Resources/translations\n", encoding="utf-8")
    copy(args.foundation, frameworks / args.foundation.name)
    cocoa = contents / "PlugIns/platforms/libqcocoa.dylib"
    if not cocoa.is_file():
        raise ValueError(f"macdeployqt did not deploy {cocoa}")
    for path in contents.rglob("*"):
        if path.is_symlink() and (os.path.isabs(os.readlink(path)) or
                                  not path.resolve(strict=True).is_relative_to(contents)):
            raise ValueError(f"Unsafe link in deployed application: {path}")
    for path in (app, *helpers, *plugins, frameworks / args.foundation.name):
        localize(path, frameworks, args.arch)
    for framework in frameworks.glob("*.framework"):
        localize(framework / "Versions/A" / framework.stem, frameworks, args.arch)
        sign(framework)
    for plugin in (contents / "PlugIns").rglob("*.dylib"):
        localize(plugin, frameworks, args.arch)
        sign(plugin)
    for path in (frameworks / args.foundation.name, *helpers, *plugins):
        sign(path)


def codex_command(args, app):
    deploy = Path(__file__).resolve().parents[1] / "Tools/Codex/deploy.py"
    command = [sys.executable, "-I", "-B", deploy, "--app", app / "Contents/MacOS/AgentApp",
               "--config", "Release", "--arch", args.arch]
    if args.git:
        command.extend(["--git", args.git])
    return command


def check_runtime(app, donor):
    # MacOS is a nested-code location. Seal the intact Cargo package as
    # resources, including the manifest and the executable's embedded signature.
    if os.path.lexists(app / "Contents/MacOS/codex-runtime"):
        raise ValueError("Unexpected sibling codex-runtime inside the application")
    runtime = direct(app / "Contents/Resources/codex-runtime")
    for name in ("manifest.json", "codex"):
        original = direct(donor / name)
        installed = direct(runtime / name)
        regular(original)
        regular(installed)
        if digest(original) != digest(installed):
            raise ValueError(f"Codex release bytes changed: {installed}")
    run("/usr/bin/codesign", "--verify", "--strict", runtime / "codex")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", required=True)
    for name in ("qt", "python", "node", "rea"):
        parser.add_argument("--" + name, type=Path, required=True)
    if sys.argv[1:2] == ["--check-dependencies"]:
        dependencies(parser.parse_args(sys.argv[2:]))
        print("Verified Qt, Python, Node and REA release inputs")
        return
    for name in ("config", "version"):
        parser.add_argument("--" + name, required=True)
    for name in ("app", "foundation", "isolation", "guest-header"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--git", type=Path)
    parser.add_argument("--plugin", nargs=2, action="append", required=True)
    parser.add_argument("--helper", type=Path, action="append", required=True)
    args = parser.parse_args()
    if args.config.lower() != "release":
        print("AgentApp.app is produced only by the Release configuration")
        return
    args.plugin = [(kind, Path(path)) for kind, path in args.plugin]
    product_inputs(args)
    dependencies(args)
    target = args.app.with_suffix(".app")
    if target.is_symlink() or (target.exists() and not (target / "Contents/MacOS/AgentApp").is_file()):
        raise ValueError(f"Refusing to replace an unexpected destination: {target}")
    with tempfile.TemporaryDirectory(prefix="mac-release-", dir=target.parent) as temp:
        stage = Path(temp) / target.name
        contents = stage / "Contents"
        deploy_qt(args, contents)
        resources(args, contents / "Resources")
        isolation(args.isolation, contents / "Resources/isolation", args.arch, args.guest_header)
        # Keep the original signed vfkit and the manifest-bound Codex bytes
        # untouched. In particular never use recursive signing on the final app.
        donor = direct(args.app.parent / "codex-runtime")
        run(*codex_command(args, stage), "--from-dir", donor)
        check_runtime(stage, donor)
        sign(stage)
        run("/usr/bin/codesign", "--verify", "--deep", "--strict", stage)
        # Relocate the signed bundle before publishing. No copied launchers,
        # renamed packages or additional lookup roots participate in the checks.
        moved = Path(temp) / "移位 验证" / target.name
        moved.parent.mkdir()
        stage.rename(moved)
        run("/usr/bin/codesign", "--verify", "--deep", "--strict", moved)
        check_product(moved / "Contents", args.arch)
        check_runtime(moved, donor)
        run(*codex_command(args, moved), "--verify")
        run(moved / "Contents/MacOS/AgentApp", "--verify-codex-runtime")
        backup = Path(temp) / "previous.app"
        if target.exists():
            target.rename(backup)
        try:
            moved.rename(target)
        except OSError:
            if backup.exists():
                backup.rename(target)
            raise
    print(f"Verified AgentApp bundle: {target}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        sys.exit(f"AgentApp macOS release failed: {error}")
