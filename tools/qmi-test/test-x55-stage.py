#!/usr/bin/env python3
"""Check optional SDX55 image staging using generated, public fixtures."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location(
    "stage_x55", Path(__file__).resolve().parents[2] / "devices/munch/stage-x55.py"
)
stage_x55 = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(stage_x55)


class EFSStaging(unittest.TestCase):
    def test_private_pair_and_optional_third(self):
        with tempfile.TemporaryDirectory() as work:
            base = Path(work)
            source = base / "source"
            target = base / "target"
            source.mkdir()
            for number in (1, 2, 3):
                (source / f"efs{number}.bin").write_bytes(bytes([number]) * 512)
            self.assertTrue(stage_x55.stage_efs(source, target))
            for number in (1, 2, 3):
                image = target / f"mdm1m9kefs{number}.bin"
                self.assertEqual(image.read_bytes(), bytes([number]) * 512)
                self.assertEqual(image.stat().st_mode & 0o777, 0o600)

            (source / "efs3.bin").unlink()
            another = base / "pair-only"
            self.assertTrue(stage_x55.stage_efs(source, another))
            self.assertFalse((another / "mdm1m9kefs3.bin").exists())

    def test_missing_source_and_incomplete_pair(self):
        with tempfile.TemporaryDirectory() as work:
            source = Path(work) / "source"
            target = Path(work) / "target"
            self.assertFalse(stage_x55.stage_efs(source, target))
            self.assertFalse(target.exists())
            source.mkdir()
            (source / "efs1.bin").write_bytes(bytes(512))
            with self.assertRaises(ValueError):
                stage_x55.stage_efs(source, target)
            self.assertFalse(target.exists())


if __name__ == "__main__":
    unittest.main()
