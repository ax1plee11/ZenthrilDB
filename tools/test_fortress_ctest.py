import tempfile
from pathlib import Path
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET

import fortress_ctest as fc


class ReportTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "report.xml"
        self.root = ET.Element("testsuite", tests="14", failures="0", skipped="0", disabled="0")
        for suffix in ("Write MixedIndexWrite Batch Index BPlusTree Checkpoint Reduction "
                       "Installation Snapshot Lifecycle Metadata Tests Security Hardening").split():
            ET.SubElement(self.root, "testcase", name="ZenthrilDB" + suffix, status="run")

    def run_report(self, expected="blocked"):
        ET.ElementTree(self.root).write(self.path)
        before = self.path.read_bytes()
        report = fc.review(self.path)
        self.assertEqual(self.path.read_bytes(), before)
        self.assertFalse(report["release_authorized"])
        self.assertEqual(report["state"], expected)
        return report

    def test_complete(self):
        result = self.run_report("review")
        self.assertEqual(len(result["agents"]), 5)
        self.assertEqual(sum(map(len, result["agents"].values())), 14)

    def test_missing_and_duplicate(self):
        self.root[0].set("name", self.root[1].get("name"))
        self.assertEqual(len(self.run_report()["issues"]), 2)

    def test_failed_even_with_zero_counter(self):
        ET.SubElement(self.root[5], "failure")
        self.assertIn("wal/ZenthrilDBCheckpoint: failed", self.run_report()["issues"])

    def test_skip(self):
        ET.SubElement(self.root[3], "skipped")
        self.run_report()

    def test_wrong_counter(self):
        self.root.set("errors", "1")
        self.run_report()

    def test_missing_and_broken_input(self):
        self.assertEqual(fc.review(self.path)["state"], "blocked")
        self.path.write_bytes(b"<broken")
        self.assertEqual(fc.review(self.path)["state"], "blocked")

    def test_unknown_group(self):
        ET.SubElement(self.root, "testcase", name="new", status="run")
        self.run_report()

    def test_agent_exception(self):
        original = fc.inspect
        def failing(role, cases):
            if role == "storage":
                raise RuntimeError()
            return original(role, cases)
        with patch.object(fc, "inspect", failing):
            self.assertEqual(len(self.run_report()["agents"]), 4)


if __name__ == "__main__":
    unittest.main()
