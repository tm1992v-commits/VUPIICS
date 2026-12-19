#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
"""stato_inquadratura.py - R21J (08/12/2026), owner's decision: il tavolo deve riempire lo schermo

Writes the framing (zoom, move) that makes the DECLARED rectangle of a table fill the screen, computed from the camera
that the bake really uses.

Why from the bake: `Measure()` (Export2D.cpp) computes the rectangle with its own «whole table, no stretch» window
autofit, but the player draws the view decided in core/player.cpp:1030: the window autofit only when the table's
CabinetAutofitMode is not 0, otherwise the table's own view setup (the POV of the table, overridden by the
[TableOverride] view keys). On Pokemon that camera is 1.43 times wider than the one Measure() describes, so its zoom
left the table at 70 % of the width. Here the camera is not described: it is READ from fondo.json (the view and proj of a
finished PASSO=fondo bake, which already hold every setting of that run, band and CabinetAutofitMode included).

Math (row vector convention, as VPX): the frame RenderView applies in clip space is p -> p * zoom + 2 * move
(RenderView.cpp EnsureLayout). The four corners of the declared rectangle are projected with the matrices of the bake,
which already hold the CURRENT frame; the extra frame (z2, m2) that brings them to the screen is composed with it:
   zoom_tot = zoom * z2,  move_tot = move * z2 + m2
The rectangle then fills the width (or the height when it is the longer side) and its bottom edge sits on the bottom.

Usage:
  stato_inquadratura.py --lavoro <cartella della cottura> --profilo <ini di partenza> --uscita <ini da usare>
  (with --stampa prints the numbers only, writing nothing)
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np


def leggi_profilo(path: Path) -> list[str]:
    return path.read_text(encoding="utf-8", errors="replace").split("\n")


def scrivi_valore(lines: list[str], sezione: str, chiave: str, valore: str) -> list[str]:
    """Sets 'chiave = valore' in [sezione], replacing the existing line (or adding the section/line at the end)."""
    out = list(lines)
    ini = None
    for i, l in enumerate(out):
        if l.strip().startswith("[") and l.strip().endswith("]"):
            ini = l.strip()[1:-1].strip()
        elif ini == sezione and l.split("=")[0].strip() == chiave:
            out[i] = f"{chiave} = {valore}"
            return out
    if ini != sezione:  # section missing: append it
        out += ["", f"[{sezione}]", f"{chiave} = {valore}"]
    else:
        out.append(f"{chiave} = {valore}")
    return out


def fascia_del_profilo(path: Path) -> float:
    """PlayfieldTopBand of [Player] in the profile (0 when empty), clamped as RenderView::GetPlayfieldTopBand (0..0.6)."""
    sez = None
    for l in leggi_profilo(path):
        t = l.strip()
        if t.startswith("[") and t.endswith("]"):
            sez = t[1:-1].strip()
        elif sez == "Player" and "=" in t and t.split("=")[0].strip() == "PlayfieldTopBand":
            v = t.split("=", 1)[1].strip()
            try:
                return min(max(float(v), 0.0), 0.6) if v else 0.0
            except ValueError:
                return 0.0
    return 0.0


def cornici_dichiarate(info: dict, fascia: float = 0.0) -> tuple[float, float, float, float] | None:
    """Declared rectangle in clip space (x0, x1, y0, y1) after the frame the bake already applied.

    18/12/2026 (7" portrait screen with a top band): with a top band the projection of the bake is P * frame * squeeze
    (RenderView.cpp 396-404, squeeze: y' = y * (1 - band) - band). The framing (zoom, move) acts BEFORE the squeeze,
    so the corners are brought back to the area under the band (y = (y' + band) / (1 - band)): there the area is the
    whole -1..1 square and the math below is the same as without band. Before, the band was ignored and the table filled
    the whole screen height, its top hidden under the band."""
    if "tavolo" not in info or len(info["tavolo"]) != 2:
        return None
    w, h = float(info["tavolo"][0]), float(info["tavolo"][1])
    if w <= 0.0 or h <= 0.0:
        return None
    V = np.array(info["view"], dtype=np.float64).reshape(4, 4)
    P = np.array(info["proj"], dtype=np.float64).reshape(4, 4)
    vp = V @ P
    xs, ys = [], []
    for x in (0.0, w):
        for y in (0.0, h):
            q = np.array([x, y, 0.0, 1.0]) @ vp
            xs.append(q[0] / q[3])
            ys.append((q[1] / q[3] + fascia) / (1.0 - fascia))
    return min(xs), max(xs), min(ys), max(ys)


def inquadratura(info: dict, zoom_attuale: float, sposta_attuale: tuple[float, float], fascia: float = 0.0) -> tuple:
    """Extra frame (z2, m2x, m2y) that brings the declared rectangle to the screen (the area under the band), and the
    total values."""
    c = cornici_dichiarate(info, fascia)
    if c is None:
        raise SystemExit("fondo.json senza il rettangolo del tavolo: rifare la cottura con il programma nuovo")
    x0, x1, y0, y1 = c
    # The WHOLE rectangle must stay inside the screen (no edge of the table cut): the longer side fills the screen, the
    # other one is shorter, so z2 = min(2/larghezza, 2/altezza). Before R21J the fill was done on one side only and a
    # table slightly off centre could lose an edge.
    z2 = min(2.0 / (x1 - x0), 2.0 / (y1 - y0))
    riempie = "altezza" if (y1 - y0) > (x1 - x0) * 1.0005 else "larghezza"
    m2x = -z2 * (x0 + x1) * 0.25  # centred
    m2y = (-1.0 - z2 * y0) * 0.5  # bottom edge of the table on the bottom edge of the screen
    zoom = zoom_attuale * z2
    mx = sposta_attuale[0] * z2 + m2x
    my = sposta_attuale[1] * z2 + m2y
    # The renderer clamps them (RenderView.cpp EnsureLayout): tell when the wanted framing is out of reach
    avvisi = []
    if not 0.5 <= zoom <= 2.0:
        avvisi.append(f"zoom {zoom:.4f} fuori da 0.5..2.0 (verrebbe tagliato)")
    for nome, v in (("sposta_x", mx), ("sposta_y", my)):
        if not -0.5 <= v <= 0.5:
            avvisi.append(f"{nome} {v:+.4f} fuori da -0.5..0.5 (verrebbe tagliato)")
    # Self check: where the four corners land with the framing written (clip 2 = the whole screen)
    finali = [(x * z2 + 2 * m2x, y * z2 + 2 * m2y) for x in (x0, x1) for y in (y0, y1)]
    fx = [100 * (v[0] + 1) / 2 for v in finali]
    fy = [100 * (1 - v[1]) / 2 for v in finali]
    if min(fx) < -0.01 or max(fx) > 100.01 or min(fy) < -0.01 or max(fy) > 100.01:
        avvisi.append("il tavolo esce dallo schermo: colonne %.1f..%.1f %%, righe %.1f..%.1f %%" % (min(fx), max(fx), min(fy), max(fy)))
    return zoom, mx, my, riempie, avvisi, c, (min(fx), max(fx), min(fy), max(fy))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--lavoro", type=Path, help="cartella della cottura, con fondo.json")
    ap.add_argument("--profilo", type=Path, help="ini di partenza (sezione [Player])")
    ap.add_argument("--uscita", type=Path, help="ini da scrivere con l'inquadratura")
    ap.add_argument("--stampa", action="store_true")
    a = ap.parse_args()
    if a.lavoro is None:
        print("serve --lavoro")
        return 2
    info = json.loads((a.lavoro / "fondo.json").read_text(encoding="utf-8"))
    fascia = fascia_del_profilo(a.profilo) if a.profilo is not None else 0.0
    zoom, mx, my, riempie, avvisi, c, finali = inquadratura(info, 1.0, (0.0, 0.0), fascia)
    print("fascia in alto del profilo (PlayfieldTopBand): %.4f" % fascia)
    print("cornici dichiarate (clip, con l'inquadratura della cottura): x %.4f..%.4f y %.4f..%.4f" % c)
    print("tavolo: %.1f x %.1f" % (info["tavolo"][0], info["tavolo"][1]))
    print("inquadratura che riempie lo schermo: zoom %.4f sposta_x %+.4f sposta_y %+.4f (riempie %s)" % (zoom, mx, my, riempie))
    print("angoli dopo l'inquadratura: colonne %.1f..%.1f %%  righe %.1f..%.1f %% (tutto dentro = 0..100)" % finali)
    for v in avvisi:
        print("ATTENZIONE:", v)
    if a.stampa or a.profilo is None or a.uscita is None:
        return 0
    lines = leggi_profilo(a.profilo)
    lines = scrivi_valore(lines, "Player", "Export2DZoom", f"{zoom:.6f}")
    lines = scrivi_valore(lines, "Player", "Export2DOffsetX", f"{mx:.6f}")
    lines = scrivi_valore(lines, "Player", "Export2DOffsetY", f"{my:.6f}")
    a.uscita.parent.mkdir(parents=True, exist_ok=True)
    a.uscita.write_text("\n".join(lines), encoding="utf-8")
    print("profilo con l'inquadratura scritto:", a.uscita)
    return 0


if __name__ == "__main__":
    sys.exit(main())
