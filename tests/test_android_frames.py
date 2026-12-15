"""Offline checks for package selection and Android presentation timestamps."""
import unittest
from android_frames import PACKAGES, describe, parse, surface_pattern, surface_names, sustained


class FrameTest(unittest.TestCase):
    def test_packages_are_isolated(self):
        for selected in PACKAGES:
            pattern = surface_pattern(selected)
            for variant, package in PACKAGES.items():
                component = package + "/dev.layer.vm.ConsoleActivity"
                for name in (f"SurfaceView - {component}#15", f"SurfaceView[legacy] - {component}#16",
                             f"SurfaceView[{component}]#5", f"SurfaceView[{component}](BLAST)#99"):
                    self.assertEqual(bool(pattern.fullmatch(name)), variant == selected)
                for name in (f"SurfaceView['bad] - {component}#1", f"SurfaceView[{component}]#1;echo",
                             f"SurfaceView[{package}/dev.layer.vm.LibraryActivity]#8"):
                    self.assertIsNone(pattern.fullmatch(name))

    def test_android17_names(self):
        target = "7435903 SurfaceView[dev.layer.vm.perfa/dev.layer.vm.ConsoleActivity](BLAST)#31079"
        record = "RequestedLayerState{" + target + " parentId=31078}"
        samples = [record, record.replace("perfa", "perftuned"), record.replace("743", "Background for 743"),
                   record.replace("743", "'743"), record + ";echo", target + "'", "RequestedLayerState{" + target]
        self.assertEqual(list(surface_names(samples, surface_pattern("phone-base"))), [target])
        self.assertFalse(list(surface_names(samples, surface_pattern("release"))))

    def test_frozen_presents_never_become_fps(self):
        rows = ["1 8 15", "2 8 10000015", "3 8 20000015", "4 8 9223372036854775807"]
        self.assertEqual(list(parse(rows)), [8])
        with self.assertRaises(ValueError):
            describe(parse(rows))
        ready = parse(rows, ready_times=True)
        self.assertEqual(sorted(ready), [15, 10000015, 20000015])
        self.assertIn("100.00 buffers/s (ready only, NOT display FPS)",
                      describe(ready, ready_times=True))

    def test_sustained_span_excludes_stale_data(self):
        self.assertTrue(sustained([1000, 16_666_667, 31_980_000_000], 32))
        self.assertFalse(sustained([12, 32_000_000_000_000], 32))
        self.assertFalse(sustained([31_900_000_000, 32_000_000_000], 32))
        self.assertFalse(sustained([1], 32))

    def test_deduplicate_and_reject_pending(self):
        frames = parse(["16666666", "1 0 3", "0 9223372036854775807 0", "bad 1 2", "1 10 9",
                        "1 10 9", "1 10000010 7", "1 40000010 4"])
        self.assertEqual(sorted(frames), [10, 10000010, 40000010])
        self.assertIn("50.00 fps, median 20.00 ms, p95 30.00 ms", describe(frames))
        with self.assertRaises(ValueError):
            describe([100, 100])


if __name__ == "__main__":
    unittest.main()
