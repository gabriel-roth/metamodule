#!/usr/bin/env python3
"""Tests mm.py against a fake MetaModule console. Run: python3 test_mm.py"""

import contextlib
import io
import json
import math
import os
import pty
import struct
import sys
import tempfile
import threading
import tty
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mm  # noqa: E402


def hexf(x):
    return struct.pack(">f", x).hex()


def render_text(gain=1.0, frames=64, offset=0.0):
    rows = [f"r {hexf(gain * math.sin(i / 5) + offset)}" for i in range(frames)]
    return [f"render slug=A:B in=audio frames={frames} columns=0.0"] + rows


ANSWERS = {
    "info": ["info cpu_tools=1 sr=48000", "#done ok"],
    "cpu 1": ["patch load=12.50", "module id=1 load=3.10 slug=A:B", "#done ok"],
    "bench A:B in=lfo": ["bench slug=A:B in=lfo frames=8192", "cycles avg=123.5 max=200", "load avg=0.7",
                         "events instr=100.0", "output hash=00ff12ab nonfinite=0", "#done ok"],
    "render A:B": render_text() + ["#done ok"],
    "render A:C": render_text()[:-5] + ["#done ok"],
    "bench X:Y": ["error: no module X:Y", "#done error"],
    "prof A:B": ["prof slug=A:B in=audio frames=10 samples=10", "plugin base=c0001000 size=4096 name=My Plugin",
                 "s c0001010 c0001000 3", "s 80000104 c0001020 7", "#done ok"],
}


class FakeDevice:
    """Echoes, and answers like the firmware"""

    def __init__(self):
        self.master, self.slave = pty.openpty()
        tty.setraw(self.master)
        tty.setraw(self.slave)
        self.port = os.ttyname(self.slave)
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        line = b""
        while True:
            for c in os.read(self.master, 1024):
                if c != 13:
                    line += bytes([c])
                    continue
                out = line.decode() + "\n"
                answer = ANSWERS.get(line.decode())
                if answer:
                    out += "".join(a + "\n" for a in answer)
                elif answer is None:
                    out += f"Unknown command '{line.decode()}'\n"
                os.write(self.master, (out + "> ").encode())
                line = b""


class Tests(unittest.TestCase):
    def setUp(self):
        self.dev = FakeDevice()

    def run_mm(self, *args):
        out, err = io.StringIO(), io.StringIO()
        argv, sys.argv = sys.argv, ["mm.py", "--port", self.dev.port, *args]
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = mm.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def test_run(self):
        code, out, _ = self.run_mm("run", "cpu", "1")
        self.assertEqual(code, 0)
        self.assertIn("patch load=12.50", out)

    def test_errors(self):
        code, _, err = self.run_mm("bench", "X:Y")
        self.assertEqual(code, 1)
        self.assertIn("no module X:Y", err)
        code, _, err = self.run_mm("run", "bogus")
        self.assertEqual(code, 1)
        self.assertIn("does not have the CPU tools", err)

    def test_bench(self):
        code, out, _ = self.run_mm("bench", "A:B", "in=lfo", "--repeat", "2")
        self.assertEqual(code, 0)
        result = json.loads(out)
        self.assertEqual(result["cycles"]["avg"], 123.5)
        self.assertEqual(result["output"]["hash"], "00ff12ab")
        self.assertTrue(result["same_output_every_run"])

    def test_prof(self):
        with tempfile.NamedTemporaryFile("w", suffix=".txt") as f:
            f.write("80000100 T sinf\n80000200 T cosf\n")
            f.flush()
            code, out, _ = self.run_mm("prof", "A:B", "--fw-symbols", f.name)
        self.assertEqual(code, 0)
        self.assertIn("70.0%  [firmware] sinf", out)
        self.assertIn("called from My Plugin+0x20", out)
        self.assertIn("30.0%  My Plugin+0x10", out)

    def test_render(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "a")
            self.assertEqual(self.run_mm("render", "A:B", "-o", path)[0], 0)
            self.assertEqual(self.run_mm("compare", path, path)[0], 0)
            # Lines went missing
            self.assertEqual(self.run_mm("render", "A:C", "-o", path)[0], 1)

    def test_compare(self):
        def same(b, threshold=-80):
            with contextlib.redirect_stdout(io.StringIO()):
                return mm.compare(render_text(), b, threshold)

        self.assertTrue(same(render_text()))
        self.assertTrue(same(render_text(gain=1.00001)))
        self.assertFalse(same(render_text(gain=1.01)))
        self.assertTrue(same(render_text(gain=1.01), threshold=-30))
        self.assertFalse(same(render_text(offset=math.nan)))
        with self.assertRaises(mm.Error):
            same(render_text(frames=32))


if __name__ == "__main__":
    unittest.main()
