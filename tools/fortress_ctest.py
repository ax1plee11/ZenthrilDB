"""Parallel offline review of a full ZenthrilDB CTest JUnit report."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
from pathlib import Path
import xml.etree.ElementTree as ET

GROUPS = {
    "transactions": ("Write", "MixedIndexWrite", "Batch"),
    "indexes": ("Index", "BPlusTree"),
    "wal": ("Checkpoint", "Reduction", "Installation"),
    "storage": ("Snapshot", "Lifecycle", "Metadata"),
    "regression": ("Tests", "Security", "Hardening"),
}


def inspect(role, cases):
    checks = {}
    for suffix in GROUPS[role]:
        name = "ZenthrilDB" + suffix
        found = cases.get(name, [])
        if len(found) != 1:
            state = "duplicate" if found else "missing"
        else:
            case = found[0]
            if case.find("failure") is not None or case.find("error") is not None:
                state = "failed"
            elif case.find("skipped") is not None or case.get("status") != "run":
                state = "unconfirmed"
            else:
                state = "passed"
        checks[name] = state
    return checks


def review(path):
    report = {"state": "blocked", "release_authorized": False, "agents": {}, "issues": []}
    try:
        raw = Path(path).read_bytes()
        report["sha256"] = sha256(raw).hexdigest()
        suite = ET.fromstring(raw)
    except (OSError, ET.ParseError, LookupError, ValueError) as exc:
        report["issues"].append(type(exc).__name__)
        return report
    if suite.tag != "testsuite":
        report["issues"].append("expected one CTest testsuite")
        return report
    cases = {}
    for case in suite.findall("testcase"):
        cases.setdefault(case.get("name", ""), []).append(case)
    with ThreadPoolExecutor(max_workers=len(GROUPS)) as pool:
        jobs = {role: pool.submit(inspect, role, cases) for role in GROUPS}
        for role, job in jobs.items():
            try:
                report["agents"][role] = job.result()
            except Exception as exc:
                report["issues"].append(f"{role}: {type(exc).__name__}")
    expected = {"ZenthrilDB" + suffix for group in GROUPS.values() for suffix in group}
    if set(cases) - expected:
        report["issues"].append("unassigned test group")
    for field in ("failures", "disabled", "skipped", "errors", "tests"):
        target = str(len(expected)) if field == "tests" else "0"
        if suite.get(field, "0" if field == "errors" else None) != target:
            report["issues"].append(f"unexpected {field} counter")
    for role, checks in report["agents"].items():
        for name, state in checks.items():
            if state != "passed":
                report["issues"].append(f"{role}/{name}: {state}")
    if not report["issues"]:
        report["state"] = "review"
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    result = review(parser.parse_args().report)
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result["state"] == "review" else 1)
