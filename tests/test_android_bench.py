"""Parser checks for the Android A/B harness. No USB device is accessed."""
import unittest
import android_bench as bench


class PhoneBenchTest(unittest.TestCase):
    def test_differentiate_arm_boot_and_load_loop(self):
        self.assertEqual(bench.arguments("a", "armloop"), ["./armloop-a"])
        self.assertIn("aarch64.iso", bench.arguments("a", "arm"))
        self.assertIn("x86_64.iso", bench.arguments("b", "live2"))
        self.assertEqual(bench.arguments("a", "disk"), ["./disk-a", "--benchmark"])
        self.assertEqual(bench.arguments("b", "cpu"), ["./cpu-b", "direct64.bin"])

    def test_missing_or_truncated_result(self):
        for case in ("speed", "boot1", "live2", "arm", *bench.PROBES):
            with self.subTest(case=case), self.assertRaises(RuntimeError):
                bench.metrics(case, "truncated\n")
        with self.assertRaises(RuntimeError):
            bench.metrics("boot1", "LayerBootOK aarch64\nMATCH steps=8 time=1.0s")
        with self.assertRaises(RuntimeError):
            bench.metrics("livearm", "LayerBootOK aarch64\nMATCH steps=8 time=1.0s")

    def test_require_complete_guest_checks(self):
        arm = ("ARM64-LDR-B iterations=12000000 ns/iter=23.5 checksum=OK\n"
               "ARM64-fault iterations=100000 ns/iter=9300 checksum=OK\n")
        self.assertEqual(bench.metrics("armloop", arm)["ARM64-fault_ns"], 9300)
        for broken in (arm.replace("9300 checksum=OK", "9300"), arm.replace("fault", "unknown"),
                       arm.replace("9300", "0")):
            with self.assertRaises(RuntimeError):
                bench.metrics("armloop", broken)

    def test_group_size_is_part_of_the_metric(self):
        text = "".join(f"ring={size:2} median={time} us/request\n"
                       for size, time in [(1, 31), (8, 4), (32, 1.2)])
        self.assertEqual(bench.metrics("gfx", text), {"ring1_us": 31, "ring8_us": 4, "ring32_us": 1.2})
        with self.assertRaises(RuntimeError):
            bench.metrics("gfx", text.replace("ring=32", "ring=16"))


if __name__ == "__main__":
    unittest.main()
