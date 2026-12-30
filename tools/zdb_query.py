"""Small explicit SQL subset over a local ZenthrilDB CLI. One statement per call."""
import argparse
import json
import re
import subprocess
from dataclasses import dataclass

from zdb_ops import Database

TABLE = r"(?P<table>[A-Za-z_][A-Za-z0-9_]*)"
KEY = r"'(?P<key>(?:[^'\x00]|'')+)'"
WHERE = rf"\s+WHERE\s+key\s*=\s*{KEY}"
RULES = [
    ("select", rf"SELECT\s+(?P<cols>\*|key\s*,\s*value|key|value)\s+FROM\s+{TABLE}(?:{WHERE})?"),
    ("create-table", rf"CREATE\s+TABLE\s+{TABLE}\s*\(\s*key\s+TEXT\s+PRIMARY\s+KEY\s*,\s*value\s+BLOB\s*\)"),
    ("put", rf"REPLACE\s+INTO\s+{TABLE}\s+VALUES\s*\(\s*{KEY}\s*,\s*X'(?P<hex>(?:[0-9a-f]{{2}})*)'\s*\)"),
    ("erase", rf"DELETE\s+FROM\s+{TABLE}{WHERE}"),
]


@dataclass(frozen=True)
class Plan:
    operation: str
    table: str
    key: str | None
    projection: tuple
    value: str | None


def plan(statement):
    for action, pattern in RULES:
        match = re.fullmatch(r"\s*" + pattern + r"\s*;?\s*", statement, re.I | re.ASCII)
        if match:
            fields = match.groupdict()
            key = fields.get("key")
            if key is not None:
                key = key.replace("''", "'")
            columns = fields.get("cols", "*")
            projection = ("key", "value") if columns == "*" else tuple(
                col.strip().lower() for col in columns.split(","))
            if action == "select":
                action = "get" if key is not None else "scan"
            return Plan(action, fields["table"], key, projection, fields.get("hex"))
    raise ValueError("Unsupported statement or invalid SQL subset syntax")


def execute(db, statement, *, allow_write=False):
    request = plan(statement)
    table, key = request.table, request.key
    if request.operation == "scan":
        rows = db.rows(table)
    elif request.operation == "get":
        try:
            value = db.call("get", table, key).strip()
        except subprocess.CalledProcessError as error:
            if error.returncode == 3:
                return []
            raise
        rows = [{"key_hex": key.encode().hex(), "value_hex": value}]
    else:
        if not allow_write:
            raise PermissionError("Writes require --write")
        if request.operation == "create-table":
            db.call("create-table", table)
        elif request.operation == "put":
            db.call("put", table, key, request.value or "-")
        else:
            db.call("erase", table, key)
        return []
    return [{col + "_hex": row[col + "_hex"] for col in request.projection} for row in rows]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", default="zenthrildb")
    parser.add_argument("--write", action="store_true")
    parser.add_argument("--explain", action="store_true")
    parser.add_argument("database")
    parser.add_argument("statement")
    args = parser.parse_args()
    if args.explain:
        print(plan(args.statement).operation)
    else:
        print(json.dumps(execute(Database(args.database, args.exe), args.statement,
                                 allow_write=args.write)))
