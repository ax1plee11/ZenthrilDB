"""Offline Stage 9.1 diagnostic agents. No release authorization."""
import json
import re
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

RULES = {
    "locks": {
        "nested": (r"outer holds=[01] second writer=[01]", "outer holds=1 second writer=0"),
        "queue": (r"writer=[01] reader=[01] queue=\d+ current=\d+", "writer=0 reader=1 queue=0 current=0"),
        "upgrade": (r"nonholder upgrade=[01] owns X=[01]", "nonholder upgrade=0 owns X=0"),
    },
    "cache": {
        "recent": (r"1 (?:cached|Cannot mark missing page dirty)", "1 cached"),
        "old": (r"2 (?:cached|Cannot mark missing page dirty)", "2 Cannot mark missing page dirty"),
    },
    "records": {
        "read": (r"[0-9a-fA-F]+", "41"),
        "tail": (r"tail-(?:present|absent)", "tail-absent"),
    },
}

def inspect_log(job):
    role, lines = job
    result = {}
    for key, (pattern, expected) in RULES[role].items():
        hits = [line for line in lines if re.fullmatch(pattern, line)]
        state = "unknown" if len(hits) != 1 else "pass" if hits[0] == expected else "fail"
        result[key] = {"state": state, "expected": expected, "observed": hits[:2]}
    return role, result

def analyze(path):
    raw = Path(path).read_bytes()
    codec = "utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
    lines = raw.decode(codec).splitlines()
    with ThreadPoolExecutor(max_workers=3) as pool:
        agents = dict(pool.map(inspect_log, [(role, lines) for role in RULES]))
    checks = [v for group in agents.values() for v in group.values()]
    state = "review" if all(v["state"] == "pass" for v in checks) else "blocked"
    return {"file": Path(path).name, "state": state, "agents": agents}

if __name__ == "__main__":
    reports = []
    for name in sys.argv[1:]:
        try:
            reports.append(analyze(name))
        except (OSError, UnicodeError) as exc:
            reports.append({"file": Path(name).name, "state": "blocked", "error": type(exc).__name__})
    blocked = not reports or any(r["state"] != "review" for r in reports)
    print(json.dumps({"release_authorized": False, "reports": reports}, indent=2))
    sys.exit(1 if blocked else 0)
