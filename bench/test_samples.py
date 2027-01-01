"""Offline checks for the D3D11 benchmark protocol. No GPU required."""
import unittest

from samples import (COUNTS, MEASURED, PAIRS, WARMUP, counters, frames, paired,
                     parse, stats, summarize, summarize_pairs)


def fixture(timed):
    lines = ["adapter hardware 0000:0000 fixture"]
    if timed:
        lines.append("qpc 1000000")
    for key in frames(WARMUP + MEASURED if timed else 2):
        n, dynamic, step, mode = key
        # The three phases make median(prep + submit) differ from the sum
        # of medians, catching an easy way to under-report CPU time.
        ticks = ((1, 4), (4, 1), (1, 1))[step % 3] + (100, 2000000)
        row = key + (ticks if timed else ()) + counters(n, dynamic, step, mode)
        lines.append(("sample " if timed else "checked ") + " ".join(map(str, row)))
    return lines + ["batches ok"]


class Protocol(unittest.TestCase):
    def test_draws_and_cache(self):
        self.assertEqual(counters(64, 0, 0, 0), (64, 4096, 0))
        self.assertEqual(counters(64, 0, 0, 1), (1, 64, 7680))
        self.assertEqual(counters(64, 0, 1, 1), (1, 64, 0))
        self.assertEqual(counters(64, 1, 1, 2), (1, 64, 3072))
        lines = fixture(False)
        self.assertEqual(parse(lines, "hardware")["frames"], 60)
        for bad in (lines[:-2] + lines[-1:], lines[:2] + lines[1:],
                    lines[:2] + [lines[1]] + lines[3:], lines[:1] + [lines[1] + "1"] + lines[2:]):
            with self.assertRaises(ValueError):
                parse(bad, "hardware")

    def test_durations(self):
        run = parse(fixture(True), "hardware", timed=True)
        cases = summarize([run, run])
        self.assertEqual(len(cases), len(COUNTS) * 6)
        for case in cases:
            self.assertEqual(case["samples"], 2 * MEASURED)
            self.assertEqual(case["cpuUs"]["median"], 5)
            self.assertEqual(case["gpuUs"]["runMedians"], [50, 50])
        self.assertEqual(stats(range(1, 21))["p95"], 19)

    def test_invalid_timestamps(self):
        lines = fixture(True)
        for index, old, new in ((1, "1000000", "0"), (2, "2000000", "0"), (2, "100", "-1")):
            bad = lines.copy()
            bad[index] = bad[index].replace(old, new)
            with self.assertRaises(ValueError):
                parse(bad, "hardware", timed=True)
        with self.assertRaises(ValueError):
            parse(lines, "WARP", timed=True)

    def test_fill_order_and_warmup(self):
        lines = ([9, 9, 9] * WARMUP + [1000, 2000, 500] * PAIRS) * 3
        for case in summarize_pairs([paired(lines)]):
            self.assertEqual(case["directUs"]["median"], 1)
            self.assertEqual(case["callbackOverDirect"]["median"], 2)
            self.assertEqual(case["columnsOverCallback"]["median"], 0.25)
        with self.assertRaises(ValueError):
            paired(lines[:-1])


if __name__ == "__main__":
    unittest.main()
