"""Run against a built CLI with python -B tools/test_zdb_ops.py PATH_TO_CLI."""
import sys
import tempfile
import unittest
from pathlib import Path
from zdb_ops import Database, import_new

EXE = sys.argv.pop(1)


class Operations(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.db = Database(self.root / "source.zdb", EXE)
        self.db.call("create")
        self.db.call("create-table", "t")
        self.db.call("put", "t", "alpha", "00ff80")
        self.db.call("put", "t", "empty", "-")

    def test_roundtrip(self):
        for suffix in ["csv", "json"]:
            target = self.root / suffix
            file = self.root / ("table." + suffix)
            self.assertEqual(self.db.export("t", file), 2)
            with self.assertRaises(FileExistsError):
                self.db.export("t", file)
            import_new(file, "t", target, EXE)
            restored = Database(target / "data.zdb", EXE)
            self.assertCountEqual(restored.rows("t"), self.db.rows("t"))
            with self.assertRaises(FileExistsError):
                import_new(file, "t", target, EXE)

    def test_invalid(self):
        file = self.root / "bad.csv"
        for rows in ["61,01\n61,02", "62,abc", "00,01", "gg,ff"]:
            file.write_text("key_hex,value_hex\n" + rows, encoding="utf-8")
            with self.assertRaises(ValueError):
                import_new(file, "t", self.root / "bad", EXE)
            self.assertFalse((self.root / "bad").exists())

    def test_monitor(self):
        size = self.db.path.with_suffix(".wal").stat().st_size
        self.assertTrue(self.db.status(size)["threshold_reached"])
        self.assertFalse(self.db.status(size + 1)["threshold_reached"])
        Path(str(self.db.path) + ".install").touch()
        with self.assertRaises(ValueError):
            self.db.status(size)


if __name__ == "__main__":
    unittest.main()
