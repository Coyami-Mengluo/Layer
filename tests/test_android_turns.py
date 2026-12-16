"""Offline accounting checks. No emulator or benchmark runs on the build host."""
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import android_cpu
import android_turns


def row(**fields):
    record = dict(online=2, turns=1, boost=0, moveMs=108, parallel=0, parallelSteps=0,
                  extraTicks=0, spanNs=1000000000, offsetNs=1000000000, retired=10000000,
                  jit=8000000, nativeLinks=100000, blocks=1000000, touch=15, ticks=3000000,
                  reads3d=0, draws=4, graphicsErrors=0, glErrors=0, readbacks=0, faults=0,
                  compiled=2, runNs=1000000000, presented=2, fastTurns=1, turnHits=15,
                  turnProbes=40, crossRuns=3)
    record.update(fields)
    return record


class RotationTest(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.paths=[Path(tmp.name)/name for name in ("dragA","dragB")]
        for path in self.paths:
            path.with_suffix(".ns").write_text("100\n1000000100\n2000000100\n")

    @patch("android_turns.read")
    def test_preserve_gaps_only_inside_capture(self, read):
        info=dict(samples=2, surfaceFPS=10, windowFPS=2, gapMs=100)
        read.side_effect=[(info,[row()],[100,100000100]),(info,[row()],[100,300000100])]
        report=android_turns.summarize(self.paths,True)
        self.assertEqual((report["activeFps"],report["fullFps"],report["p95Ms"]),(5,2,300))
        self.assertEqual(report["all"]["hitPct"],37.5)
        self.assertEqual(report["all"]["mips"],10)

    @patch("android_turns.read")
    def test_exclude_incomparable_runs(self, read):
        for changes in (dict(fastTurns=0),dict(parallelSteps=1),dict(extraTicks=2),dict(moveMs=55)):
            read.return_value=({},[row(),row(**changes)],[1,1000000001])
            with self.assertRaises(ValueError):
                android_turns.summarize(self.paths[:1],False)
        read.return_value=({},[row()],[])
        with self.assertRaises(ValueError):
            android_turns.summarize(self.paths[:1],False)

    @patch("android_cpu.android_profile.read")
    def test_offscreen_requires_opt_in_and_exact_instructions(self, read):
        read.return_value=({},[row()],[])
        path=self.paths[0]
        cpu=path.with_suffix(".cpu")
        header=("endNs=1000000100 parts=1 slow=500000 cached=1400000 direct=100000 "
                "s_native=3 s_lookup=1 prefix=111 calls=2000000\n")
        chunk="endNs=1000000100 part=0 o247=123\n"
        cpu.write_text(header+chunk)
        with self.assertRaises(ValueError):
            android_cpu.collect(path)
        data=android_cpu.collect(path,cpu_only=True)
        self.assertNotIn("presented",data[0][0])
        result=android_cpu.summarize(data)
        self.assertEqual(result["top20"][0][:2],("F7",123))
        self.assertEqual(sum(result["instructions"].values()),10000000)
        self.assertEqual(result["phase_pct"]["native"],75)
        for invalid in (header,header+chunk+chunk,header.replace("1400000","1400001")+chunk):
            cpu.write_text(invalid)
            with self.assertRaises(ValueError):
                android_cpu.collect(path,cpu_only=True)


if __name__ == "__main__":
    unittest.main()
