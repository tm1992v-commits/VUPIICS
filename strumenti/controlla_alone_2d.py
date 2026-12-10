#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
# R20D4 (07/12/2026): comparison of the halo of the lights that TINGE (a bulb light with modulate_vs_add >= 0.5 multiplies
# the table instead of adding light) between the two worlds: for every point, the mean increase per channel in the ring r..3r
# around the ball (photo CON the alone - photo WITHOUT it), in linear light, and the ratio 2D/3D. The 3D copies are the ones
# the export writes with the same tonemap and bloom of the bake (vpx/<point>_C1.png, R17J), so the two worlds are in the same
# space and no exposure guess is needed (the same rule of strumenti/controlla_pallina_2d.py).
# Usage: controlla_alone_2d.py --con <folder CON> --senza <folder WITHOUT> [--json <file>]
import argparse, json, os, sys
import numpy as np
from PIL import Image

def lin(img):
    a = np.asarray(img.convert("RGB")).astype(np.float64) / 255.0
    return np.where(a <= 0.04045, a / 12.92, ((a + 0.055) / 1.055) ** 2.4)

def anello(a, cx, cy, r0, r1, scala=1.0):
    h, w, _ = a.shape
    cx, cy, r0, r1 = cx * scala, cy * scala, r0 * scala, r1 * scala
    yy, xx = np.mgrid[0:h, 0:w]
    d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
    m = (d >= r0) & (d <= r1)
    if not m.any():
        return None, 0
    return a[m].mean(axis=0), int(m.sum())

def carica(cart, nome, tipo):
    if tipo == "2d":
        p = os.path.join(cart, "play2d", nome + "_C1.png")
        m = os.path.join(cart, "play2d", nome + "_pos.json")
        if not (os.path.exists(p) and os.path.exists(m)):
            return None
        meta = json.load(open(m))
        cx, cy, r = meta["centro_px"][0], meta["centro_px"][1], meta["raggio_px"]
        return lin(Image.open(p)), cx, cy, r
    p = os.path.join(cart, "vpx", nome + "_C1.png")
    m = os.path.join(cart, "vpx", nome + ".json")
    if not (os.path.exists(p) and os.path.exists(m)):
        return None
    meta = json.load(open(m))
    cx = meta["centro"][0] - meta["x0"]
    cy = meta["centro"][1] - meta["y0"]
    return lin(Image.open(p)), cx, cy, meta["raggio"]

def bruciati(cart, nome, cx, cy, r0, r1):
    """R20D5: fraction of the pixels of the ring (same ring of the measure) that are burnt (>= 250 on all three channels)."""
    p = os.path.join(cart, "vpx", nome + "_C1.png")
    if not os.path.exists(p):
        return 1.0
    a = np.asarray(Image.open(p).convert("RGB"))
    h, w, _ = a.shape
    yy, xx = np.mgrid[0:h, 0:w]
    m = (np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2) >= r0) & (np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2) <= r1)
    if not m.any():
        return 1.0
    return float(((a[:, :, 0] >= 250) & (a[:, :, 1] >= 250) & (a[:, :, 2] >= 250))[m].mean())

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--con", required=True, help="folder of the run WITH the alone")
    ap.add_argument("--senza", required=True, help="folder of the run WITHOUT the alone (same package and points)")
    ap.add_argument("--json", default="", help="where to write the numbers")
    a = ap.parse_args()
    nomi = sorted({f[:-7] for f in os.listdir(os.path.join(a.con, "play2d")) if f.endswith("_C1.png")})
    righe = []
    okb = 0
    for nome in nomi:
        c2 = carica(a.con, nome, "2d"); s2 = carica(a.senza, nome, "2d")
        c3 = carica(a.con, nome, "3d"); s3 = carica(a.senza, nome, "3d")
        if None in (c2, s2, c3, s3):
            print(f"{nome:22s} mancante")
            continue
        i2, _ = anello(c2[0], c2[1], c2[2], c2[3], 3 * c2[3])
        j2, _ = anello(s2[0], s2[1], s2[2], s2[3], 3 * s2[3])
        i3, _ = anello(c3[0], c3[1], c3[2], c3[3], 3 * c3[3])
        j3, _ = anello(s3[0], s3[1], s3[2], s3[3], 3 * s3[3])
        d3 = i3 - j3; d2 = i2 - j2
        rap = [d2[k] / d3[k] if d3[k] != 0 else 0.0 for k in range(3)]
        # R20D5: a point whose 3D ring is burnt by more than 5 % is NOT measurable (the tonemap clipped it): it is said and
        # not counted, because the ratio there measures the clip and not the halo.
        br = bruciati(a.con, nome, c3[1], c3[2], c3[3], 3 * c3[3])
        misurabile = br <= 0.05
        buono = misurabile and all(0.75 <= r <= 1.33 for r in rap)
        okb += 1 if buono else 0
        righe.append({"nome": nome, "aumento_3d": [float(x) for x in d3], "aumento_2d": [float(x) for x in d2],
                      "rapporto_2d_3d": [float(x) for x in rap], "bruciato": br, "misurabile": misurabile, "ok": buono})
        print(f"{nome:22s} 3D {d3[0]:7.4f} {d3[1]:7.4f} {d3[2]:7.4f} | 2D {d2[0]:7.4f} {d2[1]:7.4f} {d2[2]:7.4f} | "
              f"rapporto {rap[0]:5.2f} {rap[1]:5.2f} {rap[2]:5.2f} | bruciato {100.0 * br:5.1f}% "
              f"{'' if misurabile else 'NON MISURABILE '}{'OK' if buono else ''}")
    mis = [x for x in righe if x["misurabile"]]
    print(f"punti misurabili (bruciato <= 5%): {len(mis)} / {len(righe)}")
    print(f"punti dentro 0,75..1,33 su tutti e 3 i canali: {okb} / {len(mis)} misurabili")
    if a.json:
        json.dump(righe, open(a.json, "w"), indent=1)

if __name__ == "__main__":
    main()
