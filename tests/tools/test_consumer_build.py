import argparse
import importlib.util
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("consumer_build", Path(__file__).resolve().parents[2] / "tools/consumer_build.py")
driver = importlib.util.module_from_spec(spec)
spec.loader.exec_module(driver)


class BuildPlan(unittest.TestCase):
    def test_metadata_controls_cmake_variant_without_title_branches(self):
        root = Path("/fixture/title")
        meta = {"target": "FixtureGame", "variants": {"europe": {"config": "game.toml",
            "cmake": {"FIXTURE_REGION": "EUROPE"}}}}
        args = argparse.Namespace(variant="europe", generated_dir=None, build_dir=Path("/fixture/build"),
            engine=Path("/fixture/engine"), ui=Path("/fixture/ui"), producer=None,
            mingw_root=None, cmake="cmake", jobs=2, skip_regen=False,
            rom=Path("/fixture/original.gba"), bios=Path("/fixture/bios.bin"), cmake_arg=[],
            generation_inputs={}, profile="quick", version=None, package=False, staged_pins=False)
        plan = driver.commands(root, meta, args)
        # CMake owns generation and its symbol inputs; the driver selects the
        # title variant and passes the original inputs to that shared entry.
        self.assertEqual(len(plan), 2)
        self.assertEqual(plan[0][:3], ["cmake", "-S", str(root)])
        self.assertIn("-DGBA_GAME_VARIANT=europe", plan[0])
        self.assertIn(f"-DGBARECOMP_ROM={args.rom.resolve().as_posix()}", plan[0])
        self.assertIn(f"-DGBARECOMP_BIOS={args.bios.resolve().as_posix()}", plan[0])
        self.assertIn("-DGBARECOMP_BUILD_PROFILE=quick", plan[0])
        self.assertIn("-DGBARECOMP_EXECUTION_PROFILE=hle", plan[0])
        self.assertIn("-DFIXTURE_REGION=EUROPE", plan[-2])
        self.assertTrue(all(flag in plan[-2] for flag in driver.HLE_FLAGS))
        self.assertEqual(plan[-1][-3:], ["FixtureGame", "--parallel", "2"])
        self.assertNotIn("_mmz_build.lock", " ".join(sum(plan, [])))

    def test_hash_failure_leaves_original_unchanged(self):
        with tempfile.TemporaryDirectory() as temp:
            image = Path(temp) / "original.gba"
            image.write_bytes(b"original input")
            with self.assertRaisesRegex(ValueError, "SHA-1 mismatch"):
                driver.verify(image, "0" * 40)
            self.assertEqual(image.read_bytes(), b"original input")


if __name__ == "__main__":
    unittest.main()
