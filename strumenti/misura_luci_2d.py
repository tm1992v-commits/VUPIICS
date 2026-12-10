#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
"""misura_luci_2d.py - R17M (07/12/2026)

How much light each world ADDS inside the disc of the ball when the lights go from all out
to all on: the number the director asked for (L = with lights on - with lights out), for the
four photos of every point (C1 ball with the see-through parts, C0 no ball with the parts,
O1 ball with the parts hidden, O0 no ball and no parts).

    L(C1)  light that lands ON THE BALL (this is the number of the defect: in the 2D game the
           ball is drawn after the additive light sprites, so it has to come out ~0 there)
    L(O1)  light that lands on the ball with nothing in front of it (ball shading + bloom of
           the 3D game, no see-through part at all)
    L(C0)  light that lands on the table where the ball is (it is what the 2D game CAN show)
    L(C1) - L(O1)  what the parts drawn in front of the ball add over it

The two runs are two invocations of controlla_pallina_2d.py on the same points and the same
package, one with the lights out and one with --luci accese. Nothing is measured twice: the
photos of the two runs are compared pixel by pixel (same geometry, same ball position).
No table or part name anywhere (D-029).

Usage:
    misura_luci_2d.py --spente <out1> --accese <out2> [--csv file.txt]
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np
from PIL import Image


def load_srgb(p: Path) -> np.ndarray:
    """8 bit sRGB photo as float64, 3 channels (alpha dropped)."""
    return np.asarray(Image.open(p).convert("RGB"), dtype=np.float64)


def disk_mask(shape, cx: float, cy: float, radius: float) -> np.ndarray:
    """Inner 70 % of the disc, as in controlla_pallina_2d.py (same mask, same numbers)."""
    h, w = shape[:2]
    yy, xx = np.mgrid[0:h, 0:w]
    r = radius * 0.7
    return ((xx + 0.5 - cx) ** 2 + (yy + 0.5 - cy) ** 2) <= r * r


def light_added(on: np.ndarray, off: np.ndarray, mask: np.ndarray) -> tuple[float, float, float]:
    """Mean signed (dR, dB, dG) inside the mask, sRGB 0..255 units."""
    d = on[mask] - off[mask]
    return float(d[:, 0].mean()), float(d[:, 1].mean()), float(d[:, 2].mean())


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--spente", required=True, type=Path)
    ap.add_argument("--accese", required=True, type=Path)
    ap.add_argument("--csv", default=None, type=Path)
    args = ap.parse_args()
    sp, ac = args.spente.resolve(), args.accese.resolve()

    punti = json.loads((ac / "punti.json").read_text(encoding="utf-8"))["punti"]
    righe = []
    for p in punti:
        nome = p["nome"]
        meta_off = json.loads((sp / "vpx" / f"{nome}.json").read_text(encoding="utf-8"))
        meta_on = json.loads((ac / "vpx" / f"{nome}.json").read_text(encoding="utf-8"))
        if (meta_off["centro"], meta_off["raggio"], meta_off["x0"], meta_off["y0"]) != (
                meta_on["centro"], meta_on["raggio"], meta_on["x0"], meta_on["y0"]):
            print(f"{nome}: la geometria della foto VPX cambia fra i due giri, salto")
            continue
        vcx = meta_on["centro"][0] - meta_on["x0"]
        vcy = meta_on["centro"][1] - meta_on["y0"]
        vr = meta_on["raggio"]

        pos_off = json.loads((sp / "play2d" / f"{nome}_pos.json").read_text(encoding="utf-8"))
        pos_on = json.loads((ac / "play2d" / f"{nome}_pos.json").read_text(encoding="utf-8"))
        p2cx, p2cy, p2r = pos_on["centro_px"][0], pos_on["centro_px"][1], pos_on["raggio_px"]
        if (pos_off["centro_px"], pos_off["raggio_px"]) != (pos_on["centro_px"], pos_on["raggio_px"]):
            print(f"{nome}: la geometria della foto 2D cambia fra i due giri, salto")
            continue

        riga = {"nome": nome, "cat": p.get("cat", ""), "x": p["x"], "y": p["y"], "z": p["z"]}
        for var in ("C1", "C0", "O1", "O0"):
            a_off = load_srgb(sp / "vpx" / f"{nome}_{var}.png")
            a_on = load_srgb(ac / "vpx" / f"{nome}_{var}.png")
            m = disk_mask(a_on.shape, vcx, vcy, vr)
            riga[f"vpx_{var}"] = light_added(a_on, a_off, m)
            b_off = load_srgb(sp / "play2d" / f"{nome}_{var}.png")
            b_on = load_srgb(ac / "play2d" / f"{nome}_{var}.png")
            m2 = disk_mask(b_on.shape, p2cx, p2cy, p2r)
            riga[f"p2_{var}"] = light_added(b_on, b_off, m2)
        righe.append(riga)

    def media(t):
        return sum(t) / 3.0

    print(f"{'punto':22s} {'VPX C1':>8s} {'2D C1':>8s} {'VPX O1':>8s} {'2D O1':>8s} {'VPX C0':>8s} {'2D C0':>8s} "
          f"{'VPX O0':>8s} {'2D O0':>8s}  (media RGB, sRGB 0..255, disco 70%)")
    for r in righe:
        print(f"{r['nome']:22s} {media(r['vpx_C1']):8.1f} {media(r['p2_C1']):8.1f} {media(r['vpx_O1']):8.1f} "
              f"{media(r['p2_O1']):8.1f} {media(r['vpx_C0']):8.1f} {media(r['p2_C0']):8.1f} "
              f"{media(r['vpx_O0']):8.1f} {media(r['p2_O0']):8.1f}")
    print()
    print("canali (R,G,B) dentro il disco della pallina, luci accese meno luci spente:")
    for r in righe:
        v = ", ".join(f"{c:6.1f}" for c in r["vpx_C1"])
        d = ", ".join(f"{c:6.1f}" for c in r["p2_C1"])
        print(f"  {r['nome']:22s} VPX C1 [{v}]   2D C1 [{d}]")

    if args.csv:
        args.csv.write_text(json.dumps(righe, indent=1), encoding="utf-8")
        print(f"\nscritto {args.csv}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
