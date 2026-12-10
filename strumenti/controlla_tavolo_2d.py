#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
"""controlla_tavolo_2d.py - R18E (07/12/2026), comparison scale fixed in R18F

Is everything VPX draws present in the 2D package (or declared)?

The tool takes a photo of the WHOLE table in both worlds, with the same camera and the same light state, and compares
them pixel by pixel. R18F: the comparison is made on the grid of the WINDOW of the 2D game (the resolution the player
sees), the 3D photo being reduced to it by area average; `--scala cotta` keeps the old method (the 2D photo enlarged to
the grid of the bake, the pixels of fondo.png), which turned every contour into a ring of «differences»:

  * VPX 3D: the whole frame drawn by the real VPX renderer with the camera and the size of the bake, converted to 8 bit
    sRGB with the very Tonemap() and the very bloom of the bake (test step «schermo» of Export2D, off by default, see
    VPX_EXPORT2D_SCHERMO). No ball in the photo.
  * Play2D: the playfield window of the 2D game, without ball (test switch PLAY2D_FOTO_TAVOLO, off by default), cut to
    the rectangle where the baked frame lands (the numbers the renderer itself writes: window size and the fit factors
    it uses to keep the proportions of the baked images).

Three states of light, identical in the two worlds:
  (a) «spente»    every light out (the state of fondo.png: a static prepass frame draws no light);
  (b) «accese»    every light at its OWN full level (m_intensity * m_intensity_scale, the level the table gives it, the
                  same formula on both sides: not a maximum invented here);
  (c) «gioco»     a light state recorded from the running game (PLAY2D_STATO_LUCI) and replayed in both worlds, so the
                  same instant of the game is shown on both sides (lights only: no ball on either side).

For every state the differences are grouped into ZONES (connected components of the pixels whose difference is over the
declared threshold and whose area is at least --min-zona pixels) and every zone is reported with the piece of the table
that covers it: the rectangles come from the package itself (the sprite rectangles of play2d.json, which are in baked
pixels, and, for the pieces the package does not draw, from the geometry of tavolo/parts/*.json projected with the camera
of the bake). Nothing here knows a table or a piece name (D-029): every choice is made from the package.

Output in --uscita:
  completezza.txt                     the tables of the three states, with the final row of each state
  completezza_mappa_<stato>.png       the zones coloured over fondo.png
  zone_peggiori_<stato>.png           VPX | 2D crops (3x) of the 15 biggest zones, for the director
  zone_<stato>.json                   every zone of that state with its pieces (for other tools)

Usage:
    controlla_tavolo_2d.py --tavolo <table.vpx> --pacchetto <table_2d> --uscita <bench> \
        --programma <VPinballX_BGFX> --impostazioni <impostazioni_export> \
        [--profilo editor_dallalto_redmi] [--stati spente,accese,gioco] [--registra-gioco 240]
        [--soglia 24] [--min-zona 30] [--timeout 600] [--foto] [--solo-foto-forzate ...]

Exit status: 0 when the measurement completed (it is a measuring tool, not a pass/fail test).
"""
from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

# ---------------------------------------------------------------------------------------------------------------------
# Numeric helpers
# ---------------------------------------------------------------------------------------------------------------------


def srgb(p: Path) -> np.ndarray:
    """8 bit sRGB photo (0..255, float64) with three channels."""
    return np.asarray(Image.open(p).convert("RGB"), dtype=np.float64)


class Pacchetto:
    """The 2D package: bake size, camera of the bake, sprites and the pieces declared as hidden."""

    def __init__(self, folder: Path):
        self.folder = folder
        with open(folder / "play2d.json", encoding="utf-8") as f:
            self.p2 = json.load(f)
        self.w = int(self.p2["larghezza"])
        self.h = int(self.p2["altezza"])
        self.cam = np.array(self.p2["camera"], dtype=np.float64)
        self.inv_vp = np.array(self.p2["inv_vp"], dtype=np.float64).reshape(4, 4)
        self.vp = np.linalg.inv(self.inv_vp)
        self.z_near = float(self.p2.get("z_vicino", -1.0))
        self.parti = self.p2.get("parti", [])
        self.nascoste = {str(p.get("nome", "")): str(p.get("motivo", "")) for p in self.p2.get("parti_nascoste", [])}
        # The table area of the bake (the rectangle the editor cuts out of fondo.png), when the package says it
        self.left, self.top, self.right, self.bottom = 0.0, 0.0, float(self.w), float(self.h)
        ej = folder / "editor2d.json"
        if ej.exists():
            try:
                with open(ej, encoding="utf-8") as f:
                    bordi = json.load(f).get("tavolo", {}).get("bordi", [])
                if len(bordi) >= 4:
                    self.left, self.top, self.right, self.bottom = (float(x) for x in bordi[:4])
            except (OSError, ValueError):
                pass

    def pixel(self, x: float, y: float, z: float = 0.0) -> tuple[float, float]:
        """Table point -> pixel of the baked frame (same ray and convention as the bake, see Export2D::BakeFinal)."""
        q = np.zeros(4, dtype=np.float64)
        for k in range(4):
            q[k] = x * self.vp[0, k] + y * self.vp[1, k] + z * self.vp[2, k] + self.vp[3, k]
        return (q[0] / q[3] + 1.0) * 0.5 * self.w, (1.0 - q[1] / q[3]) * 0.5 * self.h


def bbox_proiettato(pkg: Pacchetto, x0: float, y0: float, x1: float, y1: float, z0: float = 0.0, z1: float = 0.0):
    """Rectangle in baked pixels of a box of the table (the camera of the bake sees the table almost from above)."""
    xs, ys = [], []
    for x in (x0, x1):
        for y in (y0, y1):
            for z in (z0, z1):
                px, py = pkg.pixel(x, y, z)
                xs.append(px)
                ys.append(py)
    if not xs or not all(math.isfinite(v) for v in xs + ys):
        return None
    xa, xb = min(xs), max(xs)
    ya, yb = min(ys), max(ys)
    return (int(math.floor(xa)), int(math.floor(ya)), int(math.ceil(xb)), int(math.ceil(yb)))


# ---------------------------------------------------------------------------------------------------------------------
# Inventory of the pieces of the table
# ---------------------------------------------------------------------------------------------------------------------

