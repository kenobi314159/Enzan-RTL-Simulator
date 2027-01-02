#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the GUI benchmark runner's success and failure paths."""

import os
import pathlib
import subprocess
import tempfile
import unittest

RUNNER = pathlib.Path(__file__).resolve().parents[1] / "run-gui.py"


class GuiBenchmarkRunnerTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = pathlib.Path(self.directory.name)
        self.binary = self.path / "benchmark"
        self.binary.write_text(
            "#!/usr/bin/env python3\n"
            "import os, sys\n"
            "mode = os.environ.get('FAKE_GUI_MODE', '')\n"
            "if mode == 'error': sys.exit(7)\n"
            "if mode == 'missing': sys.exit(0)\n"
            "if sys.argv[3] == 'startup': print('result\\t2\\t0\\t50\\t4098\\t0')\n"
            "elif sys.argv[3] == 'run': print('result\\t2\\t4\\t50\\t2050\\t14342')\n"
            "else: print('result\\t2\\t3\\t50\\t258\\t' + ('1' if mode == 'shape' else '1798'))\n"
        )
        self.binary.chmod(0o755)
        self.reference = self.path / "reference.tsv"
        self.reference.write_text(
            "case\tmax_ms\tmax_mb\tscopes\tsignals\nstartup\t10\t100\t4098\t0\nwaves\t10\t100\t258\t1798\n"
            "run\t10\t100\t2050\t14342\n"
        )
        self.results = self.path / "results.tsv"

    def run_benchmark(self, mode=""):
        return subprocess.run(
            [str(RUNNER), "--check", str(self.reference), str(self.binary), str(self.results)],
            env={**os.environ, "FAKE_GUI_MODE": mode},
            capture_output=True,
            text=True,
            check=False,
        )

    def test_records_every_checked_case(self):
        result = self.run_benchmark()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(self.results.read_text().splitlines()), 4)

    def test_rejects_missing_rows_and_failed_process(self):
        for mode in ("missing", "error"):
            with self.subTest(mode=mode):
                self.assertNotEqual(self.run_benchmark(mode).returncode, 0)

    def test_rejects_wrong_signal_count(self):
        result = self.run_benchmark("shape")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("expected 258 scopes and 1798 signal rows", result.stderr)

    def test_rejects_exceeded_limit(self):
        self.reference.write_text(
            "case\tmax_ms\tmax_mb\tscopes\tsignals\nstartup\t1\t100\t4098\t0\nwaves\t10\t100\t258\t1798\n"
            "run\t10\t100\t2050\t14342\n"
        )
        result = self.run_benchmark()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("exceeds 1 ms", result.stderr)

    def test_rejects_exceeded_memory(self):
        self.reference.write_text(self.reference.read_text().replace("run\t10\t100", "run\t10\t49"))
        result = self.run_benchmark()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("FAILED run: 50 MiB exceeds 49 MiB", result.stderr)

    def test_rejects_missing_reference_case(self):
        self.reference.write_text("case\tmax_ms\tmax_mb\tscopes\tsignals\nstartup\t10\t100\t4098\t0\n")
        self.assertNotEqual(self.run_benchmark().returncode, 0)


if __name__ == "__main__":
    unittest.main()
