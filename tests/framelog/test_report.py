"""Run with python3 tests/framelog/test_report.py. No console or game files required."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


class FrameLogTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)

    def capture(self, name, polygons, work=8):
        path = self.folder / name
        with path.open('wb') as output:
            output.write(struct.pack('>4I', 0x4E464C47, 1000, 0, 0))
            # Start just before the 32-bit timer wraps. The first frame sets the baseline.
            for i, count in enumerate([0, *polygons]):
                tick = (i * 17 - 10) & 0xFFFFFFFF
                output.write(struct.pack('>4I', 2, tick, (tick + 17 - work) & 0xFFFFFFFF, count))
        return path

    def report(self, *args):
        return subprocess.check_output([sys.executable, Path(__file__).with_name('report.py'), *args], text=True)

    def test_short_pair(self):
        a = self.capture('a', [10, 20, 30])
        b = self.capture('b', [10, 20], work=10)
        result = self.report(a, b)
        self.assertIn('2 of 2 frames', result)
        self.assertIn('8.000 ms and 10.000 ms, +2.000 ms (+25.00%)', result)
        self.assertNotIn('not of the same scenes', result)

    def test_different_short_pair(self):
        result = self.report(self.capture('a', [10]), self.capture('b', [20]))
        self.assertIn('0 of 1 frames', result)
        self.assertNotIn('windows that match throughout:', result)

    def test_empty_pair(self):
        result = self.report(self.capture('a', []), self.capture('b', [10]))
        self.assertIn('No frames in common', result)

    def test_zero_work(self):
        result = self.report(self.capture('a', [3], work=0), self.capture('b', [3]))
        self.assertIn('0.000 ms and 8.000 ms, +8.000 ms', result)

    def test_invalid_window(self):
        for value in ([], ['bad'], ['0'], ['-1']):
            with self.subTest(value=value):
                result = subprocess.run([sys.executable, Path(__file__).with_name('report.py'),
                                         self.capture('a', [1]), '--window', *value],
                                        capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn('Traceback', result.stderr)

    def test_full_windows_exclude_partial_tail(self):
        a = self.capture('a', [1, 2, 3, 4, 5])
        b = self.capture('b', [1, 2, 3, 9, 5])
        self.assertIn('2 frames in windows that match', self.report(a, b, '--window', '2'))


if __name__ == '__main__':
    unittest.main()
