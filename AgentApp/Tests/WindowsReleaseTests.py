"""Fault cases for the independent post-build Release audit."""
import unittest
import xml.etree.ElementTree as ET

from CheckWindowsRelease import REQUIRED, check_execution, check_plan


class ReleaseInventory(unittest.TestCase):
    def setUp(self):
        self.tests = {n: dict(name=n, command=["fixture"]) for n in REQUIRED}
        self.tests["Agent.Tools.EngineeringSkills"]["command"].append("--require-tools")
        self.tests["Agent.Tests.CodexDeployment"]["command"].extend(["--verifier", "verifier.exe"])
        self.suite = ET.Element("testsuite", tests=str(len(REQUIRED)), failures="0", skipped="0", disabled="0")
        for n in REQUIRED:
            ET.SubElement(self.suite, "testcase", name=n, status="run")

    def test_complete_and_optional(self):
        check_execution(self.suite, check_plan(self.tests.values(), {}))
        cache = {"AGENTAPP_TEST_MAPPED_PARENT": "D:/mapped"}
        with self.assertRaises(ValueError):
            check_plan(self.tests.values(), cache)
        check_plan([*self.tests.values(), dict(name="Agent.Desktop.MappedProject", command=["mapped"])], cache)

    def test_both_engineering_suites_missing_even_from_plan(self):
        for name in ("Agent.Tools.AssetWeb", "Agent.Tools.DotNetCpp"):
            del self.tests[name]
        with self.assertRaises(ValueError) as caught:
            check_plan(self.tests.values(), {})
        for name in ("Agent.Tools.AssetWeb", "Agent.Tools.DotNetCpp"):
            self.assertIn(name, str(caught.exception))

    def test_bad_registration(self):
        case = self.tests["Agent.Tools.EngineeringSkills"]
        with self.assertRaises(ValueError):
            check_plan([*self.tests.values(), case], {})
        for change in (dict(command=["fixture"]), dict(command=["NOT_AVAILABLE"]), dict(command=[]),
                       dict(properties=[dict(name="DISABLED", value=True)])):
            with self.subTest(change=change), self.assertRaises(ValueError):
                check_plan([{**row, **change} if row is case else row for row in self.tests.values()], {})

    def test_failed_or_partial_execution(self):
        for tag in ("failure", "error", "skipped"):
            node = ET.SubElement(self.suite[0], tag)
            with self.assertRaises(ValueError):
                check_execution(self.suite, REQUIRED)
            self.suite[0].remove(node)
        for key in ("failures", "disabled", "skipped", "tests"):
            original = self.suite.get(key)
            self.suite.set(key, "1")
            with self.assertRaises(ValueError):
                check_execution(self.suite, REQUIRED)
            self.suite.set(key, original)
        self.suite[0].set("status", "notrun")
        with self.assertRaises(ValueError):
            check_execution(self.suite, REQUIRED)
        self.suite.remove(self.suite[0])
        with self.assertRaises(ValueError):
            check_execution(self.suite, REQUIRED)
        self.suite.append(self.suite[0])
        with self.assertRaises(ValueError):
            check_execution(self.suite, REQUIRED)


if __name__ == "__main__":
    unittest.main()
