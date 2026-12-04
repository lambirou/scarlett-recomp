#!/usr/bin/env python3
"""Invariants of the local instruction coverage preset.

The chart measures x64 as well as gfx1013/gfx1030. Check that the preset selects
the literal record-writing and coverage-family tests registered by the project,
except for the physical GPU variants.
"""

import json
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
COVERAGE_FAMILIES = ("cpu_", "pixel_aot_", "compute_store_aot_", "mesh_entry_aot_")


def add_test_blocks(text: str):
    """(name, block) for every add_test(NAME ...) registration."""
    for match in re.finditer(r"add_test\(NAME\s+(\S+)", text):
        end = text.find("add_test(", match.end())
        yield match.group(1), text[match.start():end if end >= 0 else len(text)]


class CoverageOnlyModeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        presets = json.loads((ROOT / "CMakePresets.json").read_text(encoding="utf-8"))
        cls.preset = next(preset for preset in presets["testPresets"] if preset["name"] == "coverage")
        test_files = [ROOT / "CMakeLists.txt", *sorted((ROOT / "tests" / "cmake").glob("*.cmake"))]
        cls.test_blocks = [
            (name, block)
            for path in test_files
            for name, block in add_test_blocks(path.read_text(encoding="utf-8"))
            if "$" not in name and not name.endswith("_hardware")
        ]

    def test_selects_dev_and_excludes_only_hardware(self) -> None:
        self.assertEqual(self.preset["inherits"], "dev")
        self.assertEqual(self.preset["filter"]["exclude"], {"name": "_hardware$"})

    def test_selection_covers_every_record_writer(self) -> None:
        pattern = re.compile(self.preset["filter"]["include"]["name"])
        literal = sorted({name for name, block in self.test_blocks if "FORM_COVERAGE_RECORD" in block})
        self.assertTrue(literal, "no literal FORM_COVERAGE_RECORD test was found")
        missing = [name for name in literal if not pattern.match(name)]
        self.assertEqual(missing, [], f"coverage-only selection skips record writers: {missing}")

    def test_selection_covers_each_coverage_family(self) -> None:
        pattern = re.compile(self.preset["filter"]["include"]["name"])
        names = {name for name, _ in self.test_blocks if name.startswith(COVERAGE_FAMILIES)}
        self.assertTrue(names, "no literal coverage-family test was found")
        missing = sorted(name for name in names if not pattern.match(name))
        self.assertEqual(missing, [], f"coverage-only selection skips coverage tests: {missing}")


if __name__ == "__main__":
    unittest.main()
