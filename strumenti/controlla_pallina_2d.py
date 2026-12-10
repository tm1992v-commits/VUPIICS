#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
"""controlla_pallina_2d.py - R17B (07/12/2026)

Anti-regression tool for the ball under the see-through parts.

It compares, point by point, how much of the ball contrast is left visible by the
table in VPX 3D and in Play2D. For every point four photos are taken in each world
(ball / no ball, each with the see-through parts drawn and with them hidden) and the
ratio

    v = SUM_disk((C1-C0)*(O1-O0)) / SUM_disk((O1-O0)^2)

is computed in linear light over the inner 70% of the projected ball disc. The same
measure is used in both worlds, so the tool has no table or part name and no special
case (D-029).

Usage:
    controlla_pallina_2d.py --tavolo /path/table.vpx --pacchetto /path/table_2d \
        --uscita /path/R17B --programma /path/VPinballX_BGFX \
        --impostazioni /path/impostazioni_export [--profilo editor_dallalto_redmi] \
        [--timeout 600]

Exit status: 1 if at least one point is outside |v_VPX - v_2D| <= 0.12.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

import numpy as np
from PIL import Image

# ------------------------------------------------------------------------------
# Small numeric helpers
# ------------------------------------------------------------------------------


def inv4(m: list[float]) -> list[float]:
    """4x4 inverse (row-major), used to get the forward view*projection matrix."""
    a = np.array(m, dtype=np.float64).reshape(4, 4)
    try:
        b = np.linalg.inv(a)
    except np.linalg.LinAlgError:
        b = np.eye(4)
    return b.reshape(-1).tolist()


def half_to_float(h: int) -> float:
    """One IEEE 754 half to Python float."""
    sign = -1.0 if (h & 0x8000) else 1.0
    exp = (h >> 10) & 0x1F
    mant = h & 0x3FF
    if exp == 0:
        v = mant / 1024.0
        return sign * v * 2.0 ** (-14)
    if exp == 31:
        return sign * (float("inf") if mant == 0 else float("nan"))
    return sign * (1.0 + mant / 1024.0) * 2.0 ** (exp - 15)


def srgb_to_linear(c: np.ndarray) -> np.ndarray:
    """sRGB [0,1] -> linear [0,1]."""
    c = np.asarray(c, dtype=np.float64)
    lo = c <= 0.04045
    out = np.empty_like(c)
    out[lo] = c[lo] / 12.92
    out[~lo] = ((c[~lo] + 0.055) / 1.055) ** 2.4
    return out


def srgb_encode(c: np.ndarray) -> np.ndarray:
    """linear [0,1] -> sRGB [0,1]."""
    c = np.clip(np.asarray(c, dtype=np.float64), 0.0, 1.0)
    return np.where(c <= 0.0031308, c * 12.92, 1.055 * np.power(c, 1.0 / 2.4) - 0.055)


# ------------------------------------------------------------------------------
# Table / package geometry
# ------------------------------------------------------------------------------




class Package:
    def __init__(self, folder: Path):
        self.folder = folder
        with open(folder / "play2d.json", encoding="utf-8") as f:
            self.play2d = json.load(f)
        self.w = int(self.play2d["larghezza"])
        self.h = int(self.play2d["altezza"])
        self.cam = np.array(self.play2d["camera"], dtype=np.float64)
        self.inv_vp = np.array(self.play2d["inv_vp"], dtype=np.float64).reshape(4, 4)
        self.vp = np.linalg.inv(self.inv_vp)
        self.z_near = float(self.play2d.get("z_vicino", -1.0))

        def load_bin(name: str, dtype: str):
            p = folder / name
            if not p.exists():
                raise FileNotFoundError(p)
            data = np.fromfile(p, dtype=dtype)
            if data.size != self.w * self.h:
                raise ValueError(f"{name}: {data.size} px instead of {self.w*self.h}")
            return data.reshape(self.h, self.w)

        self.dist = load_bin("distanza.bin", "<f4")
        self.dist_opaca = load_bin("distanza_opaca.bin", "<f4")
        self.trasp = load_bin("trasparenza.bin", "u1").astype(np.int32)
        self.velo = load_bin("velo.bin", "u1").astype(np.int32)

        # Playfield bounds: the bake stores them in editor2d.json.
        ej = folder / "editor2d.json"
        if ej.exists():
            with open(ej, encoding="utf-8") as f:
                ed = json.load(f)
            bordi = ed.get("tavolo", {}).get("bordi", [])
            if len(bordi) >= 4:
                self.left, self.top, self.right, self.bottom = (float(x) for x in bordi[:4])
                return
        self.left, self.top, self.right, self.bottom = 0.0, 0.0, float(self.w), float(self.h)

    def table_to_pixel(self, x: float, y: float, z: float) -> tuple[float, float]:
        q = np.zeros(4, dtype=np.float64)
        vp = self.vp
        for k in range(4):
            q[k] = x * vp[0, k] + y * vp[1, k] + z * vp[2, k] + vp[3, k]
        ndc_x = q[0] / q[3]
        ndc_y = q[1] / q[3]
        px = (ndc_x + 1.0) * 0.5 * self.w
        py = (1.0 - ndc_y) * 0.5 * self.h
        return px, py

    def surface_z_at_pixel(self, px: int, py: int) -> float:
        """Height of the opaque surface at a baked pixel, VPX units."""
        px = max(0, min(self.w - 1, px))
        py = max(0, min(self.h - 1, py))
        d = float(self.dist_opaca[py, px])
        if d >= 1e8:
            return float("nan")
        nx = ((px + 0.5) / self.w) * 2.0 - 1.0
        ny = 1.0 - ((py + 0.5) / self.h) * 2.0
        a = np.zeros(4, dtype=np.float64)
        b = np.zeros(4, dtype=np.float64)
        m = self.inv_vp
        for k in range(4):
            a[k] = nx * m[0, k] + ny * m[1, k] + self.z_near * m[2, k] + m[3, k]
            b[k] = nx * m[0, k] + ny * m[1, k] + (self.z_near + 0.5) * m[2, k] + m[3, k]
        dir3 = b[:3] / b[3] - a[:3] / a[3]
        l = math.sqrt(float(np.dot(dir3, dir3)))
        if l <= 0.0:
            return float("nan")
        return float(self.cam[2] + dir3[2] / l * d)

    def pixel_to_table(self, px: int, py: int) -> tuple[float, float, float]:
        """Table coordinates of the opaque surface seen at a baked pixel (inverse of table_to_pixel).

        R17J: the points under an opaque cover (transparency 0) exist only as PIXELS of the distance map (the table grid
        of make_points can miss a small cover entirely), so they are picked on the map and turned back into table
        coordinates with the very ray of surface_z_at_pixel. No table and no part name (D-029)."""
        px = max(0, min(self.w - 1, px))
        py = max(0, min(self.h - 1, py))
        d = float(self.dist_opaca[py, px])
        if d >= 1e8 or not math.isfinite(d):
            return float("nan"), float("nan"), float("nan")
        nx = ((px + 0.5) / self.w) * 2.0 - 1.0
        ny = 1.0 - ((py + 0.5) / self.h) * 2.0
        a = np.zeros(4, dtype=np.float64)
        b = np.zeros(4, dtype=np.float64)
        m = self.inv_vp
        for k in range(4):
            a[k] = nx * m[0, k] + ny * m[1, k] + self.z_near * m[2, k] + m[3, k]
            b[k] = nx * m[0, k] + ny * m[1, k] + (self.z_near + 0.5) * m[2, k] + m[3, k]
        dir3 = b[:3] / b[3] - a[:3] / a[3]
        l = math.sqrt(float(np.dot(dir3, dir3)))
        if l <= 0.0:
            return float("nan"), float("nan"), float("nan")
        return (
            float(self.cam[0] + dir3[0] / l * d),
            float(self.cam[1] + dir3[1] / l * d),
            float(self.cam[2] + dir3[2] / l * d),
        )


# ------------------------------------------------------------------------------
# Point list
# ------------------------------------------------------------------------------


def make_points(pkg: Package) -> list[dict]:
    """The list of points to measure.

    R17J (07/12/2026), quotas fixed by the director so that a whole run fits in a few lots:
      * 60 points where a see-through part (transparency 1..254) is in front of the ball, spread over the whole table;
      * 20 points on the free playfield (the ball must stay visible in both worlds);
      * 3 points where an OPAQUE cover is in front of the ball and the transparency map says 0 (the ball is hidden in
        both worlds, or at least in part: this is the criterion of the other points, so a cover that hides the ball only
        in part shows up as a difference instead of being assumed);
      * the special points asked by the owner, always measured so they can be compared from one session to the next.
    Every choice is made from the maps of the package, never from a table or part name (D-029).
    """
    pts: list[dict] = []
    step = 30.0

    def spread(items, n):
        if not items:
            return []
        if len(items) <= n:
            return items
        if n == 1:
            return [items[len(items) // 2]]
        return [items[i * (len(items) - 1) // (n - 1)] for i in range(n)]

    # Grid over the whole playfield, but only where something is in front of the opaque top and it is not an opaque
    # cover (those are the separate quota below).
    grid_candidates = []
    x = pkg.left + 15.0
    while x <= pkg.right - 15.0:
        y = pkg.top + 15.0
        while y <= pkg.bottom - 15.0:
            px, py = pkg.table_to_pixel(x, y, 0.0)
            xi, yi = int(round(px)), int(round(py))
            if 0 <= xi < pkg.w and 0 <= yi < pkg.h:
                tr = int(pkg.trasp[yi, xi])
                d_all = float(pkg.dist[yi, xi])
                d_op = float(pkg.dist_opaca[yi, xi])
                if d_op < 1e8 and d_all < d_op - 0.5 and tr != 0:
                    z = pkg.surface_z_at_pixel(xi, yi) + 25.0
                    if math.isfinite(z):
                        grid_candidates.append((x, y, z))
            y += step
        x += step
    for gx, gy, z in spread(grid_candidates, 60):
        pts.append({"nome": f"griglia_{int(round(gx))}_{int(round(gy))}", "x": round(gx, 3), "y": round(gy, 3), "z": round(z, 3), "cat": "griglia"})

    # Special points requested by the owner (also covered by the grid if they fall
    # on it, but kept explicit so they are always measured).
    for sx, sy in ((758.0, 1394.0), (800.0, 1290.0)):
        px, py = pkg.table_to_pixel(sx, sy, 0.0)
        xi, yi = int(round(px)), int(round(py))
        if 0 <= xi < pkg.w and 0 <= yi < pkg.h:
            d_op = float(pkg.dist_opaca[yi, xi])
            z = (pkg.surface_z_at_pixel(xi, yi) + 25.0) if d_op < 1e8 else 25.0
            pts.append({"nome": f"speciale_{int(sx)}_{int(sy)}", "x": sx, "y": sy, "z": round(z, 3), "cat": "speciale"})

    # Free playfield (ball must stay visible): chosen from a coarser table grid, evenly spread.
    free_candidates = []
    gx = pkg.left + 30.0
    while gx <= pkg.right - 30.0:
        gy = pkg.top + 30.0
        while gy <= pkg.bottom - 30.0:
            px, py = pkg.table_to_pixel(gx, gy, 0.0)
            xi, yi = int(round(px)), int(round(py))
            if 0 <= xi < pkg.w and 0 <= yi < pkg.h:
                tr = int(pkg.trasp[yi, xi])
                d_all = float(pkg.dist[yi, xi])
                d_op = float(pkg.dist_opaca[yi, xi])
                if d_op < 1e8 and d_all >= d_op - 0.5 and tr == 255:
                    z = pkg.surface_z_at_pixel(xi, yi) + 25.0
                    if math.isfinite(z):
                        free_candidates.append((gx, gy, z))
            gy += step
        gx += step
    for gx, gy, z in spread(free_candidates, 20):
        pts.append({"nome": f"libero_{int(round(gx))}_{int(round(gy))}", "x": round(gx, 3), "y": round(gy, 3), "z": round(z, 3), "cat": "libero"})

    # Under an OPAQUE cover (R17J): something in front of the top and the transparency map says 0. This set is EMPTY on
    # the table grid above (a cover narrower than the grid is never hit), so it is taken from the maps, pixel by pixel,
    # and turned back into table coordinates with the inverse ray of the bake.
    opaque_candidates = []
    trasp = pkg.trasp
    davanti = pkg.dist < pkg.dist_opaca - 0.5
    opaca = pkg.dist_opaca < 1e8
    maschera = (trasp == 0) & davanti & opaca
    # A COVER, not a stray pixel: a pixel whose neighbourhood holds other covered pixels. Written with cumulative sums so
    # it costs nothing on a big package; a table with a wide cover gets wide candidates, one with a narrow strip gets its
    # strip and the isolated pixels that VPX leaves behind in the distance map are dropped (D-029, no table name).
    if maschera.any():
        k = 3  # half window of 3 px: window 7x7
        somma = np.zeros((pkg.h + 1, pkg.w + 1), dtype=np.int32)
        somma[1:, 1:] = np.cumsum(np.cumsum(maschera.astype(np.int32), axis=0), axis=1)
        r0 = np.maximum(np.arange(pkg.h) - k, 0)
        r1 = np.minimum(np.arange(pkg.h) + k + 1, pkg.h)
        c0 = np.maximum(np.arange(pkg.w) - k, 0)
        c1 = np.minimum(np.arange(pkg.w) + k + 1, pkg.w)
        dens = (somma[np.ix_(r1, c1)] - somma[np.ix_(r0, c1)] - somma[np.ix_(r1, c0)] + somma[np.ix_(r0, c0)])
        maschera = maschera & (dens >= 12)
    ys, xs = np.nonzero(maschera)
    if len(xs):
        # one candidate every few pixels, so the spread below covers the whole cover instead of one row
        passo = max(1, len(xs) // 400)
        for kk in range(0, len(xs), passo):
            px, py = int(xs[kk]), int(ys[kk])
            tx, ty, tz = pkg.pixel_to_table(px, py)
            if not math.isfinite(tx) or not math.isfinite(ty) or not math.isfinite(tz):
                continue
            opaque_candidates.append((tx, ty, tz + 25.0))
    for gx, gy, z in spread(opaque_candidates, 3):
        pts.append({"nome": f"opaco_{int(round(gx))}_{int(round(gy))}", "x": round(gx, 3), "y": round(gy, 3), "z": round(z, 3), "cat": "opaco"})

    # Deduplicate by name.
    seen = set()
    out = []
    for p in pts:
        if p["nome"] in seen:
            continue
        seen.add(p["nome"])
        out.append(p)
    return out


# ------------------------------------------------------------------------------
# Runs
# ------------------------------------------------------------------------------


def run_cmd(argv: list[str], env: dict, cwd: Path, timeout: int, log: Path) -> int:
    with open(log, "a", encoding="utf-8") as lf:
        lf.write("+ " + " ".join(argv) + "\n")
    cp = subprocess.run(argv, cwd=str(cwd), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    with open(log, "ab") as lf:
        lf.write(cp.stdout or b"")
    return cp.returncode


def standard_view_ini(path: Path):
    lines = ["[TableOverride]"]
    for m in ("DT", "FSS"):
        for kv in (
            "Mode=0", "LookAt=0", "FOV=1", "Layback=0", "Rotation=0",
            "ScaleX=1", "ScaleY=1", "ScaleZ=1", "PlayerX=0", "PlayerY=0",
            "PlayerZ=0", "HOfs=0", "VOfs=0",
        ):
            k, v = kv.split("=", 1)
            lines.append(f"View{m}{k} = {v}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


# ------------------------------------------------------------------------------
# Photo reading / measurement
# ------------------------------------------------------------------------------


def read_vpx_crop(bin_path: Path, json_path: Path):
    with open(json_path, encoding="utf-8") as f:
        meta = json.load(f)
    w, h = meta["w"], meta["h"]
    raw = np.fromfile(bin_path, dtype=np.uint8)
    if raw.size != 4 * w * h * 8:
        raise ValueError(f"{bin_path}: {raw.size} bytes, expected {4*w*h*8}")
    raw = raw.reshape(4, h, w, 8)
    imgs = []
    for k in range(4):
        # R17H: the half floats are converted with numpy (the old per pixel loop cost minutes on a
        # grid of points; same values, IEEE 754 half -> float64)
        words = raw[k].copy().view("<u2").reshape(h, w, 4)
        f = words.view(np.float16).astype(np.float64)
        imgs.append(f)
    return imgs, meta


def read_play2d_srgb(png_path: Path) -> np.ndarray:
    """The photo as it is on screen: sRGB, 0..255 (R17H: absolute colour measurement)."""
    return np.asarray(Image.open(png_path).convert("RGB"), dtype=np.float64)


def resample_rgb(a: np.ndarray, scale: float) -> np.ndarray:
    """Resize an (h,w,3) uint8 RGB image by `scale` (used to bring the two crops to the same size)."""
    if abs(scale - 1.0) < 1e-6:
        return a
    h, w = a.shape[:2]
    nw, nh = max(1, int(round(w * scale))), max(1, int(round(h * scale)))
    return np.asarray(Image.fromarray(a.astype(np.uint8), "RGB").resize((nw, nh), Image.BILINEAR), dtype=np.uint8)


def exposure_gain(p2_c0, vpx_c0_lin):
    """R17H: gain that puts the VPX linear HDR no-ball photo on the 2D no-ball photo (per channel medians)."""
    med2 = np.median(p2_c0.reshape(-1, 3), axis=0) / 255.0
    medv = np.median(vpx_c0_lin[..., :3].reshape(-1, 3), axis=0)
    return np.clip(srgb_to_linear(med2) / np.maximum(medv, 1e-6), 1e-4, 1e4)


def box_crop(a: np.ndarray, cx: float, cy: float, n: int) -> np.ndarray:
    """n x n window of `a` centred on (cx, cy), zero padding outside the image."""
    o = np.zeros((n, n, 3), dtype=np.float64)
    x0, y0 = int(round(cx - n / 2.0)), int(round(cy - n / 2.0))
    sx0, sy0 = max(0, x0), max(0, y0)
    sx1, sy1 = min(a.shape[1], x0 + n), min(a.shape[0], y0 + n)
    if sx1 > sx0 and sy1 > sy0:
        o[sy0 - y0:sy1 - y0, sx0 - x0:sx1 - x0] = a[sy0:sy1, sx0:sx1, :3]
    return o


def srgb_pair(a_vpx, vcx, vcy, vr, a_2d, c2x, c2y, r2):
    """R17J: the VPX photo written by the new export (8 bit sRGB, same Tonemap and same bloom of the bake) and the Play2D
    photo (8 bit sRGB) brought to the same scale (ball radius 32 px) and boxed around the ball centre. Both are already
    0..255 sRGB, so the comparison needs no exposure guess: this is the direct comparison asked by the director.
    Returns (VPX window, 2D window, mask of the inner 70% of the disc)."""
    r = 32.0
    sv = r / max(vr, 1e-6)
    s2 = r / max(r2, 1e-6)
    av = resample_rgb(np.clip(a_vpx, 0, 255).astype(np.uint8), sv).astype(np.float64)
    a2 = resample_rgb(a_2d, s2).astype(np.float64)
    n = int(round(2 * r * 1.6))
    mask = inner_disk_mask(n, n, n / 2.0, n / 2.0, r)
    return box_crop(av, vcx * sv, vcy * sv, n), box_crop(a2, c2x * s2, c2y * s2, n), mask


def mean_abs(a, b, mask) -> float:
    """Mean |a - b| in sRGB 0..255 inside the mask (0..255 scale, so it can be compared with the 12/255 criterion)."""
    return float(np.mean(np.abs(a[mask] - b[mask])))


def colour_error(gain, p2_c1, vpx_c1_lin, p2_cx, p2_cy, p2_radius, vpx_cx, vpx_cy, vpx_radius):
    """R17H (kept as the fallback when the package has no 8 bit copies): mean |C1_2D - C1_VPX| in sRGB 0..255 inside the
    inner 70% of the disc, with the two crops brought to the same scale (ball radius 32 px in both). The VPX crop is
    linear HDR: it is multiplied by the exposure gain of the no-ball photos of the same point and sRGB encoded, the 2D
    crop is already sRGB, so both live in one common space.
    Returns (error, the two aligned crops, the mask) so the collages can be written without repeating the work."""
    r = 32.0
    s2 = r / max(p2_radius, 1e-6)
    sv = r / max(vpx_radius, 1e-6)
    a2 = resample_rgb(p2_c1, s2).astype(np.float64)
    av = resample_rgb((srgb_encode(vpx_c1_lin[..., :3] * gain) * 255.0).astype(np.uint8), sv).astype(np.float64)
    n = int(round(2 * r * 1.6))
    mask = inner_disk_mask(n, n, n / 2.0, n / 2.0, r)
    b2 = box_crop(a2, p2_cx * s2, p2_cy * s2, n)
    bv = box_crop(av, vpx_cx * sv, vpx_cy * sv, n)
    return float(np.mean(np.abs(b2[mask] - bv[mask]))), b2, bv, mask


VISIBILE = 3.0  # mean |C1 - C0| inside the disc: below this the ball is HIDDEN by what is in front of it
# R17L (07/12/2026): a point where the measure cannot be trusted is neither OK nor WRONG, it is counted apart.
#  * white photo: with > 20 % of the pixels of the VPX C1 photo saturated (every channel >= 250) there is no contrast left
#    in the bright zones (this is exactly what made 21 of the 85 points of R17J useless: |C1-C0| VPX = 0 where the light
#    was blown to white);
#  * no open-air contrast: |O1 - O0| in VPX (the ball in the open, see-through parts hidden) below VISIBILE means the ball
#    leaves no difference in the 3D photo even with nothing in front of it, so err_O1 is not a usable base either.
BIANCO = 250
BIANCO_MAX = 0.20
O1_O0_MIN = VISIBILE


def white_fraction(a: np.ndarray) -> float:
    """Fraction of pixels of an sRGB 0..255 window whose three channels are all >= BIANCO (the photo burnt to white)."""
    return float(np.mean(np.all(a[..., :3] >= BIANCO, axis=2))) if a.size else 1.0


def ramo_dal_registro(registro: Path, x: float, y: float, z: float, con_velo: bool) -> str:
    """R17J: the branch counts of PLAY2D_REGISTRO_PALLA for the ball position (x, y, z), compact, for the report.
    The register is off unless the tool asks for it; an empty string means "not available"."""
    if not registro.exists():
        return ""
    try:
        txt = registro.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return ""
    modo = "con velo" if con_velo else "senza velo"
    for i, riga in enumerate(txt):
        if not riga.startswith("palla "):
            continue
        try:
            dopo_in = riga.split(" in ", 1)[1]
            px, py, pz = (float(v) for v in dopo_in.split(" r ")[0].split()[:3])
        except (IndexError, ValueError):
            continue
        if abs(px - x) > 0.6 or abs(py - y) > 0.6 or abs(pz - z) > 0.6:
            continue
        if modo not in riga:
            continue
        for j in range(i + 1, min(i + 3, len(txt))):
            if txt[j].startswith("  disco "):
                return txt[j].strip()
        return ""
    return ""


def read_play2d_png(png_path: Path):
    im = Image.open(png_path).convert("RGB")
    a = np.asarray(im, dtype=np.float64) / 255.0
    return srgb_to_linear(a)


def inner_disk_mask(h, w, cx, cy, radius):
    yy, xx = np.mgrid[0:h, 0:w]
    dx = xx - cx
    dy = yy - cy
    return dx * dx + dy * dy <= (radius * 0.7) ** 2


def contrast_ratio(c1, c0, o1, o0, mask):
    d_c = c1 - c0
    d_o = o1 - o0
    # Work on RGB, ignore alpha.
    dc = d_c[..., :3][mask].ravel()
    do = d_o[..., :3][mask].ravel()
    den = float(np.dot(do, do))
    if den < 1e-9:
        return 0.0
    num = float(np.dot(dc, do))
    return num / den


def detect_ball_disc(c1, c0):
    """Center and radius of the ball disc from the C1-C0 difference.

    Play2D photos are full screenshots and the viewport of the playfield window is
    not necessarily a simple scale of the bake frame (black bands, top band), so the
    VPX crop box cannot be used directly. The ball is the only difference between the
    two photos (lights are held steady), so its disc is found in the difference.
    """
    diff = np.abs(c1[..., :3] - c0[..., :3]).sum(axis=2)
    maxd = float(diff.max()) if diff.size else 0.0
    if maxd < 0.005:
        return None
    thr = maxd * 0.15
    ys, xs = np.nonzero(diff > thr)
    if len(xs) < 8:
        return None
    weights = diff[ys, xs].astype(np.float64)
    cx = float(np.sum(xs * weights) / np.sum(weights))
    cy = float(np.sum(ys * weights) / np.sum(weights))
    dist = np.sqrt((xs - cx) ** 2 + (ys - cy) ** 2)
    radius = float(np.percentile(dist, 92)) * 1.08
    if radius < 1.0:
        return None
    return cx, cy, radius


def measure_point(imgs, cx, cy, radius):
    h, w = imgs[0].shape[:2]
    mask = inner_disk_mask(h, w, cx, cy, radius)
    c1, c0, o1, o0 = imgs
    return contrast_ratio(c1, c0, o1, o0, mask)


def measure_vpx(meta, imgs):
    cx = meta["centro"][0] - meta["x0"]
    cy = meta["centro"][1] - meta["y0"]
    radius = meta["raggio"]
    return measure_point(imgs, cx, cy, radius)


# ------------------------------------------------------------------------------
# Main
# ------------------------------------------------------------------------------


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tavolo", required=True, type=Path)
    ap.add_argument("--pacchetto", required=True, type=Path)
    ap.add_argument("--uscita", required=True, type=Path)
    ap.add_argument("--programma", required=True, type=Path)
    ap.add_argument("--impostazioni", required=True, type=Path)
    ap.add_argument("--profilo", default="editor_dallalto_redmi")
    ap.add_argument("--profilo-file", type=Path, default=None,
                    help="R21J: full path of the ini to use instead of <impostazioni>/<profilo>.ini (the fitted framing of the bake)")
    # R20D4 (07/12/2026, TEST, off by default): the same colour given to the lights that tinge in BOTH worlds, so the halo
    # of a light that multiplies the table can be compared 3D against 2D (0 = off, everything as before).
    ap.add_argument("--raggi", type=float, default=1.0, help="R21B: how many ball radii the saved crops hold (default 1, the old measure; 8 = wide window for the halo)")
    ap.add_argument("--prova-alone", default="", help="TEST: colour[,intensity] (e.g. 16724530,12) of the lights that tinge, in 3D and in 2D; empty = off")
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--solo", default="")  # comma separated point names, useful for debugging
    # R17J: the whole measurement does not fit one command (about 10 s per point), so the point list is measured in lots
    ap.add_argument("--da", type=int, default=0, help="first point of the lot (0 based)")
    ap.add_argument("--a", type=int, default=0, help="last point of the lot, excluded (0 = to the end)")
    ap.add_argument("--riassunto", action="store_true", help="no run: only the summary of the points already measured")
    # R17L: reuse an existing point list (the very same 85 points of R17J on both packages, so the two tables are row by
    # row comparable). The file is the one the tool itself writes in <uscita>/punti.json.
    ap.add_argument("--punti", default="", type=Path, help="JSON file with the point list (default: build it from the package)")
    # R17M: light state of the two photo modes, TEST switch, all out by default (the state of the bake, see env_base below)
    ap.add_argument("--luci", default="spente", choices=("spente", "accese"), help="photo light state: spente (bake state) or accese (test)")
    args = ap.parse_args()

    args.tavolo = args.tavolo.resolve()
    args.pacchetto = args.pacchetto.resolve()
    args.programma = args.programma.resolve()
    args.impostazioni = args.impostazioni.resolve()
    pkg = Package(args.pacchetto)
    out = args.uscita.resolve()
    out.mkdir(parents=True, exist_ok=True)
    banco = out / "foto"
    banco.mkdir(exist_ok=True)
    vpx_out = out / "vpx"
    vpx_out.mkdir(exist_ok=True)
    play_out = out / "play2d"
    play_out.mkdir(exist_ok=True)
    risultati_p = out / "risultati.json"  # R17J: one line per point, kept across lots

    if args.riassunto:
        return riassunto(pkg, out, risultati_p)

    if args.punti:
        # R17L: an existing list (the same points on every package).
        try:
            with open(args.punti, encoding="utf-8") as f:
                elenco = json.load(f)
            pts = [{"nome": str(p["nome"]), "x": float(p["x"]), "y": float(p["y"]), "z": float(p["z"]),
                    "cat": str(p.get("cat", ""))} for p in elenco.get("punti", [])]
        except (OSError, ValueError, KeyError, TypeError) as e:
            print(f"{args.punti}: lista dei punti non leggibile ({e})")
            return 2
        attesa = int(elenco.get("attesa", 4))
        if not pts:
            print(f"{args.punti}: lista dei punti vuota")
            return 2
        print(f"lista dei punti riusata: {len(pts)} punti da {args.punti}")
    else:
        pts = make_points(pkg)
        attesa = 4
    if args.solo:
        wanted = {x.strip() for x in args.solo.split(",") if x.strip()}
        pts = [p for p in pts if p["nome"] in wanted]
        if not pts:
            print("nessun punto con --solo")
            return 2
    if args.da or args.a:
        pts = pts[args.da:(args.a if args.a > 0 else len(pts))]
        if not pts:
            print("nessun punto nel lotto")
            return 2
    print(f"lotto di {len(pts)} punti: {pts[0]['nome']} .. {pts[-1]['nome']}")

    if args.raggi != 1.0:
        for p in pts:
            p["raggi"] = float(args.raggi)
    list_json = out / "punti.json"
    list_json.write_text(json.dumps({"attesa": attesa, "uscita": str(play_out), "punti": pts}, indent=2), encoding="utf-8")
    (out / "punti_testo.txt").write_text("\n".join(f"{p['nome']} {p['x']} {p['y']} {p['z']} {p['cat']}" for p in pts) + "\n", encoding="utf-8")

    # The table file and the 2D folder must sit next to each other for Play2D
    # (Play2D.cpp:848 looks for <table stem>_2d). VPX resolves symlinks for the
    # table, so a symlink would make it look for the package next to the ORIGINAL
    # table. Use a hard link (or a copy if the filesystem does not allow it) so the
    # table path stays in this banco.
    table_stem = args.tavolo.stem
    prova_vpx = out / f"{table_stem}.vpx"
    prova_2d = out / f"{table_stem}_2d"
    if prova_vpx.is_symlink() or prova_vpx.exists():
        prova_vpx.unlink()
    if prova_2d.is_symlink() or prova_2d.exists():
        prova_2d.unlink()
    try:
        os.link(args.tavolo, prova_vpx)
    except OSError:
        shutil.copy2(args.tavolo, prova_vpx)
    prova_2d.symlink_to(args.pacchetto.resolve(), target_is_directory=True)

    visuale = out / "visuale.ini"
    standard_view_ini(visuale)

    env_base = os.environ.copy()
    # R20D4: the alone proof goes to both worlds (Export2D photo step / Play2D photo test), off by default
    if str(getattr(args, "prova_alone", "")).strip() not in ("", "0"):
        env_base["VPX_EXPORT2D_PROVA_ALONE"] = str(args.prova_alone)
        env_base["PLAY2D_PROVA_ALONE"] = str(args.prova_alone)
        print(f"prova alone: {args.prova_alone} (colore[,intensita]) nelle luci che tingono, in 3D e in 2D")
    env_base["VPX_EXPORT2D_MEMORIA_MB"] = env_base.get("VPX_EXPORT2D_MEMORIA_MB", "256")
    # R17L (07/12/2026): the lights stay OUT in both worlds, which is the state of the bake (fondo.png is a static prepass
    # frame and a static frame draws no light; the 2D game adds the baked light sprites at the intensity of the moment).
    # Both photo modes hold that state themselves (Export2D::FotoFrame and Play2D::FotoPallina), so no light switch is
    # passed here: PLAY2D_TUTTE_ACCESE is NOT set any more (it was the «every light at full» of R17J, which blew the photos
    # to white and left the free playfield points with |C1-C0| = 0 in VPX).
    env_base.pop("PLAY2D_TUTTE_ACCESE", None)
    env_base.pop("PLAY2D_LUCI_TUTTE", None)
    # R17M (07/12/2026): the SAME light state in both worlds is still the default (all out). --luci accese is a TEST switch
    # (off by default) that puts every light at full intensity in both photo modes (VPX_EXPORT2D_FOTO_LUCI=1 for the 3D
    # photo, PLAY2D_TUTTE_ACCESE=1 for Play2D): it is how the light that VPX adds OVER the ball is measured, since with the
    # lights out there is no light to compare.
    if args.luci == "accese":
        env_base["VPX_EXPORT2D_FOTO_LUCI"] = "1"
        env_base["PLAY2D_TUTTE_ACCESE"] = "1"
        # R17M: the photo mode of Play2D holds the lights out every frame, so the flashers (which read their lightmap light)
        # would stay hidden; this test switch keeps both the lights and the flashers at full, the state of the 3D photo.
        env_base["PLAY2D_FOTO_LUCI_PIENE"] = "1"
    env_base["PLAY2D_ATTESA"] = env_base.get("PLAY2D_ATTESA", "120")

    # 1) VPX 3D photos (the real VPX renderer, bake camera, HDR linear crops).
    env_vpx = env_base.copy()
    env_vpx["VPX_EXPORT2D"] = str(vpx_out)
    env_vpx["VPX_EXPORT2D_PASSO"] = "foto"
    env_vpx["VPX_EXPORT2D_FOTO"] = str(list_json)
    argv_vpx = [
        "timeout", str(args.timeout), "nice", "-n", "10", str(args.programma),
        "-PrefPath", str(args.impostazioni),
        "-Ini", str(args.profilo_file if args.profilo_file is not None else args.impostazioni / f"{args.profilo}.ini"),
        "-TableIni", str(visuale),
        "-Play", str(prova_vpx),
    ]
    rc = run_cmd(argv_vpx, env_vpx, out, args.timeout + 30, out / "vpx_run.log")
    if rc != 0:
        print(f"VPX foto run failed (exit {rc}), log: {out / 'vpx_run.log'}")
        return 2

    # 2) Play2D photos: two runs, with and without the see-through parts hidden.
    play2d_ini = out / "play2d.ini"
    play2d_ini.write_text(
        f"[Player]\nPlay2DMode = 2\nPlayfieldWidth = {pkg.w}\nPlayfieldHeight = {pkg.h}\nAAFactor = 1\nShowFPS = 0\n",
        encoding="utf-8",
    )
    # R17B: Play2D now takes all four photos (C1,C0,O1,O0) in ONE run, so the table
    # state is the same for the veiled and the "all'aperto" references.
    env_p2 = env_base.copy()
    env_p2["PLAY2D_FOTO_PALLINA"] = str(list_json)
    # R17J: the mask register of Play2D (off by default), so every wrong point can be reported with the branch that drew it
    registro_p2 = out / "registro_play2d.txt"
    env_p2["PLAY2D_REGISTRO_PALLA"] = str(registro_p2)
    argv_p2 = [
        "timeout", str(args.timeout), "nice", "-n", "10", str(args.programma),
        "-PrefPath", str(args.impostazioni),
        "-Ini", str(args.profilo_file if args.profilo_file is not None else args.impostazioni / f"{args.profilo}.ini"),
        "-TableIni", str(play2d_ini),
        "-Play", str(prova_vpx),
    ]
    rc = run_cmd(argv_p2, env_p2, out, args.timeout + 30, out / "play2d.log")
    if rc != 0:
        print(f"Play2D foto run failed (exit {rc}), log: {out / 'play2d.log'}")
        return 2

    # 3) Read VPX photos and the VPX frame size.
    foto_meta = vpx_out / "foto.json"
    if not foto_meta.exists():
        print(f"VPX foto.json not written in {vpx_out}")
        return 2
    with open(foto_meta, encoding="utf-8") as f:
        vpx_frame = json.load(f)
    vpx_w, vpx_h = int(vpx_frame["larghezza"]), int(vpx_frame["altezza"])

    misure = {}
    for p in pts:
        nome = p["nome"]
        try:
            vpx_imgs, meta = read_vpx_crop(vpx_out / f"{nome}.bin", vpx_out / f"{nome}.json")
        except Exception as e:
            print(f"VPX {nome}: read failed: {e}")
            return 2
        # Play2D crops: full screenshots are cropped with the same box as VPX.
        c1_png = play_out / f"{nome}_C1.png"
        c0_png = play_out / f"{nome}_C0.png"
        o1_png = play_out / f"{nome}_O1.png"
        o0_png = play_out / f"{nome}_O0.png"
        if not all(q.exists() for q in (c1_png, c0_png, o1_png, o0_png)):
            print(f"Play2D photos missing for {nome}")
            return 2
        try:
            c1 = read_play2d_png(c1_png)
            c0 = read_play2d_png(c0_png)
            o1 = read_play2d_png(o1_png)
            o0 = read_play2d_png(o0_png)
            s1 = read_play2d_srgb(c1_png)
            s0 = read_play2d_srgb(c0_png)
            so1 = read_play2d_srgb(o1_png)
        except Exception as e:
            print(f"Play2D {nome}: read failed: {e}")
            return 2

        pos_p = play_out / f"{nome}_pos.json"
        if not pos_p.exists():
            print(f"Play2D position missing for {nome}")
            return 2
        with open(pos_p, encoding="utf-8") as f:
            pos = json.load(f)
        p2_cx = float(pos["centro_px"][0])
        p2_cy = float(pos["centro_px"][1])
        p2_radius = float(pos["raggio_px"])
        ph, pw = c1.shape[:2]
        margin = p2_radius * max(0.6, args.raggi - 1.0) if args.raggi > 1.0 else max(6.0, p2_radius * 0.6)
        x0 = int(math.floor(p2_cx - p2_radius - margin))
        y0 = int(math.floor(p2_cy - p2_radius - margin))
        x1 = int(math.ceil(p2_cx + p2_radius + margin))
        y1 = int(math.ceil(p2_cy + p2_radius + margin))
        x0 = max(0, min(x0, pw - 1))
        y0 = max(0, min(y0, ph - 1))
        x1 = max(x0 + 1, min(x1, pw))
        y1 = max(y0 + 1, min(y1, ph))
        p2_imgs = [c1[y0:y1, x0:x1], c0[y0:y1, x0:x1], o1[y0:y1, x0:x1], o0[y0:y1, x0:x1]]
        p2_cx_crop = p2_cx - x0
        p2_cy_crop = p2_cy - y0

        v_vpx = measure_vpx(meta, vpx_imgs)
        v_2d = measure_point(p2_imgs, p2_cx_crop, p2_cy_crop, p2_radius)
        # Opaque control points have no visible ball: both differences are ~0 and
        # the least-squares denominator collapses. Declare them 0 (hidden).
        n_disk_zero = 0
        if abs(v_vpx) < 0.02 and abs(v_2d) < 0.02:
            v_vpx = v_2d = 0.0
            n_disk_zero = 1
        diff = abs(v_vpx - v_2d)
        # R17H (07/12/2026): the judgement is the ABSOLUTE colour of the ball, not the ratio v (the director:
        # v cannot see the composition t*B + (1-t)*C0, it gives false numbers in both directions). Mean
        # |C1_2D - C1_VPX| in sRGB 0..255 inside the inner 70% of the disc, the two crops brought to the same
        # scale; the same measure on O1 (ball in the open, no see-through part in front) is the base, because the
        # ball of the 2D game is not the very ball of VPX. A point is WRONG when err(C1) > err(O1) + 12.
        vcx, vcy, vr = meta["centro"][0] - meta["x0"], meta["centro"][1] - meta["y0"], meta["raggio"]
        # R17J: the new export writes the VPX photos also as 8 bit sRGB (same Tonemap and same bloom of the bake,
        # <nome>_C1/_C0/_O1/_O0.png in vpx/), so the two worlds are compared directly with no exposure guess.
        copie = all((vpx_out / f"{nome}_{k}.png").exists() for k in ("C1", "C0", "O1", "O0"))
        if copie:
            vC1 = read_play2d_srgb(vpx_out / f"{nome}_C1.png")
            vC0 = read_play2d_srgb(vpx_out / f"{nome}_C0.png")
            vO1 = read_play2d_srgb(vpx_out / f"{nome}_O1.png")
            vO0 = read_play2d_srgb(vpx_out / f"{nome}_O0.png")
            bvc, b2c, mask = srgb_pair(vC1, vcx, vcy, vr, s1[y0:y1, x0:x1], p2_cx_crop, p2_cy_crop, p2_radius)
            bvo, b2o, _ = srgb_pair(vO1, vcx, vcy, vr, so1[y0:y1, x0:x1], p2_cx_crop, p2_cy_crop, p2_radius)
            bvc0, b2c0, _ = srgb_pair(vC0, vcx, vcy, vr, s0[y0:y1, x0:x1], p2_cx_crop, p2_cy_crop, p2_radius)
            bvo0, _, _ = srgb_pair(vO0, vcx, vcy, vr, so1[y0:y1, x0:x1], p2_cx_crop, p2_cy_crop, p2_radius)
            err_c1 = mean_abs(b2c, bvc, mask)
            err_o1 = mean_abs(b2o, bvo, mask)
            # R17L: can this point be judged at all? (a) the 3D photo burnt to white, (b) the ball in the open leaves no
            # contrast in the 3D photo. Both are properties of the VPX photo, not of the 2D game.
            bianchi = white_fraction(bvc)
            aperto_vpx = mean_abs(bvo, bvo0, mask)
            spazio = "sRGB"
        else:
            gain = exposure_gain(s0[y0:y1, x0:x1], vpx_imgs[1])
            err_c1, b2c, bvc, mask = colour_error(gain, s1[y0:y1, x0:x1], vpx_imgs[0], p2_cx_crop, p2_cy_crop, p2_radius, vcx, vcy, vr)
            err_o1, b2o, bvo, _ = colour_error(gain, so1[y0:y1, x0:x1], vpx_imgs[2], p2_cx_crop, p2_cy_crop, p2_radius, vcx, vcy, vr)
            # the same gain on C0, so that the "visible / hidden" measure lives in the same space in both worlds
            bvc0 = box_crop(resample_rgb((srgb_encode(vpx_imgs[1][..., :3] * gain) * 255.0).astype(np.uint8),
                                        32.0 / max(vr, 1e-6)).astype(np.float64), vcx * 32.0 / max(vr, 1e-6), vcy * 32.0 / max(vr, 1e-6), bvc.shape[0])
            b2c0 = box_crop(resample_rgb(s0[y0:y1, x0:x1], 32.0 / max(p2_radius, 1e-6)).astype(np.float64),
                            p2_cx_crop * 32.0 / max(p2_radius, 1e-6), p2_cy_crop * 32.0 / max(p2_radius, 1e-6), bvc.shape[0])
            bvo0 = box_crop(resample_rgb((srgb_encode(vpx_imgs[3][..., :3] * gain) * 255.0).astype(np.uint8),
                                         32.0 / max(vr, 1e-6)).astype(np.float64), vcx * 32.0 / max(vr, 1e-6), vcy * 32.0 / max(vr, 1e-6), bvc.shape[0])
            bianchi = white_fraction(bvc)
            aperto_vpx = mean_abs(bvo, bvo0, mask)
            spazio = "sRGB (guadagno stimato)"
        # R17L: NIET OK NI SBAGLIATO where the photo cannot carry the measure (counted apart in the final row).
        non_misurabile = ""
        if bianchi > BIANCO_MAX:
            non_misurabile = f"foto VPX bruciata ({100.0 * bianchi:.0f}% di pixel bianchi)"
        elif aperto_vpx < O1_O0_MIN:
            non_misurabile = f"pallina all'aperto senza contrasto in VPX (|O1-O0| {aperto_vpx:.1f})"
        # R17J: is the ball VISIBLE or HIDDEN in each world? Mean |C1 - C0| inside the disc: the ball is the only
        # difference between the two photos (the lights are held still), so a hidden ball leaves ~0.
        h_vpx = mean_abs(bvc, bvc0, mask)
        h_2d = mean_abs(b2c, b2c0, mask)
        vis_vpx = h_vpx >= VISIBILE
        vis_2d = h_2d >= VISIBILE
        bad = (not non_misurabile) and (err_c1 > err_o1 + 12.0 or vis_vpx != vis_2d)
        ramo = ramo_dal_registro(registro_p2, p["x"], p["y"], p["z"], True)
        misure[nome] = {
            "nome": nome, "cat": p["cat"], "x": p["x"], "y": p["y"], "z": p["z"],
            "v_vpx": round(v_vpx, 4), "v_2d": round(v_2d, 4), "diff_v": round(diff, 4),
            "err_c1": round(err_c1, 2), "err_o1": round(err_o1, 2),
            "c1c0_vpx": round(h_vpx, 2), "c1c0_2d": round(h_2d, 2),
            "vis_vpx": bool(vis_vpx), "vis_2d": bool(vis_2d),
            "sbagliato": bool(bad), "spazio": spazio, "ramo": ramo,
            "disco_nullo": n_disk_zero,
            "bianchi": round(float(bianchi), 3), "aperto_vpx": round(float(aperto_vpx), 2),
            "non_misurabile": non_misurabile,
        }
        if p["cat"] == "speciale":  # collage of the two special points, kept from R17H
            salva_ritaglio(out / f"ritagli_{int(round(p['x']))}.png", bvc, b2c)
        esito = f"NON MISURABILE ({non_misurabile})" if non_misurabile else ("SBAGLIATO" if bad else "ok")
        print(f"{nome}: err C1 {err_c1:.1f} O1 {err_o1:.1f}, |C1-C0| VPX {h_vpx:.1f} 2D {h_2d:.1f}, bianchi {100.0 * bianchi:.0f}%, "
              f"|O1-O0| VPX {aperto_vpx:.1f} ({'visibile' if vis_vpx else 'nascosta'} / {'visibile' if vis_2d else 'nascosta'}) {esito}")

    # R17J: the measures of the lots are kept in risultati.json, so a run of a few points at a time adds up to one table
    tutto = {}
    if risultati_p.exists():
        try:
            tutto = json.loads(risultati_p.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            tutto = {}
    tutto.update(misure)
    risultati_p.write_text(json.dumps(tutto, indent=1, sort_keys=True), encoding="utf-8")
    return riassunto(pkg, out, risultati_p)


def salva_ritaglio(dest: Path, bv: np.ndarray, b2: np.ndarray):
    """R17J: VPX C1 | 2D C1, 4x NEAREST, as the director asked for the worst points."""
    sep = np.full((bv.shape[0], 3, 3), 255, dtype=np.uint8)
    big = np.concatenate([np.clip(bv, 0, 255).astype(np.uint8), sep, np.clip(b2, 0, 255).astype(np.uint8)], axis=1)
    Image.fromarray(big, "RGB").resize((big.shape[1] * 4, big.shape[0] * 4), Image.NEAREST).save(dest)


def riassunto(pkg: "Package", out: Path, risultati_p: Path) -> int:
    """R17J: table of every point measured so far (also in the previous lots), the map, the collages of the 5 worst
    points and the final row N, OK, SBAGLIATI, PEGGIORE. No table or part name (D-029)."""
    if not risultati_p.exists():
        print(f"nessuna misura in {risultati_p}")
        return 2
    tutto = json.loads(risultati_p.read_text(encoding="utf-8"))
    righe = sorted(tutto.values(), key=lambda r: (r["cat"], r["nome"]))
    # R17L: points of a list written before this option have no "non_misurabile" key: default to "measurable".
    for r in righe:
        r.setdefault("non_misurabile", "")
        r.setdefault("bianchi", 0.0)
        r.setdefault("aperto_vpx", 0.0)
    quali = []
    for r in righe:
        for cat in ("speciale", "griglia", "libero", "opaco"):
            if r["cat"] == cat:
                quali.append(r)
                break
        else:
            quali.append(r)
    with open(out / "pallina_confronto.txt", "w", encoding="utf-8") as f:
        f.write("# R17L: giudizio sul COLORE ASSOLUTO in sRGB 0..255 (disco interno 70%); v solo informativo\n")
        f.write("# visibile/nascosta: media |C1-C0| nel disco, < 3 = nascosta, in ciascuno dei due mondi\n")
        f.write("# NON MISURABILE: > 20% di pixel bianchi puri (>=250 in tutti i canali) nella foto VPX C1, oppure |O1-O0| in VPX < 3\n")
        f.write("# nome cat x y z v_VPX v_2D |diff_v| err_C1 err_O1 |C1-C0|_VPX |C1-C0|_2D bianchi% |O1-O0|_VPX vista_VPX vista_2D esito\n")
        for r in quali:
            esito = "NONMISURABILE" if r["non_misurabile"] else ("SBAGLIATO" if r["sbagliato"] else "ok")
            f.write(f"{r['nome']} {r['cat']} {r['x']} {r['y']} {r['z']} {r['v_vpx']:.4f} {r['v_2d']:.4f} {r['diff_v']:.4f} "
                    f"{r['err_c1']:.1f} {r['err_o1']:.1f} {r['c1c0_vpx']:.1f} {r['c1c0_2d']:.1f} "
                    f"{100.0 * r['bianchi']:.0f} {r['aperto_vpx']:.1f} "
                    f"{'visibile' if r['vis_vpx'] else 'nascosta'} {'visibile' if r['vis_2d'] else 'nascosta'} {esito}\n")
        n = len(quali)
        nonmis = [r for r in quali if r["non_misurabile"]]
        sbagliati = [r for r in quali if r["sbagliato"]]
        misurabili = [r for r in quali if not r["non_misurabile"]]
        peggiore = max((r["err_c1"] for r in misurabili), default=0.0)
        f.write(f"# N {n}, OK {n - len(sbagliati) - len(nonmis)}, SBAGLIATI {len(sbagliati)}, NON MISURABILI {len(nonmis)}, PEGGIORE {peggiore:.1f}\n")
        f.write("# criterio: SBAGLIATO se err_C1 > err_O1 + 12, oppure visibile/nascosta diversa fra VPX e 2D (solo fra i misurabili)\n")
        for r in nonmis:
            f.write(f"# NON MISURABILE {r['nome']} ({r['cat']}): {r['non_misurabile']}\n")
        for r in sbagliati:
            f.write(f"# SBAGLIATO {r['nome']} ({r['cat']}): err_C1 {r['err_c1']:.1f} err_O1 {r['err_o1']:.1f}, "
                    f"|C1-C0| VPX {r['c1c0_vpx']:.1f} 2D {r['c1c0_2d']:.1f}, ramo: {r['ramo'] or 'non disponibile'}\n")

    # map of the bake: green = ok, red = wrong
    map_img = np.zeros((pkg.h, pkg.w, 3), dtype=np.uint8)
    for r in quali:
        px, py = pkg.table_to_pixel(r["x"], r["y"], r["z"])
        xi, yi = int(round(px)), int(round(py))
        if 0 <= xi < pkg.w and 0 <= yi < pkg.h:
            colore = (230, 230, 60) if r["non_misurabile"] else (255, 60, 60) if r["sbagliato"] else (60, 255, 60)
            map_img[max(0, yi - 2):yi + 3, max(0, xi - 2):xi + 3] = colore
    Image.fromarray(map_img, "RGB").save(out / "pallina_mappa.png")

    # collages of the 5 worst points: VPX C1 | 2D C1 (4x). The crops are rebuilt from the photos in the banco.
    # R17L: only among the MEASURABLE points: a burnt photo is not a defect of the 2D game.
    play_out = out / "play2d"
    vpx_out = out / "vpx"
    for k, r in enumerate(sorted(misurabili, key=lambda z: -z["err_c1"])[:5], 1):
        nome = r["nome"]
        try:
            with open(vpx_out / f"{nome}.json", encoding="utf-8") as f:
                meta = json.load(f)
            vC1 = read_play2d_srgb(vpx_out / f"{nome}_C1.png")
            s1 = read_play2d_srgb(play_out / f"{nome}_C1.png")
            with open(play_out / f"{nome}_pos.json", encoding="utf-8") as f:
                pos = json.load(f)
            cx, cy, rp = float(pos["centro_px"][0]), float(pos["centro_px"][1]), float(pos["raggio_px"])
            m = max(6.0, rp * 0.6)
            x0, y0 = max(0, int(cx - rp - m)), max(0, int(cy - rp - m))
            crop2 = s1[y0:int(cy + rp + m), x0:int(cx + rp + m)]
            bv, b2, _ = srgb_pair(vC1, meta["centro"][0] - meta["x0"], meta["centro"][1] - meta["y0"], meta["raggio"],
                                  crop2, cx - x0, cy - y0, rp)
            salva_ritaglio(out / f"peggiore_{k}_{nome}.png", bv, b2)
        except (OSError, KeyError, ValueError) as e:
            print(f"ritaglio {nome}: non scritto ({e})")

    n = len(quali)
    nonmis = [r for r in quali if r["non_misurabile"]]
    sbagliati = [r for r in quali if r["sbagliato"]]
    peggiore = max((r["err_c1"] for r in misurabili), default=0.0)
    print(f"N {n}, OK {n - len(sbagliati) - len(nonmis)}, SBAGLIATI {len(sbagliati)}, NON MISURABILI {len(nonmis)}, PEGGIORE {peggiore:.1f}")
    for r in nonmis:
        print(f"  NON MISURABILE {r['nome']}: {r['non_misurabile']}")
    for r in sbagliati:
        print(f"  SBAGLIATO {r['nome']}: err C1 {r['err_c1']:.1f} vs O1 {r['err_o1']:.1f}, |C1-C0| VPX {r['c1c0_vpx']:.1f} "
              f"2D {r['c1c0_2d']:.1f}, ramo: {r['ramo'] or 'non disponibile'}")
    return 1 if sbagliati else 0


if __name__ == "__main__":
    sys.exit(main())
