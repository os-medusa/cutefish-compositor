# SPDX-License-Identifier: BSD-3-Clause
"""Verify the launcher keeps only the requested paths and watches their siblings."""
from pathlib import Path
import tempfile
import unittest

from isolate import preserved_directories, written


class KeptPathsTest(unittest.TestCase):
    def test_nested_builds_preserve_only_the_named_directories(self):
        with tempfile.TemporaryDirectory() as home:
            top = Path(home)
            source = top / "work/src"
            output = top / "work/out"
            recorded = output / "Testing/isolation"
            unrelated = top / "work/other"
            for directory in (source, recorded, unrelated):
                directory.mkdir(parents=True)
            kept = [str(source), str(output), str(recorded), str(top / "missing")]
            self.assertEqual(preserved_directories(home, kept), sorted([str(output), str(source)]))

    def test_kept_ancestors_are_not_writes_but_unkept_siblings_are(self):
        with tempfile.TemporaryDirectory() as home:
            top = Path(home)
            output = top / "work/out"
            output.mkdir(parents=True)
            (output / "test.log").touch()
            self.assertEqual(written(home, [str(output)], ["work"]), [])
            sibling = top / "work/stray"
            sibling.touch()
            self.assertEqual(written(home, [str(output)], ["work"]), [str(sibling)])


if __name__ == "__main__":
    unittest.main()
