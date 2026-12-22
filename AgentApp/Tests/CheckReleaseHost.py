"""Exercise the actual Release launcher in a disposable installation, without opening a user profile."""
import argparse
import contextlib
import hashlib
import io
import json
import os
import re
import select
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def check_plugins(directory, bundle):
    inventory = {"Module": {"CodexAdapterModule", "ProjectModule", "SessionModule", "ToolRunModule"},
                 "View": {"SessionUI"}}
    logic = directory / "Logic"
    extension = ".dll" if os.name == "nt" else ".so"
    assert not logic.is_symlink() and {p.name for p in logic.iterdir()} == set(inventory)
    for kind, names in inventory.items():
        folder = logic / kind
        assert not folder.is_symlink()
        entries = [p for p in folder.iterdir() if bundle or p.suffix.lower() in (".so", ".dylib", ".dll")]
        assert all(p.is_file() and not p.is_symlink() for p in entries)
        assert {p.name for p in entries} == {name + extension for name in names}, (kind, entries)
    assert not os.path.lexists(directory / "GameSproutCommandHost/powershell.exe")


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024*1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def check(args):
    if not __debug__:
        raise RuntimeError("Release checks require Python assertions")
    if args.alternate is not None:
        if not args.alternate.is_absolute() or not (args.alternate / "manifest.json").is_file():
            raise ValueError("AGENTAPP_TEST_CODEX_ALTERNATE requires an absolute runtime folder with manifest.json")
    if args.bundle and not args.app.is_file():
        raise FileNotFoundError(f"AGENTAPP_TEST_MAC_BUNDLE lacks the production host at {args.app}")
    if args.bundle:
        assert sys.platform=="darwin" and args.app.parents[2].name=="AgentApp.app"
        assert not any(path.is_symlink() for path in (args.app,*tuple(args.app.parents)[:3]))
    installed = args.app.resolve(strict=True)
    check_plugins(installed.parent, args.bundle)

    def runtime_for(host):
        folder = host.parents[1] / "Resources" if args.bundle else host.parent
        runtime = folder / "codex-runtime"
        assert not folder.is_symlink() and not runtime.is_symlink()
        assert runtime.is_dir() and not any(p.is_symlink() for p in runtime.rglob("*"))
        return runtime

    package = runtime_for(installed)
    original = (package / "manifest.json").read_bytes()
    evidence = json.loads(original)
    assert evidence["build"]["profile"] == "release" and evidence["build"]["kind"] == "cargo"
    print("Release", installed, sha(installed), evidence["source_sha"], evidence["build"], flush=True)
    with tempfile.TemporaryDirectory(prefix="AgentApp 配套 ") as temp:
        root = Path(temp).resolve()
        if args.bundle:
            bundle = installed.parents[2]
            assert bundle.suffix == ".app" and installed.relative_to(bundle) == Path("Contents/MacOS/AgentApp")
            moved = shutil.copytree(bundle, root / bundle.name, symlinks=True)
            app = moved / installed.relative_to(bundle)
            check_bundle(moved)
        else:
            app = root / "Release" / installed.name
            app.parent.mkdir()
            shutil.copy2(installed, app)
            for dll in installed.parent.glob("*.dll"):
                shutil.copy2(dll, app.parent)
            shutil.copytree(package, app.parent / package.name)
        assert sha(app) == sha(installed)
        runtime = runtime_for(app)
        manifest = runtime / "manifest.json"
        exe = runtime / ("codex.exe" if os.name == "nt" else "codex")
        # Both the explicit override and the search path point at a *valid* package.
        # A missing or foreign local copy must still fail.
        sentinel = root / "unused"
        env = {k:v for k,v in os.environ.items() if k.upper() in {"SYSTEMROOT","WINDIR","COMSPEC"}}
        env.update(QT_QPA_PLATFORM="offscreen", HOME=temp, USERPROFILE=temp, APPDATA=temp, LOCALAPPDATA=temp,
                   XDG_DATA_HOME=temp, XDG_CONFIG_HOME=temp, PATH=str(package),
                   AGENTAPP_CODEX_EXE=str(package / exe.name), CODEX_HOME=str(sentinel),
                   AGENTAPP_DATA_DIR=str(sentinel), AGENTAPP_PYTHON=str(sentinel), AGENTAPP_REA_ROOT=str(sentinel))
        if args.bundle:
            # The verification switch also keeps a regressed launcher out of QApplication.
            plugins = installed.parents[1] / "PlugIns"
            env.update(QT_PLUGIN_PATH=str(plugins), QT_QPA_PLATFORM_PLUGIN_PATH=str(plugins / "platforms"),
                       QT_QPA_GENERIC_PLUGINS="fixture", QT_QPA_PLATFORMTHEME="fixture", QT_STYLE_OVERRIDE="fixture")
            for options in (["--plugin-dir=" + str(plugins)], ["-platformpluginpath", str(plugins)],
                            ["-plugin", "fixture"], ["--platform=offscreen"], ["-style", "fixture"]):
                result = subprocess.run([app, *options, "--verify-codex-runtime"], cwd=root, env=env,
                                        capture_output=True, timeout=20)
                assert result.returncode == 1 and b"does not accept external Qt plugins" in result.stderr, (
                    options, result.returncode, result.stderr)
                assert not result.stdout and not sentinel.exists()

        # Test each switch alone so rejection of one cannot mask acceptance of the other.
        for option in ("--smoke-test", "--smoke-test=1", "-smoke-test", "-smoke-test=1",
                       "--plugin-dir", "--plugin-dir=" + str(root), "-plugin-dir", "-plugin-dir=" + str(root)):
            result = subprocess.run([app, option], cwd=root, env=env,
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
            name = option.partition("=")[0].encode("ascii")
            assert result.returncode == 1 and name in result.stderr and b"AgentAppTestHost" in result.stderr, (
                option, result.returncode, result.stdout, result.stderr)
            assert not result.stdout and not sentinel.exists(), "Production host ran a test launch"

        def verify(label, ok, *extra):
            result = subprocess.run([app, "--verify-codex-runtime", *extra], cwd=root, env=env,
                                    capture_output=True, timeout=30)
            outcome = (result.stdout + result.stderr).decode(errors="replace").strip()
            print(label, "host", result.returncode, outcome[:400], flush=True)
            if ok:
                assert result.returncode==0 and outcome=="AgentApp: verified codex-runtime manifest SHA-256 "+sha(manifest), label
            else:
                assert result.returncode==1 and b"AgentApp: " in result.stderr and b"verified codex-runtime" not in result.stdout,label
            assert not sentinel.exists(), label

        def deployment(label, ok=True):
            script = Path(__file__).resolve().parents[1] / "Tools/Codex/deploy.py"
            options = [value for key in ("arch","git") if getattr(args,key) for value in ("--"+key,getattr(args,key))]
            result = subprocess.run([sys.executable,"-I","-B",script,"--app",app,"--config","Release","--verify",*options],
                                    capture_output=True, timeout=60)
            detail = (result.stdout + result.stderr).decode(errors="replace").strip()
            print(label, "deploy", result.returncode, detail[:400], flush=True)
            if ok:
                assert result.returncode == 0, result.stderr
            else:
                assert result.returncode != 0 and result.stderr and "Traceback" not in detail, (label,detail)

        deployment("original")
        verify("original",True)
        verify("override",False,str(package))
        held = root / "original"
        runtime.rename(held)
        verify("missing package",False)
        if args.bundle:
            deployment("missing resource package",False)
            flat = app.parent / "codex-runtime"
            held.rename(flat)
            verify("forbidden flat fallback",False)
            deployment("forbidden flat fallback",False)
            flat.rename(held)
            runtime.symlink_to(held,target_is_directory=True)
            verify("linked resource package",False)
            deployment("linked resource package",False)
            runtime.unlink()
        held.rename(runtime)
        if args.bundle:
            for target in (exe,manifest):
                backup = root / ("intact-"+target.name)
                target.rename(backup)
                target.symlink_to(backup)
                verify("linked "+target.name,False)
                deployment("linked "+target.name,False)
                target.unlink()
                backup.rename(target)
        exe.rename(root / exe.name)
        verify("missing executable",False)
        shutil.copy2(root / exe.name,exe)
        with exe.open("ab") as binary:
            binary.write(b"damaged")
        verify("damaged executable",False)
        exe.unlink()
        (root / exe.name).rename(exe)
        # An independently serialized manifest is valid for deploy.py but
        # cannot be installed under a launcher bound to the original bytes.
        manifest.write_bytes(original + b"\n")
        deployment("same build, different manifest")
        verify("different manifest",False)
        manifest.write_bytes(original)
        if args.alternate is not None:
            other = args.alternate.resolve(strict=True)
            assert not other.samefile(package), "Alternate runtime must be independent of the installed one"
            foreign_bytes = (other / "manifest.json").read_bytes()
            foreign = json.loads(foreign_bytes)
            assert foreign["source_sha"] == evidence["source_sha"], "Runtime commits differ"
            assert foreign["files"].keys() == evidence["files"].keys() and foreign["files"] != evidence["files"], (
                "A differently serialized manifest or an identical copy is not a second build")
            runtime.rename(held)
            shutil.copytree(other,runtime,symlinks=True)
            deployment("independent same-commit package")
            assert manifest.read_bytes() == foreign_bytes
            verify("independent same-commit package",False)
            shutil.rmtree(runtime)
            held.rename(runtime)
        verify("restored",True)
        assert manifest.read_bytes() == original and (package / manifest.name).read_bytes() == original
        assert {name:sha(runtime/name) for name in evidence["files"]} == evidence["files"]
        if args.bundle:
            subprocess.run(["/usr/bin/codesign","--verify","--deep","--strict",moved],check=True)
        if args.alternate is not None:
            return dict(original=hashlib.sha256(original).hexdigest(), rejected=hashlib.sha256(foreign_bytes).hexdigest(),
                        source=evidence["source_sha"])


def check_rea(resources, scratch):
    node = resources / "node/bin/node"
    package = resources / "rea/node_modules/rea-agents"
    addon = package / "node_modules"
    modules = [addon / "@napi-rs/lzma-darwin-arm64/lzma.darwin-arm64.node",
               addon / "@lydell/node-pty-darwin-arm64/pty.node"]
    for item in modules:
        assert item.resolve(strict=True).is_relative_to(package)
        subprocess.run(["/usr/bin/lipo",item,"-verify_arch","arm64"],check=True)
    env = dict(HOME=str(scratch), TMPDIR=str(scratch), PATH=str(node.parent))
    base = [node, "--permission","--allow-fs-read="+str(package),"--allow-fs-read="+str(scratch),
            "--no-global-search-paths","--disallow-code-generation-from-strings","--max-old-space-size=192"]
    # Validate package linkage separately. The MCP analyzer keeps --no-addons.
    load = "for (const path of process.argv.slice(1)) if (!Object.keys(require(path)).length) process.exit(3)"
    subprocess.run([*base,"--allow-addons","-e",load,*modules],env=env,cwd=scratch,check=True,timeout=15)
    # A data-only PE exercises the packaged artifact provider without requiring WABT.
    sys.path.insert(0,str(Path(__file__).resolve().parent))
    try:
        from ReaInspection import sample as pe_sample
    finally:
        sys.path.pop(0)
    sample = scratch / "只读数据.dll"
    sample.write_bytes(pe_sample())
    with subprocess.Popen([*base,"--no-addons",package/"scripts/rea.mjs","mcp"],cwd=scratch,env=env,
                          stdin=subprocess.PIPE,stdout=subprocess.PIPE) as child:
        def rpc(seq,method,params):
            msg = dict(jsonrpc="2.0",method=method,params=params)
            if seq:
                msg["id"] = seq
            child.stdin.write(json.dumps(msg).encode()+b"\n")
            child.stdin.flush()
            if seq:
                assert select.select([child.stdout],[],[],25)[0], method
                reply = json.loads(child.stdout.readline())
                assert reply["id"]==seq and "error" not in reply, reply
                return reply["result"]
        try:
            hello = rpc(1,"initialize",dict(protocolVersion="2025-06-18",capabilities={},
                                            clientInfo=dict(name="AgentApp",version="1.0")))
            assert hello["serverInfo"]["name"]=="rea" and hello["serverInfo"]["version"]=="7.1.0"
            rpc(None,"notifications/initialized",{})
            report = rpc(2,"tools/call",dict(name="inspect_artifact",arguments=dict(path=str(sample))))
            assert not report.get("isError"),report
            evidence = report["structuredContent"]
            assert evidence["operation"]=="inspect_artifact" and evidence["evidence_format"]==2
            assert evidence["subject"]["identity"]["sha256"]==sha(sample), evidence["subject"]
            identity = evidence["subject"]["identity"]
            assert (identity["format"],identity["architecture"])==("pe","x86_64"),identity
            root = evidence["normalized_result"]["subject"]
            assert root["root_format"].lower()=="pe" and root["root_sha256"]==sha(sample),root
        finally:
            child.stdin.close()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.terminate()
                raise
        assert child.returncode==0, child.returncode


def check_bundle(bundle):
    import plistlib
    contents = bundle / "Contents"
    with (contents/"Info.plist").open("rb") as stream:
        assert plistlib.load(stream)["LSMinimumSystemVersion"]=="27.2"
    mac = contents / "MacOS"
    assert not os.path.lexists(mac/"codex-runtime"), "A bundle must contain exactly one resource package"
    assert (contents / "PlugIns/platforms/libqcocoa.dylib").is_file()
    assert (contents / "Resources/qt.conf").read_text().splitlines() == [
        "[Paths]", "Plugins=PlugIns", "Libraries=Frameworks", "Translations=Resources/translations"]
    for obsolete in (contents/"Resources/python", contents/"Resources/isolation", mac/"AgentIsolationHost", mac/"AgentPlatformProbe",
                     mac/"GameSproutCommandHost"):
        assert not os.path.lexists(obsolete), obsolete
    assert (contents / "Frameworks/libFoundation.dylib").is_file()
    resources = contents/"Resources"
    node = resources/"node/bin/node"
    assert (resources/"rea/node_modules/rea-agents/scripts/rea.mjs").is_file()
    assert json.loads((resources/"rea/node_modules/rea-agents/package.json").read_bytes())["version"]=="7.1.0"
    subprocess.run([node,"--version"],env={},check=True,timeout=20)
    check_plugins(mac, True)
    for path in contents.rglob("*"):
        assert "AgentAppTestHost" not in path.name and not path.name.startswith(("ZAgent","ZNative","ZUiReplay")), path
        if path.is_symlink():
            assert path.resolve(strict=True).is_relative_to(contents), path
    for path in [mac / "AgentApp",resources / "codex-runtime/codex",contents / "Frameworks/libFoundation.dylib",
                 node,
                 *(framework/"Versions/A"/framework.stem for framework in (contents/"Frameworks").glob("*.framework")),
                 *(contents / "PlugIns").rglob("*.dylib"),
                 *[p for p in (mac / "Logic").rglob("*") if p.suffix in (".so",".dylib")]]:
        subprocess.run(["/usr/bin/lipo",path,"-verify_arch","arm64"],check=True)
        details = subprocess.check_output(["/usr/bin/otool","-arch","arm64","-l",path],text=True)
        minimum = re.findall(r"cmd LC_BUILD_VERSION\s+cmdsize \d+\s+platform (?:1|macos)\s+minos ([\d.]+)",details)
        minimum += re.findall(r"cmd LC_VERSION_MIN_MACOSX\s+cmdsize \d+\s+version ([\d.]+)",details)
        assert len(minimum)==1, (path,minimum)
        version = tuple(map(int,minimum[0].split(".")))
        assert 1<=len(version)<=3 and version+(0,)*(3-len(version))<=(27,2,0), (path,version)
        if path.is_relative_to(mac/"Logic") or path.name in {
                "AgentApp","libFoundation.dylib"}:
            assert minimum==["27.2"], (path,minimum)
        for item in re.findall(r"cmd LC_RPATH\s+cmdsize \d+\s+path (.*?) \(offset",details):
            assert item.startswith(("@loader_path", "@executable_path")), (path,item)
            origin = path.parent if item.startswith("@loader_path") else mac
            assert (origin / item.partition("/")[2]).resolve().is_relative_to(contents), (path,item)
        load = subprocess.check_output(["/usr/bin/otool","-arch","arm64","-L",path],text=True)
        for line in load.splitlines()[1:]:
            assert line.strip().startswith(("@rpath/","@loader_path/","@executable_path/","/usr/lib/","/System/")), line
    subprocess.run(["/usr/bin/codesign","--verify","--deep","--strict","--verbose=2",bundle],check=True)
    with tempfile.TemporaryDirectory(dir=bundle.parent) as scratch:
        codex = resources / "codex-runtime/codex"
        version = subprocess.run([codex,"--version"],cwd=scratch,env={"HOME":scratch,"TMPDIR":scratch,"PATH":""},
                                 stdin=subprocess.DEVNULL,capture_output=True,timeout=20,check=True)
        assert re.fullmatch(rb"codex-cli \S+",version.stdout.strip()), (version.stdout,version.stderr)
        print("Relocated resource executable",version.stdout.decode().strip(),sha(codex),flush=True)
        check_rea(resources,Path(scratch))
        print("Moved bundle loaded native addons and inspected a data-only PE",flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app",type=Path,required=True)
    parser.add_argument("--alternate", type=Path, required=os.name == "nt",
                        help="AGENTAPP_TEST_CODEX_ALTERNATE: second complete Release runtime from the same commit")
    parser.add_argument("--bundle",action="store_true",help="Check and move the entire distribution .app")
    parser.add_argument("--arch")
    parser.add_argument("--git")
    args = parser.parse_args()
    # CTest truncates successful JUnit output. Put the result first only after
    # the host has rejected the second package and accepted the restored one.
    output = io.StringIO()
    try:
        with contextlib.redirect_stdout(output):
            receipt = check(args)
        if receipt:
            print(json.dumps(receipt, sort_keys=True))
    finally:
        print(output.getvalue(), end="")
