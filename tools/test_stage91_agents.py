import tempfile
import unittest
from pathlib import Path
from stage91_agents import analyze

GOOD = """outer holds=1 second writer=0
writer=0 reader=1 queue=0 current=0
nonholder upgrade=0 owns X=0
1 cached
2 Cannot mark missing page dirty
41
tail-absent
"""

class TestAgents(unittest.TestCase):
    def test_decisions(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "fixture.log"
            for data, expected in [(GOOD, "review"), ("", "blocked"),
                                   (GOOD + "41\n", "blocked"),
                                   (GOOD.replace("tail-absent", "tail-present"), "blocked"),
                                   (GOOD.replace("1 cached", ""), "blocked")]:
                for codec in ("utf-8-sig", "utf-16"):
                    with self.subTest(data=data, codec=codec):
                        path.write_text(data, encoding=codec)
                        self.assertEqual(analyze(path)["state"], expected)

if __name__ == "__main__":
    unittest.main()
