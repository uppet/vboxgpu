"""Compare the same static ULTRAKILL view at the Windows desktop output.

Requires pywin32, a visible foreground VirtualBox machine and a stationary
game camera. The ROI is a rectangle in physical host screen pixels. Observe
the game only; no screenshots are stored. See the P0 README before running.
"""
import argparse
import ctypes
import json
from pathlib import Path
import sys
import time

import win32con
import win32gui as gui
import win32ui
import win32com.client as win

from latency import difference, quant

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from games import overlay_target, require


def measure(window, mouse, count, rect, overlay):
    x, y, w, h = rect
    require(0 < w <= 4096 and 0 < h <= 2160, "Invalid sample dimensions")
    left, top, right, bottom = gui.GetWindowRect(window)
    require(left <= x < x+w <= right and top <= y < y+h <= bottom, "ROI outside the VM")

    def check():
        require(gui.GetForegroundWindow() == window, "Focus the VM before measuring")
        for point in [(x, y), (x+w-1, y+h-1), (x+w//2, y+h//2)]:
            hit = gui.WindowFromPoint(point)
            require(hit and gui.GetAncestor(hit, 2) == window, "Unexpected mouse target")
        over = gui.FindWindow("VBoxGpuHostOverlay", None)
        active = bool(over and gui.IsWindowVisible(over) and gui.GetWindow(over, 4) == window)
        require(active == overlay, "Unexpected presentation mode")
        if active:
            l, t, r, b = gui.GetWindowRect(over)
            require(l <= x < x+w <= r and t <= y < y+h <= b, "ROI outside the overlay")

    check()
    hdc = gui.GetDC(0)
    src = win32ui.CreateDCFromHandle(hdc)
    dst = src.CreateCompatibleDC()
    bitmap = win32ui.CreateBitmap()
    bitmap.CreateCompatibleBitmap(src, w, h)
    original = dst.SelectObject(bitmap)

    def read():
        # Include layered windows. Sample the green channel of every 121st pixel.
        dst.BitBlt((0, 0), (w, h), src, (x, y), win32con.SRCCOPY | 0x40000000)
        return bitmap.GetBitmapBits(True)[1::484]

    try:
        noise = []
        clock = time.perf_counter
        ref = read()
        for _ in range(30):
            time.sleep(.014)
            noise.append(difference(read(), ref))
        require(max(noise) < 2, "Unstable ROI")
        delays = []
        for i in range(count):
            check()
            ref = read()
            start = clock()
            mouse.PutMouseEvent(30 if i % 2 == 0 else -30, 0, 0, 0, 0)
            while clock() - start < .4:
                current = read()
                stamp = clock()
                if difference(current, ref) > 2:
                    delays.append((stamp - start) * 1000)
                    break
                time.sleep(.001)
            time.sleep(max(0, start + .42 + (i % 5) * .013 - clock()))
        return dict(roi=rect, overlay=overlay, attempts=count, detected=len(delays),
                    median_ms=quant(delays, .5), p95_ms=quant(delays, .95),
                    max_noise=max(noise), ms=[round(x, 2) for x in delays])
    finally:
        dst.SelectObject(original)
        dst.DeleteDC()
        gui.DeleteObject(bitmap.GetHandle())
        gui.ReleaseDC(0, hdc)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vm", default="w7")
    parser.add_argument("--count", type=int, default=50)
    parser.add_argument("--rect", nargs=4, type=int, required=True)
    parser.add_argument("--overlay", action="store_true")
    parser.add_argument("--delay", type=float, default=5, help="Time to focus the VM")
    args = parser.parse_args()
    if args.count < 2 or args.count % 2:
        parser.error("Use a positive even count")
    ctypes.windll.user32.SetThreadDpiAwarenessContext(ctypes.c_void_p(-4))
    handle = overlay_target(args.vm)
    require(handle, "No unique VM window")
    time.sleep(args.delay)
    session = win.Dispatch("VirtualBox.Session")
    vm = win.Dispatch("VirtualBox.VirtualBox").FindMachine(args.vm)
    vm.LockMachine(session, 1)
    try:
        print(json.dumps(measure(int(handle), session.Console.Mouse, args.count,
                                 args.rect, args.overlay), indent=2))
    finally:
        session.UnlockMachine()
