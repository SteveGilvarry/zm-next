#!/usr/bin/env python3
"""Tests for lpr_eval.py. Run: python3 tools/test_lpr_eval.py"""
import csv, io, json, os, sys, tempfile, unittest
from contextlib import redirect_stdout

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lpr_eval


def truth(clip, start, end, plate=""):
    return {"clip": clip, "start_s": start, "end_s": end, "plate": plate}


def seen(clip, start, end, plate="", result="confident"):
    p = {"stream_id": clip, "first_pts_usec": int(start * 1e6), "pts_usec": int(end * 1e6), "result": result}
    if plate:
        p["plate"] = plate
    return p


class Compare(unittest.TestCase):
    def check(self, rows, passes, **want):
        got = lpr_eval.compare(rows, passes)
        for key, value in want.items():
            self.assertEqual(got[key], value, key)

    def test_right_plate(self):
        self.check([truth("1", 10, 12, "abc 123")], [seen(1, 10.2, 12, "ABC123")],
                   confident=1, confident_right=1, confident_wrong=0, missed=0, extra=0)

    def test_wrong_plate(self):
        self.check([truth("1", 10, 12, "ABC123")], [seen(1, 10, 12, "ABC128")],
                   confident=1, confident_right=0, confident_wrong=1, missed=0, extra=0)

    def test_missed_car(self):
        self.check([truth("1", 10, 12, "ABC123"), truth("1", 30, 32)], [seen(1, 10, 12, "ABC123")],
                   confident_right=1, missed=1, extra=0)

    def test_extra_record(self):
        self.check([truth("1", 10, 12, "ABC123")], [seen(1, 10, 12, "ABC123"), seen(1, 11, 12, result="unreadable")],
                   confident_right=1, extra=1)

    def test_cars_together_match_by_plate(self):
        self.check([truth("1", 10, 14, "AAA111"), truth("1", 11, 14, "BBB222")],
                   [seen(1, 11, 14, "AAA111"), seen(1, 10, 14, "BBB222")], confident_right=2, confident_wrong=0)

    def test_doubtful_is_counted_apart(self):
        self.check([truth("1", 10, 12, "ABC123"), truth("1", 20, 22, "XYZ987")],
                   [seen(1, 10, 12, "ABC123", "doubtful"), seen(1, 20, 22, "XYZ981", "doubtful")],
                   confident=0, doubtful=2, doubtful_right=1)

    def test_plate_nobody_can_read_proves_nothing(self):
        self.check([truth("1", 10, 12)], [seen(1, 10, 12, "ABC123")],
                   confident=1, confident_right=0, confident_wrong=0, confident_unchecked=1)

    def test_confident_record_of_nothing_is_wrong(self):
        self.check([], [seen(1, 10, 12, "ABC123")], confident_wrong=1, extra=1)

    def test_other_clip_or_time_does_not_match(self):
        self.check([truth("1", 10, 12, "ABC123")], [seen(2, 10, 12, "ABC123"), seen(1, 50, 52, "ABC123")],
                   confident_right=0, missed=1, extra=2)


class CommandLine(unittest.TestCase):
    def run_it(self, passes, *more):
        with tempfile.TemporaryDirectory() as d:
            t, p = os.path.join(d, "t.csv"), os.path.join(d, "p.jsonl")
            with open(t, "w", newline="") as f:
                w = csv.DictWriter(f, ["clip", "start_s", "end_s", "plate"])
                w.writeheader()
                w.writerows([truth("0623", 10, 12, "ABC123"), truth("2", 10, 12, "DEF456")])
            with open(p, "w") as f:
                f.writelines(json.dumps(x) + "\n" for x in passes)
            out = io.StringIO()
            with redirect_stdout(out):
                code = lpr_eval.main(["--truth", t, "--passes", p, *more])
            return code, out.getvalue()

    def test_targets(self):
        both = [seen(623, 10, 12, "ABC123"), seen(2, 10, 12, "DEF456")]
        self.assertEqual(self.run_it(both, "--min-confident", "2", "--min-read", "2")[0], 0)
        self.assertEqual(self.run_it(both, "--min-confident", "3", "--min-read", "2")[0], 1)
        self.assertEqual(self.run_it(both, "--min-confident", "1", "--min-read", "1", "--clips", "0623")[0], 0)
        self.assertEqual(self.run_it(both, "--min-confident", "2", "--min-read", "1", "--clips", "0623")[0], 1)
        wrong = [seen(623, 10, 12, "ABC128"), seen(2, 10, 12, "DEF456")]
        self.assertEqual(self.run_it(wrong, "--min-confident", "1", "--min-read", "1")[0], 1)

    def test_plates_are_printed_only_on_request(self):
        wrong = [seen(623, 10, 12, "ABC128")]
        self.assertNotIn("ABC128", self.run_it(wrong)[1])
        self.assertIn("ABC128", self.run_it(wrong, "--show")[1])


if __name__ == "__main__":
    unittest.main()
