"""Align guest GDI completions and TAS events on Win7 QueryPerformanceCounter."""
from bisect import bisect_left
from pathlib import Path
import json
import re
import sys


def audit(log, samples):
    """Classify the last tour. No claims about unobserved pixels or physical HID."""
    stages = ["0-1", "0-2", "0-3", "0-4", "0-5", "1-1"]
    loaded, ranks, changes = [], [], []
    seed = start = finish = None
    for line in log.splitlines():
        parts = line.split(" ", 2)
        if len(parts) != 3:
            continue
        msg = parts[-1]
        if re.fullmatch(r"> tas( \d+)?", msg):
            seed = int(msg.split()[-1]) if msg != "> tas" else 47
            start = finish = None
            loaded, ranks, changes = [], [], []
            continue
        if seed is None or finish:
            continue
        stamp = re.search(r"\bqpc=(\d+)", msg)
        if msg.startswith("loaded Level "):
            stage = msg.split()[2]
            if not loaded or loaded[-1] != stage:
                loaded.append(stage)
            if not start and stamp:
                start = int(stamp[1])
            if f"seed={seed} diff=2 " not in msg:
                changes.append(line)
        elif msg.startswith("rank Level "):
            ranks.append(msg.split()[2])
            if "diff=2 1280x720 " not in msg:
                changes.append(line)
        elif msg.startswith("loaded Credits ") and stamp:
            finish = int(stamp[1])
        elif msg.startswith("> ") and msg.split()[1] not in ("status", "probe", "pace", "shot", "ui", "actors"):
            changes.append(line)
        elif msg.startswith(("human input", "F8 manual", "ERROR ", "end stop", "blocked ", "no route")):
            changes.append(line)
    rates = [s for s in samples if start and start <= s["qpc"] and (not finish or s["qpc"] < finish)]
    complete = bool(start and finish and loaded == ranks == stages and not changes)
    low = sum(s["fps"] < 30 for s in rates)
    high = sum(s["fps"] > 60 for s in rates)
    return dict(seed=seed, start=start, credits=finish, scenes=loaded, ranks=ranks,
                interventions=changes, uninterrupted=complete, seconds=len(rates),
                below_30=low, above_60=high,
                all_sampled_seconds_in_range=bool(complete and not low and not high
                    and {s["level"] for s in rates} == {"Level "+x for x in stages}))


def summarize(folder):
    folder = Path(folder)
    log = (folder / "lab/events.log").read_text(encoding="utf-8")
    pairs = re.findall(rb"\[Blit\] us=\d+ cost=(\d+) qpc=(\d+)",
                       (folder / "icd.log").read_bytes())
    ticks = [int(t) for _, t in pairs]
    freq = re.search(r"ready .*? hz=(\d+)", log)
    if not freq or not ticks:
        raise ValueError("Missing QPC telemetry")
    hz = int(freq[1])
    if hz <= 0 or any(b < a for a, b in zip(ticks, ticks[1:])):
        raise ValueError("Invalid guest clock")
    samples, spans = [], []
    stage, start, mode = None, None, None

    def close(end):
        if start is None or end <= start:
            return
        count = (end - start) // hz
        left, right = bisect_left(ticks, start), bisect_left(ticks, end)
        span = dict(level=stage, mode=mode, start=start, end=end,
                    seconds=round((end-start)/hz, 3), frames=right-left)
        # Adjacent successful draws only, never across wait, load or takeover.
        if right-left >= 2:
            gaps = sorted((ticks[j]-ticks[j-1], j) for j in range(left+1, right))
            delta, j = gaps[-1]
            span.update(p99_ms=round(gaps[(99*len(gaps)-1)//100][0]*1000/hz, 3),
                        over_50_ms=sum(d*20 > hz for d, _ in gaps),
                        worst_gap_ms=round(delta*1000/hz, 3), gap_end_qpc=ticks[j],
                        next_blit_us=int(pairs[j][0]))
        spans.append(span)
        for i in range(count):
            lo = start + i * hz
            a, b = bisect_left(ticks, lo), bisect_left(ticks, lo + hz)
            samples.append(dict(level=stage, mode=mode, qpc=lo, fps=b-a))

    for line in log.splitlines():
        match = re.fullmatch(r"\d+ [\d.]+ (.*) qpc=(\d+)", line)
        if not match:
            continue
        msg, t = match[1], int(match[2])
        if msg.startswith("loaded "):
            close(t)
            start = None
            stage = msg.split(" seed=")[0][7:]
        elif msg.startswith(("rank ", "wait ", "stopped ", "blocked ", "route end ", "ERROR ", "end ")):
            close(t)
            start = None
        elif msg.startswith(("tas ", "human input", "pilot ")):
            m = "manual" if msg.startswith("human") else "tas"
            if start is None or m != mode:
                close(t)
                start, mode = t, m
    if start is not None:
        close(ticks[-1])
    verdict = audit(log, samples)
    print("Last tour", verdict["ranks"], "uninterrupted", verdict["uninterrupted"],
          "sampled seconds in range", verdict["all_sampled_seconds_in_range"])
    report = dict(last_tour=verdict, clock_hz=hz, rule="Complete seconds within observed gameplay spans, anchored at first active sample. See spans for tails.",
                  spans=spans, samples=samples)
    (folder / "tas-fps.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    for level, owner in sorted({(s["level"], s["mode"]) for s in samples}):
        fps = [s["fps"] for s in samples if (s["level"], s["mode"]) == (level, owner)]
        print(level, owner, len(fps), "s, min/avg/max", min(fps), round(sum(fps)/len(fps), 2),
              max(fps), "below 30", sum(n < 30 for n in fps))
    return report


if __name__ == "__main__":
    summarize(sys.argv[1])
