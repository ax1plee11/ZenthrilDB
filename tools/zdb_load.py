"""Measure end-to-end CLI latency, including process startup and database open."""
import argparse
import json
import math
from pathlib import Path
import tempfile
import time
from zdb_ops import Database


def measure(executable, count, key_count, indexed):
    with tempfile.TemporaryDirectory() as tmp:
        db = Database(Path(tmp) / "load.zdb", executable)
        db.call("create")
        db.call("create-table", "load")
        if indexed:
            db.call("create-index", "load")
        samples = {"put": [], "get": []}
        wal = db.path.with_suffix(".wal")
        initial = wal.stat().st_size
        for n in range(count):
            key = str(n % key_count)
            value = n.to_bytes(8, "little").hex()
            for op, args in [("put", [value]), ("get", [])]:
                start = time.perf_counter_ns()
                response = db.call(op, "load", key, *args)
                samples[op].append((time.perf_counter_ns() - start) / 1e6)
                if op == "get" and response.strip().lower() != value:
                    raise RuntimeError(f"Read mismatch at {n}")
        result = dict(indexed=indexed, iterations=count, keys=min(count, key_count),
                      wal_growth_bytes=wal.stat().st_size - initial, verify=db.verify())
        for op, values in samples.items():
            values.sort()
            result[op + "_ms"] = {f"p{q}": values[math.ceil(q * count / 100) - 1]
                                  for q in (50, 95, 99)}
        return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", default="zenthrildb")
    parser.add_argument("--count", type=int, default=100)
    parser.add_argument("--keys", type=int, default=50)
    args = parser.parse_args()
    if min(args.count, args.keys) < 1:
        parser.error("Positive counts required")
    for mode in (False, True):
        print(json.dumps(measure(args.exe, args.count, args.keys, mode)), flush=True)
