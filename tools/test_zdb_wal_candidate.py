import hashlib
from pathlib import Path
import tempfile
import sys
import unittest
from zdb_wal_candidate import Database, prepare

EXE = sys.argv.pop(1)


class CandidateTest(unittest.TestCase):
    def test_candidate(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            db = Database(root / "test.zdb", EXE)
            db.call("create")
            db.call("create-table", "notes")
            for n in range(8):
                db.call("put", "notes", "key", f"{n:02x}")
            target = root / "candidate"
            def source():
                return {p.name: hashlib.sha256(p.read_bytes()).digest()
                        for p in root.iterdir() if p.is_file() and p.suffix != ".lock"}
            before = source()
            self.assertEqual(prepare(db, 2**40, target)["result"], "below_threshold")
            self.assertFalse(target.exists())
            result = prepare(db, 1, target)
            self.assertEqual(result["result"], "candidate_verified")
            self.assertEqual(before, source())
            self.assertEqual(Database(result["candidate"], EXE).rows("notes"), db.rows("notes"))
            with self.assertRaises(FileExistsError):
                prepare(db, 1, target)


if __name__ == "__main__":
    unittest.main()