# VPX part type -> readable category (the same names the package uses for its sprites where it has them)
TIPO = {
    "light": "luce", "flasher": "flasher", "primitive": "primitiva", "ramp": "rampa", "surface": "parete",
    "rubber": "gomma", "bumper": "bumper", "flipper": "paletta", "trigger": "trigger", "kicker": "kicker",
    "gate": "cancello", "spinner": "spinner", "hittarget": "bersaglio", "plunger": "lanciatore", "decal": "decal",
    "timer": "timer", "lightseq": "sequenza", "partgroup": "gruppo", "textbox": "testo",
}
# Pieces that draw nothing themselves at rest (a light sequence, a group, a timer, a piece of text): left out of the
# attribution of a zone, they would only make the answer noisier.
NON_DISEGNA = {"timer", "lightseq", "partgroup"}


def riquadro_tavolo(t: dict):
    """Bounding box in table units of a part of tavolo/parts/*.json, from its own geometry (no table or part name).

    The points of the piece are its dragpoints (the shape of a wall, a ramp, a light, a flasher...) plus its centre or
    position; the box then grows by the size the piece declares (its radius / length / width), so a light keeps its glow
    and a spinner its length. It is a generous box on purpose: the attribution of a zone only needs to know which pieces
    could be there."""
    tipo = str(t.get("$type", ""))
    pts = []
    pos = t.get("position")
    if isinstance(pos, dict) and "x" in pos and "y" in pos:
        pts.append((float(pos["x"]), float(pos["y"])))
    c = t.get("center")
    if isinstance(c, dict) and "x" in c and "y" in c:
        pts.append((float(c["x"]), float(c["y"])))
    for dp in t.get("dragpoints") or []:
        cc = dp.get("center") if isinstance(dp, dict) else None
        if isinstance(cc, dict) and "x" in cc and "y" in cc:
            pts.append((float(cc["x"]), float(cc["y"])))
    if not pts:
        return None
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    pad = 0.0

    def num(key, default=0.0):
        try:
            return float(t.get(key, default) or default)
        except (TypeError, ValueError):
            return default

    if tipo == "light":
        pad = max(num("radius"), num("mesh_radius") * 2.0)
    elif tipo in ("bumper", "trigger", "kicker"):
        pad = num("radius")
    elif tipo in ("spinner", "gate", "flipper"):
        pad = num("length")
    elif tipo == "plunger":
        pad = num("width") * 0.5 + num("stroke")
    elif tipo == "ramp":
        pad = max(num("width_top"), num("width_bottom")) * 0.5
    elif tipo == "rubber":
        pad = num("thickness")
    elif tipo in ("hittarget", "primitive"):
        size = t.get("size") or {}
        if isinstance(size, dict):
            pad = max(abs(float(size.get("x", 0) or 0)), abs(float(size.get("y", 0) or 0))) * 0.75
        else:
            pad = 0.0
    elif tipo == "flasher":
        pad = 0.0  # its dragpoints are the picture, exactly
    z0 = 0.0
    z1 = max(num("height"), num("height_top"), num("height_bottom"))
    return (min(xs) - pad, min(ys) - pad, max(xs) + pad, max(ys) + pad, z0, z1)


def inventario(pkg: Pacchetto) -> list[dict]:
    """Every piece of the table with the two rectangles that matter: where the 2D package draws it (its sprites) and
    where its own geometry says it is (projected with the camera of the bake). Joined by name."""
    pezzi: dict[str, dict] = {}
    for p in pkg.parti:
        nome = str(p.get("nome", ""))
        if not nome:
            continue
        e = pezzi.setdefault(nome, {"nome": nome, "sprite": [], "tipi": set()})
        e["tipi"].add(str(p.get("tipo", "")))
        for fr in p.get("fotogrammi") or []:
            try:
                w, h = int(fr.get("w", 0)), int(fr.get("h", 0))
                x, y = float(fr.get("x", 0)), float(fr.get("y", 0))
            except (TypeError, ValueError):
                continue
            if w > 0 and h > 0:
                e["sprite"].append((x, y, x + w, y + h))
    # geometry of the table
    cart = pkg.folder / "tavolo" / "parts"
    if cart.is_dir():
        for f in sorted(cart.glob("*.json")):
            try:
                with open(f, encoding="utf-8") as fh:
                    t = json.load(fh)
            except (OSError, ValueError):
                continue
            if not isinstance(t, dict):
                continue
            nome = f.stem
            tipo = str(t.get("$type", ""))
            e = pezzi.setdefault(nome, {"nome": nome, "sprite": [], "tipi": set()})
            e["tipo_vpx"] = tipo
            e["categoria"] = TIPO.get(tipo, tipo or "?")
            r = riquadro_tavolo(t)
            if r:
                bb = bbox_proiettato(pkg, r[0], r[1], r[2], r[3], r[4], r[5])
                if bb:
                    e["geometria"] = bb
            if t.get("visible") is False:
                e["invisibile"] = True
            if not t.get("ui_visible", True):
                e["invisibile_editor"] = True
    for nome, e in pezzi.items():
        e.setdefault("categoria", TIPO.get(sorted(e["tipi"])[0] if e["tipi"] else "", sorted(e["tipi"])[0] if e["tipi"] else "?"))
        spr = e.get("sprite") or []
        if spr:
            e["rect2d"] = (min(s[0] for s in spr), min(s[1] for s in spr), max(s[2] for s in spr), max(s[3] for s in spr))
            e["sprite_px"] = max(int((s[2] - s[0]) * (s[3] - s[1])) for s in spr)
        e["ha_sprite"] = bool(spr)
        e["nascosto"] = pkg.nascoste.get(nome, "")
    return sorted(pezzi.values(), key=lambda e: e["nome"])


# ---------------------------------------------------------------------------------------------------------------------
# Photos
# ---------------------------------------------------------------------------------------------------------------------


