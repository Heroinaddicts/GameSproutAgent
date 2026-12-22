"""Fault cases for the independent post-build Release audit."""
import hashlib
import json
from pathlib import Path
import tempfile
import unittest
import xml.etree.ElementTree as ET

from CheckWindowsRelease import ALTERNATE, HOST, MAPPED, REQUIRED, check_execution, check_plan, package_receipt


class ReleaseInventory(unittest.TestCase):
    def setUp(self):
        self.tests = {n: dict(name=n, command=["fixture"]) for n in REQUIRED}
        self.tests["Agent.Tools.EngineeringSkills"]["command"].append("--require-tools")
        self.tests["Agent.Tests.CodexDeployment"]["command"].extend(["--verifier", "verifier.exe"])
        self.alternate = str(Path(__file__).resolve().parent / "alternate")
        self.cache = {ALTERNATE: self.alternate}
        self.tests[HOST]["command"].extend(["--alternate", self.alternate])
        self.receipt = dict(source="a"*40, original="b"*64, rejected="c"*64)
        self.suite = ET.Element("testsuite", tests=str(len(REQUIRED)), failures="0", skipped="0", disabled="0")
        for n in REQUIRED:
            case = ET.SubElement(self.suite, "testcase", name=n, status="run")
            if n == HOST:
                self.output = ET.SubElement(case, "system-out")
                self.output.text = json.dumps(self.receipt) + "\nother diagnostic text"

    def test_complete_and_optional(self):
        check_execution(self.suite, check_plan(self.tests.values(), self.cache), self.receipt)
        cache = {**self.cache, "AGENTAPP_TEST_MAPPED_PARENT": "D:/mapped"}
        with self.assertRaises(ValueError):
            check_plan(self.tests.values(), cache)
        optional = check_plan([*self.tests.values(), dict(name=MAPPED, command=["mapped"])], cache)
        with self.assertRaises(ValueError):
            check_execution(self.suite, optional, self.receipt)

    def test_missing_or_substituted_alternate(self):
        for cache in ({}, {ALTERNATE: ""}, {ALTERNATE: "relative"}):
            with self.subTest(cache=cache), self.assertRaises(ValueError):
                check_plan(self.tests.values(), cache)
        for args in ([], ["--alternate"], ["--alternate", self.alternate+"-other"],
                     ["--alternate", self.alternate]*2, ["--alternate", self.alternate, "--alternate=other"]):
            self.tests[HOST]["command"] = ["fixture", *args]
            with self.subTest(args=args), self.assertRaises(ValueError):
                check_plan(self.tests.values(), self.cache)
        for text in ("", "{}", json.dumps({**self.receipt, "rejected": self.receipt["original"]})):
            self.output.text = text
            with self.subTest(text=text), self.assertRaises(ValueError):
                check_execution(self.suite, REQUIRED, self.receipt)

    def test_manifest_only_change_is_not_a_second_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            first, other = Path(tmp)/"original", Path(tmp)/"other"
            first.mkdir()
            other.mkdir()
            def program(data):
                return {"tool.exe": hashlib.sha256(data).hexdigest()}
            (first/"tool.exe").write_bytes(b"one")
            info = dict(source_sha="a"*40, files=program(b"one"),
                        build=dict(kind="cargo", profile="release", target="target"))
            (first/"manifest.json").write_text(json.dumps(info))
            distinct = {**info, "files": program(b"two")}
            for change in (info, {**distinct, "source_sha": "d"*40},
                           {**distinct, "build": {**info["build"], "target": "other"}},
                           {**distinct, "build": {**info["build"], "profile": "dev-small"}}):
                (other/"tool.exe").write_bytes(b"one" if change is info else b"two")
                (other/"manifest.json").write_text(json.dumps(change, indent=2))
                with self.assertRaises(ValueError):
                    package_receipt(first, other)
            (other/"manifest.json").write_text(json.dumps(distinct))
            receipt = package_receipt(first, other)
            self.assertNotEqual(receipt["original"], receipt["rejected"])
            (other/"tool.exe").write_bytes(b"one")
            with self.assertRaises(ValueError):
                package_receipt(first, other)
            (other/"tool.exe").unlink()
            with self.assertRaises(ValueError):
                package_receipt(first, other)

    def test_both_engineering_suites_missing_even_from_plan(self):
        for name in ("Agent.Tools.AssetWeb", "Agent.Tools.DotNetCpp"):
            del self.tests[name]
        with self.assertRaises(ValueError) as caught:
            check_plan(self.tests.values(), self.cache)
        for name in ("Agent.Tools.AssetWeb", "Agent.Tools.DotNetCpp"):
            self.assertIn(name, str(caught.exception))

    def test_bad_registration(self):
        case = self.tests["Agent.Tools.EngineeringSkills"]
        with self.assertRaises(ValueError):
            check_plan([*self.tests.values(), case], self.cache)
        for change in (dict(command=["fixture"]), dict(command=["NOT_AVAILABLE"]), dict(command=[]),
                       dict(properties=[dict(name="DISABLED", value=True)])):
            with self.subTest(change=change), self.assertRaises(ValueError):
                check_plan([{**row, **change} if row is case else row for row in self.tests.values()], self.cache)

    def test_failed_or_partial_execution(self):
        for tag in ("failure", "error", "skipped"):
            node = ET.SubElement(self.suite[0], tag)
            with self.assertRaises(ValueError):
                check_execution(self.suite, REQUIRED, self.receipt)
            self.suite[0].remove(node)
        for key in ("failures", "disabled", "skipped", "tests"):
            original = self.suite.get(key)
            self.suite.set(key, "1")
            with self.assertRaises(ValueError):
                check_execution(self.suite, REQUIRED, self.receipt)
            self.suite.set(key, original)
        self.suite[0].set("status", "notrun")
        with self.assertRaises(ValueError):
            check_execution(self.suite, REQUIRED, self.receipt)
        self.suite.remove(self.suite[0])
        with self.assertRaises(ValueError):
            check_execution(self.suite, REQUIRED, self.receipt)
        self.suite.append(self.suite[0])
        with self.assertRaises(ValueError):
            check_execution(self.suite, REQUIRED, self.receipt)


if __name__ == "__main__":
    unittest.main()
