"""Exercise the installed Windows REA clients with local, generated metadata."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import sqlite3
import subprocess
import sys
import tempfile
import zipfile


def check(app, root):
    script = app.parent / "AgentSkills/asset-engineering/scripts/platforms.py"
    project, temporary = root / "project", root / "private"
    project.mkdir()
    temporary.mkdir()
    marker = "FixtureValueMustStayInSnapshot"
    env = dict(SystemRoot=os.environ["SystemRoot"], TEMP=str(temporary), TMP=str(temporary),
               PATH=str(project), JAVA_HOME=str(project), REA_APKTOOL_COMMAND=str(project / "invalid.cmd"),
               REA_JADX_MCP_JAR=str(project / "invalid.jar"), NODE_OPTIONS="--invalid-test-option")

    def run(expected, *args):
        result = subprocess.run([sys.executable, "-I", "-B", "-S", script, *args], cwd=project,
                                env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=100)
        assert result.returncode == expected, (args, result.returncode, result.stdout[:300], result.stderr[:300])
        response = json.loads(result.stdout)
        assert response["ok"] is (expected == 0) and (not expected or response["reason"])
        assert marker not in str(response) and str(root) not in str(response)
        assert not list(temporary.glob("rea-platform-*"))
        return response

    status = run(0, "probe")
    assert status["apktool"] == "3.0.3" and status["rea"] == "7.1.0"
    assert set(status["supported"]) == {"sqlite", "interface", "apktool", "android"}
    assert set(status["unavailable"]) == {"plist", "assets"}
    for action in status["unavailable"]:
        assert run(2, action, "Demo.app")["reason"] == status["unavailable"][action]

    db = project / "本地.sqlite3"
    connection = sqlite3.connect(db)
    try:
        connection.executescript(f"""CREATE TABLE {marker}(id INTEGER, label TEXT);
            CREATE INDEX labels ON {marker}(label);
            CREATE VIEW summary AS SELECT id FROM {marker};
            INSERT INTO {marker} VALUES(42, '{marker}');""")
    finally:
        connection.close()
    before = db.read_bytes()
    assert run(0, "sqlite", db.name) == dict(ok=True, operation="inspect_sqlite_database",
                                             tables=1, views=1, indexes=1, triggers=0)
    assert db.read_bytes() == before and list(project.iterdir()) == [db]
    (project / (db.name + "-wal")).write_bytes(b"standalone export required")
    run(2, "sqlite", db.name)
    (project / "broken.db").write_bytes(b"not a database")
    run(1, "sqlite", "broken.db")
    (root / "outside.db").write_bytes(before)
    run(2, "sqlite", "../outside.db")
    os.link(root / "outside.db", project / "linked.db")
    run(2, "sqlite", "linked.db")

    package = project / "Demo.app"
    package.mkdir()
    (package / "Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "local.demo",
                                                         "CFBundleExecutable": "Sample"}))
    (package / "Sample").write_bytes(marker.encode())
    (package / "Main.nib").write_bytes(plistlib.dumps({
        "$archiver": "NSKeyedArchiver", "$version": 100000,
        "$objects": ["$null", {"$class": plistlib.UID(2)},
                     {"$classname": "UIView", "$classes": ["UIView", "NSObject"]}],
        "$top": {"root": plistlib.UID(1)}}, fmt=plistlib.FMT_BINARY))
    assert run(0, "interface", package.name) == dict(ok=True, operation="decode_interface_builder",
                                                    documents=1, objects=1, connections=0, complete_hierarchies=1)
    assert (package / "Sample").read_bytes() == marker.encode()
    (package / "Main.nib").write_bytes(b"invalid archive")
    run(1, "interface", package.name)

    apk = project / "Demo.apk"
    with zipfile.ZipFile(apk, "w") as archive:
        archive.writestr("AndroidManifest.xml",
                         b'<manifest xmlns:android="http://schemas.android.com/apk/res/android" '
                         b'package="example.fixture"><application android:label="Fixture"/></manifest>')
        archive.writestr("res/values/strings.xml",
                         f'<resources><string name="app_name">{marker}</string></resources>')
    before = apk.read_bytes()
    assert run(0, "android", apk.name) == dict(ok=True, operation="inspect_android_package",
                                               classes=0, resources=2, permissions=0, components=0,
                                               signature_verification="not_performed")
    assert apk.read_bytes() == before


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve()) as temp:
        check(args.app.resolve(strict=True), Path(temp))
    print("REA platform metadata, isolation, privacy and unavailable backends OK")
