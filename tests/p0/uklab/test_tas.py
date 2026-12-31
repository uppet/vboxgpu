"""Regression checks for the local demo route and guest-side timing reader."""
from pathlib import Path
import tempfile
import unittest
import math

from fps import summarize, audit


class TasTests(unittest.TestCase):
    def test_routes(self):
        rows = Path(__file__).with_name("routes.txt").read_text().splitlines()
        self.assertEqual([s.split()[0] for s in rows], "0-1 0-2 0-3 0-4 0-5 1-1".split())
        for row in rows:
            if row.startswith("0-3 "):
                self.assertLess(row.index(",qb "), row.index(",e "))
            anchor = carrying = False
            for token in row.split()[1:]:
                point = token.split(",")
                self.assertTrue(2 <= len(point) <= 5, token)
                flags = point[2] if len(point) >= 3 else ""
                self.assertFalse(set(flags) - set("acefghijkmnopqrsudwbv"), token)
                if "r" in flags:
                    anchor = True
                if "v" in flags:
                    self.assertTrue(anchor and len(point) == 5)
                if "i" in flags or "o" in flags:
                    self.assertEqual("o" in flags, carrying)
                    carrying = not carrying
                self.assertTrue(all(math.isfinite(float(n)) for n in point[:2]+point[3:]))
                if len(point) > 3:
                    self.assertGreater(float(point[3]), 0)
            self.assertFalse(carrying)

    def test_no_false_credits(self):
        route = ["0-1", "0-2", "0-3", "0-4", "0-5", "1-1"]
        rows = ["1 0 > tas 47"]
        samples = []
        for n, stage in enumerate(route, 1):
            rows.append(f"2 1 loaded Level {stage} seed=47 diff=2 qpc={n*10}")
            rows.append(f"3 2 rank Level {stage} diff=2 1280x720 qpc={n*10+5}")
            samples.append(dict(level="Level "+stage, qpc=n*10+1, fps=48))
        self.assertFalse(audit("\n".join(rows), samples)["uninterrupted"])
        rows.append("9 9 loaded Credits seed=47 diff=2 qpc=90")
        self.assertTrue(audit("\n".join(rows), samples)["all_sampled_seconds_in_range"])
        samples[2]["fps"] = 29
        self.assertFalse(audit("\n".join(rows), samples)["all_sampled_seconds_in_range"])
        for cmd in ("human input", "> warp 0 0 0", "> scene 1-1", "> tas 47 here", "> route 0,0"):
            trial = rows[:3] + ["4 3 "+cmd] + rows[3:]
            self.assertFalse(audit("\n".join(trial), samples)["uninterrupted"])

    def test_guest_clock(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root/"lab").mkdir()
            lines = ["1 0 ready 2019 hz=100 qpc=0", "2 1 loaded Level 0-5 seed=47 qpc=10",
                     "3 2 tas 0 qpc=100", "4 4 human input seed=47 qpc=300",
                     "5 6 wait Level 0-5 qpc=455", "6 9 loaded Credits seed=47 qpc=850"]
            (root/"lab/events.log").write_text("\n".join(lines))
            (root/"icd.log").write_text("\n".join("[Blit] us=1 cost=50 qpc=%d" % t
                                       for t in (99,100,199,300,330,401,455,600)))
            data = summarize(root)
            self.assertEqual([s["fps"] for s in data["samples"]], [2,0,2])
            self.assertEqual([s["frames"] for s in data["spans"]], [2,3])
            self.assertEqual(data["samples"][2]["mode"], "manual")
            self.assertEqual(data["spans"][0]["worst_gap_ms"], 990)
            manual = data["spans"][1]
            self.assertEqual(manual["worst_gap_ms"], 710)
            self.assertEqual(manual["p99_ms"], 710)
            self.assertEqual(manual["gap_end_qpc"], 401)
            self.assertEqual(manual["next_blit_us"], 50)
            self.assertEqual(manual["over_50_ms"], 2)
            (root/"icd.log").write_text("[Blit] us=123 cost=45")
            with self.assertRaises(ValueError):
                summarize(root)


if __name__ == "__main__":
    unittest.main()
