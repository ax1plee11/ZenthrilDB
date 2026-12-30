"""Offline operations for the ZenthrilDB CLI. Python 3.10+."""
import argparse
import csv
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time
import uuid

FIELDS = ["key_hex", "value_hex"]


class Database:
    def __init__(self, path, executable="zenthrildb"):
        self.path = Path(path).absolute()
        self.exe = str(executable)

    def call(self, cmd, *args):
        return subprocess.run([self.exe, cmd, self.path, *args], check=True,
                              stdout=subprocess.PIPE, encoding="utf-8").stdout

    def verify(self):
        return json.loads(self.call("verify"))

    def rows(self, table):
        return [json.loads(line) for line in self.call("scan", table).splitlines()]

    def export(self, table, filename):
        self.verify()
        rows = self.rows(table)
        with Path(filename).open("x", encoding="utf-8", newline="") as stream:
            if Path(filename).suffix.lower() == ".csv":
                writer = csv.DictWriter(stream, fieldnames=FIELDS)
                writer.writeheader()
                writer.writerows(rows)
            else:
                json.dump(rows, stream, indent=2)
        return len(rows)

    def backup(self, directory):
        self.verify()
        self.call("backup", directory)
        return Database(Path(directory) / self.path.name, self.exe).verify()

    def status(self, threshold):
        # A logical path with a selector may point at a different WAL.
        if Path(str(self.path) + ".install").exists():
            raise ValueError("Use the active generation path for WAL metrics")
        metrics = self.verify()
        size = self.path.with_suffix(".wal").stat().st_size
        return dict(metrics, wal_bytes=size, threshold_reached=size >= threshold)


def load_rows(filename):
    with Path(filename).open(encoding="utf-8-sig", newline="") as stream:
        if Path(filename).suffix.lower() == ".csv":
            reader = csv.DictReader(stream)
            if reader.fieldnames != FIELDS:
                raise ValueError("Expected key_hex,value_hex")
            rows = list(reader)
        else:
            rows = json.load(stream)
    if not isinstance(rows, list):
        raise ValueError("Expected a JSON array")
    result = {}
    for row in rows:
        if not isinstance(row, dict) or set(row) != set(FIELDS):
            raise ValueError("Invalid columns")
        for value in row.values():
            if not isinstance(value, str) or not re.fullmatch(r"(?:[a-fA-F0-9]{2})*", value):
                raise ValueError("Invalid hex bytes")
        key = bytes.fromhex(row["key_hex"]).decode("utf-8")
        if not key or "\0" in key or key in result:
            raise ValueError("Invalid or duplicate CLI key")
        result[key] = row["value_hex"].lower()
    return result


def import_new(filename, table, directory, executable):
    """Build and verify in private staging. Never merge into a live database."""
    rows = load_rows(filename)
    dest = Path(directory).absolute()
    if dest.exists():
        raise FileExistsError(dest)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        db = Database(Path(tmp) / "data.zdb", executable)
        db.call("create")
        db.call("create-table", table)
        for key, value in rows.items():
            db.call("put", table, key, value or "-")
        db.verify()
        actual = db.rows(table)
        if len(actual) != len(rows) or {
            bytes.fromhex(r["key_hex"]).decode("utf-8"): r["value_hex"].lower()
            for r in actual
        } != rows:
            raise ValueError("Round-trip mismatch")
        return db.backup(dest)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", default="zenthrildb")
    commands = parser.add_subparsers(dest="action", required=True)
    for name, fields in [("export", ["database", "table", "file"]),
                         ("import-new", ["file", "table", "directory"]),
                         ("backup", ["database", "directory"]),
                         ("status", ["database"])]:
        cmd = commands.add_parser(name)
        for field in fields:
            cmd.add_argument(field)
        if name in ("status", "backup"):
            cmd.add_argument("--interval", type=int, default=0, help="Repeat every N seconds")
        if name == "status":
            cmd.add_argument("--wal-limit", type=int, required=True, help="Alert threshold in bytes")
    args = parser.parse_args()
    if getattr(args, "interval", 0) < 0 or getattr(args, "wal_limit", 1) <= 0:
        parser.error("Invalid interval or threshold")
    if args.action == "import-new":
        print(json.dumps(import_new(args.file, args.table, args.directory, args.exe)))
        return
    db = Database(args.database, args.exe)
    if args.action == "export":
        print(json.dumps({"exported": db.export(args.table, args.file)}))
        return
    while True:
        if args.action == "status":
            result = db.status(args.wal_limit)
        else:
            target = Path(args.directory) / (time.strftime("%Y%m%d-%H%M%S-") + uuid.uuid4().hex)
            target.parent.mkdir(parents=True, exist_ok=True)
            result = dict(db.backup(target), directory=str(target))
        print(json.dumps(result), flush=True)
        if not args.interval:
            return
        time.sleep(args.interval)


if __name__ == "__main__":
    main()
