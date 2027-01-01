"""Pixel-level diff between native DXVK and bridge rendering."""
import numpy as np
from PIL import Image
from pathlib import Path

import argparse


def analyze(native, bridge, out):
    out.mkdir(parents=True, exist_ok=True)

    with Image.open(native) as first, Image.open(bridge) as second:
        if first.size != second.size:
            raise ValueError(f"Frame sizes differ: {first.size} vs {second.size}")
        nat, brg = np.asarray(first.convert("RGB")), np.asarray(second.convert("RGB"))
    h, w = nat.shape[:2]

    # Absolute diff
    diff = np.abs(nat.astype(int) - brg.astype(int)).astype(np.uint8)
    diff_gray = diff.max(axis=2)  # max channel diff per pixel

    # Stats
    total_pixels = h * w
    thresh = 20  # pixels with diff > 20 are "changed"
    changed_mask = diff_gray > thresh
    changed_count = changed_mask.sum()
    print(f"Resolution: {w}x{h}")
    print(f"Changed pixels (diff>{thresh}): {changed_count} / {total_pixels} ({100*changed_count/total_pixels:.1f}%)")
    print(f"Mean diff: {diff_gray.mean():.1f}, Max diff: {diff_gray.max()}")

    # Regional analysis: split into 4x4 grid
    print("\nRegional difference (4x4 grid, % changed pixels):")
    for row in np.array_split(changed_mask, min(4, h)):
        print("  Row", " ".join(f"{region.mean()*100:5.1f}%"
                                for region in np.array_split(row, min(4, w), axis=1)))

    # Save diff images
    # Amplified diff (x4 for visibility)
    diff_amp = np.clip(diff.astype(np.uint16) * 4, 0, 255).astype(np.uint8)
    Image.fromarray(diff_amp).save(str(out / "diff_amplified.png"))

    # Corruption mask overlay
    overlay = brg.copy()
    overlay[changed_mask] = [255, 0, 0]  # red for changed
    Image.fromarray(overlay).save(str(out / "difference_overlay.png"))

    print(f"\nSaved to {out}")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native", type=Path)
    parser.add_argument("bridge", type=Path)
    parser.add_argument("--out", type=Path, default=Path("automation_out/diff_analysis"))
    analyze(**vars(parser.parse_args()))
