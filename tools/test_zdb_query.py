import sys
import tempfile
import unittest
from pathlib import Path
from zdb_query import Database, execute, plan

EXE = sys.argv.pop(1)


class QueryTests(unittest.TestCase):
    def test_parser(self):
        for sql in ["DELETE FROM t", "SELECT * FROM t; DELETE FROM t",
                    "REPLACE INTO t VALUES ('k',X'F')", "SELECT * FROM ../t"]:
            with self.assertRaises(ValueError):
                plan(sql)
        self.assertEqual(plan("SELECT * FROM t").operation, "scan")
        self.assertEqual(plan("select value from t where key='a'").operation, "get")

    def test_execution(self):
        with tempfile.TemporaryDirectory() as tmp:
            db = Database(Path(tmp) / "query.zdb", EXE)
            db.call("create")
            create = "CREATE TABLE notes (key TEXT PRIMARY KEY, value BLOB)"
            with self.assertRaises(PermissionError):
                execute(db, create)
            execute(db, create, allow_write=True)
            query = "SELECT value FROM notes WHERE key = 'a''b';"
            for value in ["00ff", ""]:
                execute(db, f"REPLACE INTO notes VALUES ('a''b', X'{value}')", allow_write=True)
                self.assertEqual(execute(db, query), [{"value_hex": value}])
                self.assertEqual(execute(db, "SELECT key FROM notes"), [{"key_hex": "612762"}])
            execute(db, "DELETE FROM notes WHERE key='a''b'", allow_write=True)
            self.assertEqual(execute(db, query), [])
            db.verify()


if __name__ == "__main__":
    unittest.main()
