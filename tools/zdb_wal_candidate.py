"""Prepare a verified, separate WAL reduction candidate above a byte threshold."""
import argparse
import json
from pathlib import Path
from zdb_ops import Database


def prepare(db, threshold, destination):
    if threshold <= 0:
        raise ValueError("Positive WAL threshold required")
    target = Path(destination).absolute()
    if target.exists():
        raise FileExistsError(target)
    current = db.status(threshold)
    if not current["threshold_reached"]:
        return {"result": "below_threshold", "wal_bytes": current["wal_bytes"]}
    db.call("reduce-wal", target)
    candidate = Database(target / db.path.name, db.exe)
    candidate.call("verify-snapshot")
    candidate.call("verify-baseline")
    reduced = candidate.verify()
    size = candidate.path.with_suffix(".wal").stat().st_size
    db.verify()
    return {"result": "candidate_verified", "source_wal_bytes": current["wal_bytes"],
            "candidate_wal_bytes": size, "candidate": str(candidate.path),
            "smaller": size < current["wal_bytes"], "verification": reduced}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", default="zenthrildb")
    parser.add_argument("--wal-limit", type=int, required=True)
    parser.add_argument("database")
    parser.add_argument("destination")
    options = parser.parse_args()
    print(json.dumps(prepare(Database(options.database, options.exe),
                             options.wal_limit, options.destination)))