def run_cmd(argv: list[str], env: dict, cwd: Path, timeout: int, log: Path) -> int:
    with open(log, "a", encoding="utf-8") as lf:
        lf.write("+ " + " ".join(argv) + "\n")
    cp = subprocess.run(argv, cwd=str(cwd), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    with open(log, "ab") as lf:
        lf.write(cp.stdout or b"")
    return cp.returncode


def standard_view_ini(path: Path):
    """Neutral table view: the camera that matters is the one of the bake, computed by the export itself."""
    lines = ["[TableOverride]"]
    for m in ("DT", "FSS"):
        for kv in ("Mode=0", "LookAt=0", "FOV=1", "Layback=0", "Rotation=0", "ScaleX=1", "ScaleY=1", "ScaleZ=1",
                   "PlayerX=0", "PlayerY=0", "PlayerZ=0", "HOfs=0", "VOfs=0"):
            k, v = kv.split("=", 1)
            lines.append(f"View{m}{k} = {v}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def foto_3d(args, pkg: Pacchetto, banco: Path, stati: list[dict], prova_vpx: Path, visuale: Path, out: Path) -> int:
    """One run of VPX: the whole table, the camera and the size of the bake, one picture per light state."""
    vpx = out / "vpx"
    vpx.mkdir(parents=True, exist_ok=True)
    spec = {"attesa": 24, "uscita": str(vpx), "stati": stati}
    f_spec = out / "schermo_3d.json"
    f_spec.write_text(json.dumps(spec, indent=1), encoding="utf-8")
    env = os.environ.copy()
    env["VPX_EXPORT2D"] = str(vpx)
    env["VPX_EXPORT2D_PASSO"] = "schermo"
    env["VPX_EXPORT2D_SCHERMO"] = str(f_spec)
    env["VPX_EXPORT2D_MEMORIA_MB"] = env.get("VPX_EXPORT2D_MEMORIA_MB", "512")
    argv = ["timeout", str(args.timeout), "nice", "-n", "10", str(args.programma),
            "-PrefPath", str(args.impostazioni), "-Ini", str(args.profilo_file if args.profilo_file is not None else args.impostazioni / f"{args.profilo}.ini"),
            "-TableIni", str(visuale), "-Play", str(prova_vpx)]
    return run_cmd(argv, env, out, args.timeout + 60, out / "vpx_run.log")


def foto_2d(args, pkg: Pacchetto, banco: Path, stati: list[dict], prova_vpx: Path, out: Path,
            stato_registrato: Path | None = None) -> int:
    """One run of Play2D: the playfield window of the 2D game, the same light states, no ball."""
    g2d = out / "gioco2d"
    g2d.mkdir(parents=True, exist_ok=True)
    spec = {"attesa": 90, "uscita": str(g2d), "stati": stati}
    f_spec = out / "schermo_2d.json"
    f_spec.write_text(json.dumps(spec, indent=1), encoding="utf-8")
    ini = out / "play2d.ini"
    ini.write_text(f"[Player]\nPlay2DMode = 2\nPlayfieldWidth = {pkg.w}\nPlayfieldHeight = {pkg.h}\n"
                   f"AAFactor = 1\nShowFPS = 0\n", encoding="utf-8")
    env = os.environ.copy()
    env["PLAY2D_FOTO_TAVOLO"] = str(f_spec)
    env["PLAY2D_ATTESA"] = env.get("PLAY2D_ATTESA", "120")
    if stato_registrato is not None:
        env["PLAY2D_STATO_LUCI"] = str(stato_registrato)
    argv = ["timeout", str(args.timeout), "nice", "-n", "10", str(args.programma),
            "-PrefPath", str(args.impostazioni), "-Ini", str(args.profilo_file if args.profilo_file is not None else args.impostazioni / f"{args.profilo}.ini"),
            "-TableIni", str(ini), "-Play", str(prova_vpx)]
    return run_cmd(argv, env, out, args.timeout + 60, out / "play2d_run.log")


def registra_stato(args, pkg: Pacchetto, banco: Path, prova_vpx: Path, out: Path) -> Path | None:
    """Records the light state of the running game in Play2D (state «libere», nothing forced) and returns the file."""
    stato = out / "stato_gioco.txt"
    if stato.exists():
        stato.unlink()
    rc = foto_2d(args, pkg, banco, [{"nome": "gioco", "libere": 1}], prova_vpx, out, stato_registrato=stato)
    if rc != 0 or not stato.exists():
        print(f"registrazione dello stato di gioco non riuscita (uscita {rc})")
        return None
    luci = 0
    for riga in stato.read_text(encoding="utf-8", errors="replace").splitlines():
        if riga.startswith("foto ") and " luce " in riga:
            luci += 1
    print(f"stato di gioco registrato: {luci} luci in {stato}")
    return stato if luci else None


# ---------------------------------------------------------------------------------------------------------------------
# Zones of difference
# ---------------------------------------------------------------------------------------------------------------------


def componenti(mask: np.ndarray, diff: np.ndarray, firmato: np.ndarray, area_min: int) -> tuple[list[dict], np.ndarray]:
    """Connected components (4 neighbours) of `mask`, at least `area_min` pixels, with their numbers.

    Runs of True pixels per row joined by a union-find: on a frame of the bake (2 million pixels) it takes a second,
    while a per-pixel scan in Python would take minutes. Returns the zones sorted by area and a label image (-1 = none).
    """
    h, w = mask.shape
    parent: list[int] = []

    def radice(i: int) -> int:
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    def unisci(a: int, b: int) -> None:
        ra, rb = radice(a), radice(b)
        if ra != rb:
            parent[ra] = rb

    runs: list[tuple[int, int, int]] = []
    per_riga: list[list[int]] = []
    for y in range(h):
        riga = mask[y]
        if not riga.any():
            per_riga.append([])
            continue
        d = np.diff(np.concatenate(([0], riga.view(np.int8), [0])))
        inizi = np.flatnonzero(d == 1)
        fini = np.flatnonzero(d == -1)
        ids = []
        for a, b in zip(inizi, fini):
            parent.append(len(runs))
            runs.append((y, int(a), int(b)))
            ids.append(len(runs) - 1)
        per_riga.append(ids)
    for y in range(1, h):
        cur, prev = per_riga[y], per_riga[y - 1]
        i = j = 0
        while i < len(cur) and j < len(prev):
            cy0, cy1 = runs[cur[i]][1], runs[cur[i]][2]
            py0, py1 = runs[prev[j]][1], runs[prev[j]][2]
            if py1 <= cy0:
                j += 1
                continue
            if cy1 <= py0:
                i += 1
                continue
            unisci(cur[i], prev[j])
            if cy1 < py1:
                i += 1
            else:
                j += 1
    # sums per component (over the runs, so the expensive part stays in numpy)
    info: dict[int, dict] = {}
    for k, (y, x0, x1) in enumerate(runs):
        r = radice(k)
        blocco = diff[y, x0:x1]
        f = firmato[y, x0:x1]
        e = info.get(r)
        if e is None:
            info[r] = {"area": x1 - x0, "x0": x0, "x1": x1, "y0": y, "y1": y + 1,
                       "somma": float(blocco.sum()), "massimo": float(blocco.max()),
                       "firmato": float(f.sum()), "righe": [(y, x0, x1)]}
        else:
            e["area"] += x1 - x0
            e["x0"] = min(e["x0"], x0)
            e["x1"] = max(e["x1"], x1)
            e["y0"] = min(e["y0"], y)
            e["y1"] = max(e["y1"], y + 1)
            e["somma"] += float(blocco.sum())
            e["massimo"] = max(e["massimo"], float(blocco.max()))
            e["firmato"] += float(f.sum())
            e["righe"].append((y, x0, x1))
    tenute = [e for e in info.values() if e["area"] >= area_min]
    tenute.sort(key=lambda e: -e["area"])
    for n, e in enumerate(tenute):
        e["n"] = n
        e["media"] = e["somma"] / max(1, e["area"])
        e["segno"] = e["firmato"] / max(1, e["area"])
        e["cx"] = (e["x0"] + e["x1"]) / 2.0
        e["cy"] = (e["y0"] + e["y1"]) / 2.0
    lab = np.full((h, w), -1, dtype=np.int32)
    for e in tenute:
        for (y, x0, x1) in e["righe"]:
            lab[y, x0:x1] = e["n"]
    return tenute, lab


# ---------------------------------------------------------------------------------------------------------------------
# Which piece is in a zone
# ---------------------------------------------------------------------------------------------------------------------


def pezzi_della_zona(z: dict, pezzi: list[dict], massimo: int = 3) -> list[dict]:
    """The pieces that can be in a zone: first the ones whose rectangle holds the centre of the zone, then by how much
    of the zone they cover. The rectangle is where the package DRAWS the piece (its sprite rectangles, in baked pixels);
    the pieces the package does not draw fall back on their own geometry, projected with the camera of the bake."""
    zx0, zy0, zx1, zy1 = z["x0"], z["y0"], z["x1"], z["y1"]
    area_zona = max(1, (zx1 - zx0) * (zy1 - zy0))
    cand = []
    for e in pezzi:
        if e.get("tipo_vpx") in NON_DISEGNA and not e.get("ha_sprite"):
            continue
        r = e.get("rect2d") or e.get("geometria")
        if not r:
            continue
        x0, y0, x1, y1 = r
        ox = min(x1, zx1) - max(x0, zx0)
        oy = min(y1, zy1) - max(y0, zy0)
        if ox <= 0 or oy <= 0:
            continue
        dentro = 0 if (x0 <= z["cx"] <= x1 and y0 <= z["cy"] <= y1) else 1
        copertura = (ox * oy) / area_zona
        # a drawing rectangle is a much better witness than a geometry box, and a small piece better than a huge wall
        tipo_r = 0 if e.get("rect2d") else 1
        cand.append((dentro, tipo_r, -copertura, e))
    cand.sort(key=lambda c: (c[0], c[1], c[2]))
    return [c[3] for c in cand[:massimo]]


def motivo(stato: str, z: dict, pezzi: list[dict]) -> str:
    """Probable reason of a zone, from the data only (state of light, kind of piece, presence of an image in the
    package, which world is brighter). It is a reading of the numbers, not a verdict: the verdict is the director's."""
    if not pezzi:
        return ("nessun pezzo del pacchetto copre la zona: differenza del fondo (tonemap/bloom) o pezzo non "
                "proiettato dal pacchetto")
    p = pezzi[0]
    nome = p["nome"]
    cat = p.get("categoria", "?")
    chiaro = "VPX più chiaro" if z["segno"] > 0 else "2D più chiaro"
    if p.get("nascosto"):
        return f"dichiarato in parti_nascoste: «{p['nascosto']}»"
    if cat == "luce":
        if not p.get("ha_sprite"):
            return "LUCE SENZA SPRITE nel pacchetto: l'immagine della luce non è stata portata"
        if stato == "spente":
            return (f"luce spenta: {chiaro} — il 2D disegna la luce anche da spenta oppure il fondo della luce "
                    f"differisce")
        return (f"luce accesa: {chiaro} — sprite cotto piccolo/di forma o intensità diversa "
                f"(sprite {p.get('sprite_px', 0)} px)")
    if cat == "flasher":
        if not p.get("ha_sprite"):
            return f"flasher senza sprite cotto (disegnato dal vivo, l'opacità dipende dallo stato): {chiaro}"
        return f"flasher cotto: {chiaro} (opacità o forma diverse)"
    if cat in ("primitiva", "rampa", "parete", "gomma", "bersaglio", "cancello", "spinner", "paletta", "bumper",
               "lanciatore", "kicker", "trigger"):
        if not p.get("ha_sprite") and cat != "paletta":
            return f"{cat} non disegnata/o dal pacchetto (nessuno sprite): {chiaro}"
        return f"{cat}: {chiaro} — sprite mancante, spostato o di forma diversa"
    if cat == "decal":
        return f"decal: {chiaro} (immagine o posizione diverse)"
    return f"{cat}: {chiaro}"


# ---------------------------------------------------------------------------------------------------------------------
# Report and images
# ---------------------------------------------------------------------------------------------------------------------


COLORE = {"luce": (235, 60, 60), "flasher": (240, 150, 40), "primitiva": (170, 80, 230), "rampa": (60, 170, 240),
          "parete": (60, 200, 200), "gomma": (200, 200, 60), "bersaglio": (120, 220, 120), "paletta": (240, 110, 200),
          "bumper": (250, 200, 40), "decal": (160, 160, 255)}


def colore_zona(pezzi: list[dict]) -> tuple[int, int, int]:
    if not pezzi:
        return (255, 255, 0)
    return COLORE.get(pezzi[0].get("categoria", ""), (200, 200, 200))


def salva_mappa(dest: Path, fondo: np.ndarray, lab: np.ndarray, zone: list[dict], pezzi: list[dict]):
    """The zones coloured over the bake picture: red = a light, orange = a flasher, violet = a primitive, cyan = a wall,
    yellow = no piece of the package."""
    base = fondo * 0.35
    out = base.copy()
    for z in zone:
        m = lab == z["n"]
        col = colore_zona(z["pezzi"])
        for k in range(3):
            out[..., k][m] = col[k]
    Image.fromarray(np.clip(out, 0, 255).astype(np.uint8), "RGB").save(dest)


def salva_zone_peggiori(dest: Path, vpx: np.ndarray, gioco: np.ndarray, zone: list[dict], n: int = 15,
                        fattore: int = 3):
    """VPX | 2D crops (3x) of the n biggest zones, in a grid, with the area, the piece and the reason written above."""
    if not zone:
        Image.fromarray(np.zeros((64, 320, 3), np.uint8), "RGB").save(dest)
        return
    h, w = vpx.shape[:2]
    scelte = zone[:n]
    riquadri = []
    for z in scelte:
        x0, y0, x1, y1 = z["x0"], z["y0"], z["x1"], z["y1"]
        margine = max(6, int(0.35 * max(x1 - x0, y1 - y0)))
        x0, y0 = max(0, x0 - margine), max(0, y0 - margine)
        x1, y1 = min(w, x1 + margine), min(h, y1 + margine)
        a = np.clip(vpx[y0:y1, x0:x1], 0, 255).astype(np.uint8)
        b = np.clip(gioco[y0:y1, x0:x1], 0, 255).astype(np.uint8)
        sep = np.full((a.shape[0], 2, 3), 255, np.uint8)
        riquadri.append(np.concatenate([a, sep, b], axis=1))
    # three columns, five rows; every cell as tall as the tallest crop of its column
    colonne = 3
    righe = int(math.ceil(len(riquadri) / colonne))
    larghezze = [0] * colonne
    altezze = [[0] * colonne for _ in range(righe)]
    for i, r in enumerate(riquadri):
        c, rr = i % colonne, i // colonne
        larghezze[c] = max(larghezze[c], r.shape[1] * fattore)
        altezze[rr][c] = max(altezze[rr][c], r.shape[0] * fattore)
    testata = 14
    W = sum(larghezze) + 6 * (colonne + 1)
    H = sum(max(r) + testata + 6 for r in altezze) + 6
    tela = np.full((H, W, 3), 24, np.uint8)
    img = Image.fromarray(tela, "RGB")
    dis = ImageDraw.Draw(img)
    y = 6
    for rr in range(righe):
        x = 6
        for c in range(colonne):
            i = rr * colonne + c
            if i >= len(riquadri):
                break
            z = scelte[i]
            p = z["pezzi"][0]["nome"] if z["pezzi"] else "—"
            testo = f"z{z['n'] + 1} {z['area']}px {p[:28]}"
            dis.text((x, y), testo, fill=(255, 255, 255))
            r = riquadri[i]
            grande = Image.fromarray(r, "RGB").resize((r.shape[1] * fattore, r.shape[0] * fattore), Image.NEAREST)
            img.paste(grande, (x, y + testata))
            x += larghezze[c] + 6
        y += max(altezze[rr]) + testata + 6
    img.save(dest)


# ---------------------------------------------------------------------------------------------------------------------
# One state: photos -> difference -> zones -> pieces -> report
# ---------------------------------------------------------------------------------------------------------------------


def su_griglia_cotta(img: np.ndarray, scheda: dict, w: int, h: int) -> tuple[np.ndarray, str]:
    """The photo of Play2D enlarged to the grid of the bake (`--scala cotta`, the method of R18E).

    Kept for the record and to reproduce the numbers of R18E: enlarging the 2D picture turns every 1-2 px contour into a
    ring of «differences», so this is NOT the method used by default any more (see confronto_alla_scala_del_gioco).
    The window of a PC run is smaller than the bake (see riquadro_finestra), so the crop is enlarged with bilinear
    interpolation: the declared scale is in the header of the report."""
    fx = float(scheda.get("fit_x", 1.0))
    fy = float(scheda.get("fit_y", 1.0))
    ow, oh = int(scheda.get("larghezza", img.shape[1])), int(scheda.get("altezza", img.shape[0]))
    if img.shape[1] != ow or img.shape[0] != oh:
        ow, oh = img.shape[1], img.shape[0]
    l = (1.0 - fx) * 0.5 * ow
    t = (1.0 - fy) * 0.5 * oh
    r = l + fx * ow
    b = t + fy * oh
    x0, y0 = int(round(max(0.0, l))), int(round(max(0.0, t)))
    x1, y1 = int(round(min(float(ow), r))), int(round(min(float(oh), b)))
    x1, y1 = max(x0 + 1, x1), max(y0 + 1, y1)
    rit = Image.fromarray(np.clip(img[y0:y1, x0:x1], 0, 255).astype(np.uint8), "RGB")
    scala = f"{rit.width}x{rit.height} -> {w}x{h} (" + ("bilineare" if rit.width < w else "riduzione") + ")"
    rit = rit.resize((w, h), Image.BILINEAR if rit.width < w else Image.LANCZOS)
    return np.asarray(rit, dtype=np.float64), scala


def riquadro_finestra(scheda: dict, larg: int, alt: int) -> tuple[int, int, int, int]:
    """Where the baked frame lands INSIDE the 2D window, in pixels of the photo of the window.

    The game fits the baked images in its window keeping their proportions (bars on the free sides when the window has
    another shape), and the numbers come from the renderer itself (<stato>_schermo.json: larghezza, altezza, fit_x,
    fit_y), never guessed."""
    fx = float(scheda.get("fit_x", 1.0))
    fy = float(scheda.get("fit_y", 1.0))
    ow, oh = int(scheda.get("larghezza", larg)), int(scheda.get("altezza", alt))
    if larg != ow or alt != oh:
        ow, oh = larg, alt
    l = (1.0 - fx) * 0.5 * ow
    t = (1.0 - fy) * 0.5 * oh
    x0 = int(round(max(0.0, l)))
    y0 = int(round(max(0.0, t)))
    x1 = int(round(min(float(ow), l + fx * ow)))
    y1 = int(round(min(float(oh), t + fy * oh)))
    return x0, y0, max(x0 + 1, x1), max(y0 + 1, y1)


def riduci(img: np.ndarray, larg: int, alt: int) -> np.ndarray:
    """A picture reduced to larg x alt with the AREA AVERAGE of the source pixels (PIL BOX).

    This is what the GPU of the 2D game does to the baked images when the window is half the bake: the quad of the bake
    covers the window exactly (fit 1.0), so the sample of the bilinear filter (SF_BILINEAR, see Play2D DrawBakedSprite
    and DrawLightsPass) falls on the border between texels and averages the 2x2 block. Reducing the 3D photo the same way
    puts the two worlds on ONE grid WITHOUT enlarging the 2D picture, so a contour is not turned into a difference."""
    if img.shape[1] == larg and img.shape[0] == alt:
        return img
    return np.asarray(Image.fromarray(np.clip(img, 0, 255).astype(np.uint8), "RGB").resize((larg, alt), Image.BOX),
                      dtype=np.float64)


def confronto_alla_scala_del_gioco(img2d: np.ndarray, scheda: dict, vpx: np.ndarray, fondo: np.ndarray,
                                   w: int, h: int):
    """Both worlds on the grid the player sees (the window of Play2D): the two pictures, the picture of the bake, the
    scale between baked pixels and comparison pixels, and the line that declares how the comparison was made."""
    x0, y0, x1, y1 = riquadro_finestra(scheda, img2d.shape[1], img2d.shape[0])
    gioco = np.clip(img2d[y0:y1, x0:x1], 0, 255).astype(np.float64)
    alt, larg = gioco.shape[0], gioco.shape[1]
    vpxc = riduci(vpx, larg, alt)
    fondoc = riduci(fondo, larg, alt)
    sx, sy = w / float(larg), h / float(alt)
    nota = (f"finestra 2D {img2d.shape[1]}x{img2d.shape[0]}, riquadro della cottura {larg}x{alt} (fit "
            f"{float(scheda.get('fit_x', 1.0)):.3f}/{float(scheda.get('fit_y', 1.0)):.3f}): foto 3D {w}x{h} ridotta "
            f"con la media a blocchi {sx:.3f}x{sy:.3f} (area), nessun ingrandimento del 2D")
    return vpxc, gioco, fondoc, sx, sy, nota


def pezzi_in_scala(pezzi: list[dict], sx: float, sy: float) -> list[dict]:
    """The rectangles of the pieces (in baked pixels) moved to the grid of the comparison."""
    if abs(sx - 1.0) < 1e-9 and abs(sy - 1.0) < 1e-9:
        return pezzi
    out = []
    for e in pezzi:
        c = dict(e)
        for chiave in ("rect2d", "geometria"):
            r = e.get(chiave)
            if r:
                c[chiave] = (r[0] * sx, r[1] * sy, r[2] * sx, r[3] * sy)
        out.append(c)
    return out


def riga_finale(zone: list[dict], px_diversi: int, tot: int, pezzi_per_zona: list[list[dict]]) -> str:
    area_pezzo: dict[str, int] = {}
    for z, pp in zip(zone, pezzi_per_zona):
        chiave = pp[0]["nome"] if pp else "nessun pezzo"
        area_pezzo[chiave] = area_pezzo.get(chiave, 0) + z["area"]
    primi = sorted(area_pezzo.items(), key=lambda kv: -kv[1])[:5]
    elenco = ", ".join(f"{n} ({a} px)" for n, a in primi)
    perc = 100.0 * px_diversi / max(1, tot)
    return f"zone {len(zone)}, pixel diversi {perc:.2f} %, prime 5 per pezzo: {elenco}"


def analizza_stato(stato: str, vpx: np.ndarray, gioco: np.ndarray, fondo: np.ndarray, pkg: Pacchetto,
                   pezzi: list[dict], soglia: float, area_min: int, out: Path, righe: list[str]) -> dict:
    h, w = vpx.shape[:2]
    if gioco.shape[:2] != (h, w) or fondo.shape[:2] != (h, w):
        raise SystemExit(f"griglia del confronto incoerente: 3D {w}x{h}, 2D {gioco.shape[1]}x{gioco.shape[0]}, "
                         f"cottura {fondo.shape[1]}x{fondo.shape[0]}")
    d = np.abs(vpx - gioco)
    diff = d.max(axis=2)
    firmato = (vpx - gioco).mean(axis=2)
    mask = diff >= soglia
    px_diversi = int(mask.sum())
    zone, lab = componenti(mask, diff, firmato, area_min)
    pezzi_per_zona = [pezzi_della_zona(z, pezzi) for z in zone]
    for z, pp in zip(zone, pezzi_per_zona):
        z["pezzi"] = pp
        z["motivo"] = motivo(stato, z, pp)

    righe.append(f"# STATO {stato}")
    righe.append(f"#   pixel diversi (max canale >= {soglia:g}) {px_diversi} su {w * h} = {100.0 * px_diversi / (w * h):.2f} %")
    sens = []
    for s in (soglia, soglia + 12, soglia + 24):
        m = diff >= s
        zz, _ = componenti(m, diff, firmato, area_min)
        sens.append(f"soglia {s:g}: {len(zz)} zone, {int(m.sum())} px")
    righe.append("#   sensibilita': " + " · ".join(sens))
    righe.append("#   n area bbox(x0,y0,x1,y1) diff_media diff_max chi_e_piu_chiaro pezzo(i) tipo sprite motivo")
    for z in zone:
        pp = z["pezzi"]
        primo = pp[0] if pp else None
        pnome = primo["nome"] if primo else "—"
        ptipo = primo.get("categoria", "—") if primo else "—"
        sprite = "si" if (primo and primo.get("ha_sprite")) else ("nascosto" if (primo and primo.get("nascosto")) else "no")
        altri = ", ".join(p["nome"] for p in pp[1:]) if len(pp) > 1 else ""
        chiaro = "VPX" if z["segno"] > 0 else "2D"
        righe.append(f"  z{z['n'] + 1} {z['area']} [{z['x0']},{z['y0']},{z['x1']},{z['y1']}] "
                     f"{z['media']:.0f} {z['massimo']:.0f} {chiaro} {pnome}{(' (' + altri + ')') if altri else ''} "
                     f"{ptipo} {sprite} {z['motivo']}")
    righe.append("#   " + riga_finale(zone, px_diversi, w * h, pezzi_per_zona))
    righe.append("")
    salva_mappa(out / f"completezza_mappa_{stato}.png", fondo, lab, zone, pezzi)
    salva_zone_peggiori(out / f"zone_peggiori_{stato}.png", vpx, gioco, zone)
    dati = []
    for z in zone:
        dati.append({"n": z["n"] + 1, "area": z["area"], "bbox": [z["x0"], z["y0"], z["x1"], z["y1"]],
                     "diff_media": round(z["media"], 1), "diff_max": round(z["massimo"], 1),
                     "segno": round(z["segno"], 1), "motivo": z["motivo"],
                     "pezzi": [{"nome": p["nome"], "categoria": p.get("categoria", ""), "sprite": bool(p.get("ha_sprite")),
                                "nascosto": p.get("nascosto", "")} for p in z["pezzi"]]})
    (out / f"zone_{stato}.json").write_text(json.dumps({"stato": stato, "soglia": soglia, "min_zona": area_min,
                                                       "pixel_diversi": px_diversi, "zone": dati}, indent=1),
                                            encoding="utf-8")
    return {"stato": stato, "zone": len(zone), "px": px_diversi, "sensibilita": sens,
            "riga": riga_finale(zone, px_diversi, w * h, pezzi_per_zona), "zone_dati": zone}


def main() -> int:
    ap = argparse.ArgumentParser(description="completeness of the 2D package against the 3D game, whole table")
    ap.add_argument("--tavolo", required=True, type=Path, help="table .vpx")
    ap.add_argument("--pacchetto", required=True, type=Path, help="folder of the 2D package (play2d.json)")
    ap.add_argument("--uscita", required=True, type=Path, help="bench folder")
    ap.add_argument("--programma", required=True, type=Path, help="VPinballX_BGFX")
    ap.add_argument("--impostazioni", required=True, type=Path, help="PrefPath folder")
    ap.add_argument("--profilo", default="editor_dallalto_redmi")
    ap.add_argument("--profilo-file", type=Path, default=None,
                    help="R21J: full path of the ini to use instead of <impostazioni>/<profilo>.ini (the fitted framing of the bake)")
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--soglia", type=float, default=24.0, help="difference per channel (sRGB 0..255) that makes a pixel different")
    ap.add_argument("--min-zona", type=int, default=30, help="minimum area of a zone, pixels")
    ap.add_argument("--stati", default="spente,accese,gioco", help="states to measure: spente, accese, gioco")
    ap.add_argument("--stati-file", type=Path, default=None,
                    help="JSON list of further states, in the format of the tool: [{\"nome\": \"x\", \"luci\": 1}] or "
                         "[{\"nome\": \"x\", \"una\": \"<luce>\"}] (R18F: one light alone at its own full level, every "
                         "other light out) or [{\"nome\": \"x\", \"stato\": \"<file>\"}]")
    ap.add_argument("--scala", default="gioco", choices=("gioco", "cotta"),
                    help="grid of the comparison: «gioco» = the window of the 2D game, the resolution the player sees, "
                         "the 3D photo reduced by area average (default, R18F); «cotta» = the grid of the bake with the "
                         "2D photo enlarged (the method of R18E, kept to reproduce those numbers)")
    ap.add_argument("--registra-gioco", type=int, default=240, help="frames of the running game recorded for state «gioco»")
    ap.add_argument("--foto", action="store_true", help="use the photos already in the bench (no run)")
    args = ap.parse_args()

    args.tavolo = args.tavolo.resolve()
    args.pacchetto = args.pacchetto.resolve()
    args.programma = args.programma.resolve()
    args.impostazioni = args.impostazioni.resolve()
    out = args.uscita.resolve()
    out.mkdir(parents=True, exist_ok=True)
    pkg = Pacchetto(args.pacchetto)
    pezzi = inventario(pkg)
    print(f"pacchetto {pkg.w}x{pkg.h}, {len(pkg.parti)} sprite, {len(pezzi)} pezzi")

    stati = [s.strip() for s in args.stati.split(",") if s.strip()]
    sconosciuti = [s for s in stati if s not in ("spente", "accese", "gioco")]
    if sconosciuti:
        print(f"stati non riconosciuti: {sconosciuti}")
        return 2
    # R18F: further states given by the caller (one light alone at its full level, a recorded state...). They are added
    # to the same run of the two programs, so one run covers every state.
    extra: list[dict] = []
    if args.stati_file is not None:
        with open(args.stati_file, encoding="utf-8") as f:
            letti = json.load(f)
        for s in letti:
            if not isinstance(s, dict) or not str(s.get("nome", "")):
                print(f"stato senza nome in --stati-file: lo salto ({s})")
                continue
            if not ({"luci", "una", "stato", "libere"} & set(s)):
                print(f"stato '{s.get('nome')}' senza «luci», «una», «stato» o «libere»: lo salto")
                continue
            extra.append(s)
        print(f"stati in piu' da --stati-file: {[s['nome'] for s in extra]}")

    # The bench: the table and its package must sit next to each other for Play2D (it looks for <stem>_2d), and VPX
    # resolves symlinks of the table, so a hard link (or a copy) keeps the path in the bench.
    prova_vpx = out / f"{args.tavolo.stem}.vpx"
    prova_2d = out / f"{args.tavolo.stem}_2d"
    if not args.foto:
        for p in (prova_vpx, prova_2d):
            if p.is_symlink() or p.exists():
                p.unlink()
        try:
            os.link(args.tavolo, prova_vpx)
        except OSError:
            shutil.copy2(args.tavolo, prova_vpx)
        prova_2d.symlink_to(args.pacchetto, target_is_directory=True)
        visuale = out / "visuale.ini"
        standard_view_ini(visuale)

        # state (c): a light state recorded from the running game, replayed in both worlds
        stato_gioco = None
        if "gioco" in stati:
            print("registro lo stato del gioco dal gioco 2D in corsa")
            banco_reg = out / "registrazione"
            banco_reg.mkdir(exist_ok=True)
            stato_gioco = registra_stato(args, pkg, banco_reg, prova_vpx, banco_reg)
            if stato_gioco is None:
                print("stato «gioco» non registrabile: misuro solo (a) e (b), e lo dichiaro nel rapporto")
                stati = [s for s in stati if s != "gioco"]

        spec3d = []
        for s in stati:
            if s == "spente":
                spec3d.append({"nome": s, "luci": 0})
            elif s == "accese":
                spec3d.append({"nome": s, "luci": 1})
            else:
                spec3d.append({"nome": s, "stato": str(stato_gioco)})
        spec3d += [dict(s) for s in extra]
        spec2d = list(spec3d)

        print("foto 3D (intero tavolo)...")
        rc = foto_3d(args, pkg, out, spec3d, prova_vpx, visuale, out)
        if rc != 0 or not (out / "vpx" / "schermo.json").exists():
            print(f"giro 3D non riuscito (uscita {rc}), log {out / 'vpx_run.log'}")
            return 2
        print("foto 2D (intero tavolo)...")
        rc = foto_2d(args, pkg, out, spec2d, prova_vpx, out)
        if rc != 0:
            print(f"giro 2D non riuscito (uscita {rc}), log {out / 'play2d_run.log'}")
            return 2

    # ---------------- measurement ----------------
    with open(out / "vpx" / "schermo.json", encoding="utf-8") as f:
        scheda3d = json.load(f)
    fondo_p = args.pacchetto / "fondo.png"
    fondo = srgb(fondo_p) if fondo_p.exists() else np.zeros((pkg.h, pkg.w, 3))
    righe: list[str] = []
    righe.append("# R18E/R18F - CONTROLLO DI COMPLETEZZA: VPX 3D contro il pacchetto 2D, TUTTO il tavolo")
    righe.append(f"# tavolo: {args.tavolo}")
    righe.append(f"# pacchetto: {args.pacchetto}")
    righe.append(f"# fotogramma cotto: {pkg.w}x{pkg.h} px (camera della cottura, play2d.json)")
    righe.append(f"# foto 3D: Export2D passo «schermo», intero fotogramma, 8 bit sRGB con Tonemap e bloom della cottura,"
                 f" senza pallina ({scheda3d.get('larghezza')}x{scheda3d.get('altezza')})")
    righe.append("# foto 2D: finestra di gioco di Play2D, senza pallina, stessi stati di luce.")
    if args.scala == "gioco":
        righe.append("# SCALA (R18F): confronto alla risoluzione che vede il giocatore, cioe' la finestra di Play2D. La")
        righe.append("#   finestra non puo' essere grande come la cottura: src/renderer/Window.cpp:146-156 riduce la finestra")
        righe.append("#   alla videomode dello schermo (qui 972x2160 chiesti -> 486x1080 ottenuti), e una finestra nascosta o")
        righe.append("#   fuori schermo non aggira il limite (e' la dimensione, non la posizione). Quindi la foto 3D viene")
        righe.append("#   RIDOTTA alla finestra con la media a blocchi dei pixel (PIL BOX), che e' quello che fa la GPU del 2D")
        righe.append("#   campionando la cottura a meta' con SF_BILINEAR su griglia allineata: nessun ingrandimento del 2D,")
        righe.append("#   quindi i contorni non diventano «differenze» (era il difetto di metodo di R18E).")
    else:
        righe.append("# SCALA (metodo di R18E, tenuto per confronto): foto 2D INGRANDITA alla griglia cotta con bilineare.")
        righe.append("#   Gli ingrandimenti trasformano ogni contorno di 1-2 px in un anello di differenze: i numeri di questo")
        righe.append("#   modo NON sono da leggere come difetti del pacchetto.")
    righe.append(f"# pixel diverso = max |VPX - 2D| per canale >= {args.soglia:g} in sRGB 0..255; zona = componente")
    righe.append(f"#   connessa (4 vicini) di almeno {args.min_zona} px NELLA GRIGLIA DEL CONFRONTO, ordinata per area.")
    righe.append("# pezzo = riquadri degli sprite del pacchetto (play2d.json, in pixel cotti, portati alla griglia del")
    righe.append("#   confronto) e, per i pezzi che il pacchetto non disegna, la geometria di tavolo/parts/*.json")
    righe.append("#   proiettata con la camera della cottura. Le aree degli sprite nel testo sono in pixel cotti.")
    righe.append("# «sprite» = il pacchetto ha un'immagine per quel pezzo; «nascosto» = dichiarato in parti_nascoste.")
    righe.append("# motivo = lettura dei numeri (stato di luce, tipo di pezzo, immagine presente, chi è più chiaro), non")
    righe.append("#   un verdetto: il verdetto è del direttore. Nessun nome di tavolo o di pezzo nel codice (D-029).")
    righe.append("")

    risultati = []
    tutti = [x["nome"] for x in extra] + list(stati)
    for s in tutti:
        p_vpx = out / "vpx" / f"{s}.png"
        p_2d = out / "gioco2d" / f"{s}.png"
        p_scheda = out / "gioco2d" / f"{s}_schermo.json"
        if not p_vpx.exists() or not p_2d.exists():
            righe.append(f"# STATO {s}: FOTO MANCANTI ({p_vpx.name} {p_vpx.exists()}, {p_2d.name} {p_2d.exists()})")
            righe.append("")
            continue
        vpx = srgb(p_vpx)
        with open(p_scheda, encoding="utf-8") as f:
            scheda2d = json.load(f)
        if args.scala == "gioco":
            vpxc, gioco, fondoc, sx, sy, nota = confronto_alla_scala_del_gioco(srgb(p_2d), scheda2d, vpx, fondo,
                                                                             pkg.w, pkg.h)
        else:
            gioco, scala = su_griglia_cotta(srgb(p_2d), scheda2d, pkg.w, pkg.h)
            vpxc, fondoc, sx, sy, nota = vpx, fondo, 1.0, 1.0, f"foto 2D riportata alla griglia cotta {scala}"
        righe.append(f"# STATO {s}: {nota}")
        righe.append(f"#   griglia del confronto {gioco.shape[1]}x{gioco.shape[0]} px")
        # check of the chain: the 3D photo with the lights out has to be the base picture of the package
        if s == "spente":
            d0 = np.abs(vpxc - fondoc)
            righe.append(f"#   controllo della catena: foto 3D spente contro fondo.png del pacchetto: media "
                         f"{d0.mean():.2f}, pixel diversi (>= {args.soglia:g}) {100.0 * float((d0.max(axis=2) >= args.soglia).mean()):.2f} %")
        risultati.append(analizza_stato(s, vpxc, gioco, fondoc, pkg, pezzi_in_scala(pezzi, sx, sy), args.soglia,
                                        args.min_zona, out, righe))

    righe.append("# RIEPILOGO")
    for r in risultati:
        righe.append(f"#   {r['stato']}: {r['riga']}")
    righe.append(f"# stati misurati: {', '.join(r['stato'] for r in risultati)}"
                 + ("" if len(risultati) == len(tutti) else f" (NON misurato: {', '.join(s for s in tutti if s not in [r['stato'] for r in risultati])})"))
    (out / "completezza.txt").write_text("\n".join(righe) + "\n", encoding="utf-8")
    print("\n".join(righe[-6:]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
