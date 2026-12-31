"""Check 720p Demo 1.05 PUNCH and 0-2 health glyphs on a fixed English HUD.
Run from WSL with Pillow. Use screenshots too when reviewing visual changes.
"""
import argparse
from pathlib import Path

from PIL import Image


def coverage(img, x, y, w, h):
    pixels = img.crop((x, y, x + w, y + h)).convert("RGB")
    return sum(r > 190 and g > 144 for r, g, _ in pixels.getdata())


def check(path, tutorial):
    with Image.open(path) as img:
        if img.size != (1280, 720):
            print(path, "unexpected dimensions", img.size)
            return False
        counts = [coverage(img, x, 600, 17, 40) for x in (92, 109, 126)]
        if tutorial:
            counts = counts[:2] + [coverage(img, x, 570, width, 30)
                                  for x, width in ((500, 84), (585, 50), (640, 40), (685, 90))]
            expected = [92, 192, 297, 52, 98, 243]
        else:
            expected = [120, 260, 232]
        ok = all(0.9 * e <= n <= 1.1 * e for n, e in zip(counts, expected))
        print(path.name, counts, "PASS" if ok else "REVIEW")
        return ok


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path, help="out/lab")
    p.add_argument("--only", choices=["font", "cycle"])
    args = p.parse_args()
    tests = []
    if args.only != "cycle":
        tests.append(check(args.folder / "punch.png", True))
    if args.only != "font":
        tests.extend(check(args.folder / f"hp{i}.png", False) for i in range(5))
    raise SystemExit(0 if all(tests) else 1)
