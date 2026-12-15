#!/usr/bin/env python3
"""Compare two R5 screenshot captures (TGA/PNG) for pixel-level parity.

See docs/r5/phase0-image-comparison.md for the capture procedure and the
tolerance ruling this script implements.

Usage:
    r5_compare_frames.py <imageA> <imageB> [--tolerance N] [--diff-out PATH]
    r5_compare_frames.py --self-check
"""
import argparse
import sys

import numpy as np
from PIL import Image


def load_rgb(path):
    return np.asarray(Image.open(path).convert("RGB"), dtype=np.int16)


def compare(a, b, tolerance):
    if a.shape != b.shape:
        raise ValueError(f"dimension mismatch: {a.shape} vs {b.shape}")
    diff = np.abs(a - b)  # HxWx3, per-channel absolute error
    per_pixel_max = diff.max(axis=2)  # HxW, worst channel per pixel
    exceeding = int((per_pixel_max > tolerance).sum())
    total = per_pixel_max.size
    return {
        "max_abs": int(diff.max()),
        "mean_abs": float(diff.mean()),
        "rmse": float(np.sqrt((diff.astype(np.float64) ** 2).mean())),
        "exceeding": exceeding,
        "exceeding_pct": 100.0 * exceeding / total,
        "per_pixel_max": per_pixel_max,
    }


def write_diff(per_pixel_max, path):
    scale = 255.0 / max(1, per_pixel_max.max())
    amplified = np.clip(per_pixel_max * scale, 0, 255).astype(np.uint8)
    Image.fromarray(amplified, mode="L").save(path)


def self_check():
    base = np.random.default_rng(0).integers(0, 256, (8, 8, 3)).astype(np.int16)

    r = compare(base, base.copy(), tolerance=1)
    assert r["exceeding"] == 0 and r["max_abs"] == 0, "identity comparison must pass"

    changed = base.copy()
    changed[0, 0, 0] = base[0, 0, 0] - 1 if base[0, 0, 0] == 255 else base[0, 0, 0] + 1
    r = compare(base, changed, tolerance=0)
    assert r["exceeding"] == 1 and r["max_abs"] == 1, "single-pixel, one-level change must fail at tolerance 0"
    print("PASS")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("image_a", nargs="?")
    p.add_argument("image_b", nargs="?")
    p.add_argument("--tolerance", type=int, default=1)
    p.add_argument("--diff-out")
    p.add_argument("--self-check", action="store_true")
    args = p.parse_args()

    if args.self_check:
        self_check()
        return 0

    if not args.image_a or not args.image_b:
        p.error("image_a and image_b are required unless --self-check is given")

    a, b = load_rgb(args.image_a), load_rgb(args.image_b)
    r = compare(a, b, args.tolerance)
    print(f"max abs per-channel error: {r['max_abs']}")
    print(f"mean absolute error:       {r['mean_abs']:.4f}")
    print(f"RMSE:                      {r['rmse']:.4f}")
    print(f"pixels over tolerance:     {r['exceeding']} ({r['exceeding_pct']:.4f}%)")

    if args.diff_out:
        write_diff(r["per_pixel_max"], args.diff_out)

    return 0 if r["exceeding"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
