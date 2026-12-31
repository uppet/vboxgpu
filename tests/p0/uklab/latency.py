"""Measure relative input to first visible change in a static Win7 game view.
Requires Windows pywin32, a focused window, a still camera and no other input.
Use the same idle spot in 0-2 for both runs. Never records screenshot data.
"""
import argparse
import json
import time

import win32com.client as win


def quant(values, p):
    return round(sorted(values)[int((len(values) - 1) * p)], 2) if values else None


def difference(a, b):
    return sum(abs(x - y) for x, y in zip(a, b)) / len(a)


def measure(session, count, roi):
    display = session.Console.Display
    mouse = session.Console.Mouse
    x, y, w, h = roi
    if not (0 <= x < x + w <= 480 and 0 <= y < y + h <= 270):
        raise ValueError("Bad sample rectangle in the 480x270 preview")
    clock = time.perf_counter
    costs, events, samples = [], [], []
    start = clock()
    due = start + 1.0
    reference = None
    last = None
    noise = []
    lines = range((y * 480 + x) * 4 + 1, ((y + h) * 480 + x) * 4 + 1, 480 * 8)
    while len(events) < count or clock() < due:
        now = clock()
        if now >= due and len(events) < count:
            if not events and (len(noise) < 5 or max(noise) >= 2):
                raise RuntimeError("Unstable sample area. Use a static patch of the scene.")
            delta = 30 if len(events) % 2 == 0 else -30
            reference = last
            mouse.PutMouseEvent(delta, 0, 0, 0, 0)
            events.append(dict(t=now - start, dx=delta, response_ms=None))
            due = now + .42 + (len(events) % 5) * .013
        before = clock()
        buf = display.TakeScreenShotToArray(0, 480, 270, 0x41524742)  # BGRA
        end = clock()
        costs.append((end - before) * 1000)
        view = memoryview(buf).cast("B")
        current = b"".join(bytes(view[i:i + w * 4:16]) for i in lines)
        if last and not events:
            noise.append(difference(last, current))
        last = current
        if reference:
            diff = difference(reference, last)
            delay = (end - start - events[-1]["t"]) * 1000
            if diff > 2 and delay < 400:
                samples.append(delay)
                events[-1]["response_ms"] = round(delay, 2)
                reference = None
        time.sleep(.003)
    return dict(events=events, detected=len(samples), roi=roi, noise_max=round(max(noise), 3),
                median_ms=quant(samples, .5), p95_ms=quant(samples, .95),
                sampling_cost_ms=quant(costs, .5), samples=len(costs))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vm", default="w7")
    parser.add_argument("--count", type=int, default=50)
    parser.add_argument("--roi", type=int, nargs=4, required=True, metavar=("X", "Y", "W", "H"))
    args = parser.parse_args()
    if args.count < 2 or args.count % 2:
        parser.error("Use an even count to return to the original angle")
    session = win.Dispatch("VirtualBox.Session")
    vm = win.Dispatch("VirtualBox.VirtualBox").FindMachine(args.vm)
    vm.LockMachine(session, 1)
    try:
        print(json.dumps(measure(session, args.count, args.roi), indent=2))
    finally:
        session.UnlockMachine()
