#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
"""2D export profile for a SCREEN, as VUPIICS writes it in Export 2D > Screen & Framing.

Translation of `WriteProfile` + `BakeSize` + `IniSet` (src/ui/live/editor/EditorChrome.cpp 187-307), to use it from the
command line with esporta_2d.sh (PROFILO=...) without opening the editor. Same devices (s_devices, 65-72), same
defaults of ScreenSetup (82-96) and LoadScreen (band 0.15 when the screen is saved, 132).
Valid for ALL tables: no per-table value. The only per-table setting that can be added is the PinMAME path
(--pinmame), which does not change the drawing.

Usage: profilo_schermo_2d.py --modello cabinet.ini --uscita schermo_7.ini [--dispositivo 5] [--fascia 0.15]
       [--pinmame DIR] [--dallalto]
"""
import argparse
import math

# EditorChrome.cpp 65-72
DISPOSITIVI = [
    ("Phone 20:9 (1080 x 2400)", 1080, 2400),
    ("Phone 19.5:9 (1080 x 2340)", 1080, 2340),
    ("Phone 18:9 (1080 x 2160)", 1080, 2160),
    ("Phone / monitor 16:9 portrait (1080 x 1920)", 1080, 1920),
    ('Raspberry Pi 7" display, portrait (480 x 800)', 480, 800),
    ('7" monitor 1024 x 600, portrait (600 x 1024)', 600, 1024),
]
MAX_BAKE = 2000  # 75


def lround(x: float) -> int:
    # lroundf: half away from zero
    return int(math.floor(x + 0.5)) if x >= 0 else -int(math.floor(-x + 0.5))


def bake_size(w: int, h: int):
    # BakeSize 187-194
    scale = min(1.0, MAX_BAKE / max(w, h))
    wnd_w = max(50, lround(w * scale * 0.5))
    wnd_h = max(50, lround(h * scale * 0.5))
    return wnd_w * 2, wnd_h * 2, wnd_w, wnd_h


def ini_set(lines, section, key, value):
    # IniSet 197-231
    current = ""
    header = None
    for i, l in enumerate(lines):
        if l and l[0] == "[":
            current = l[1:l.find("]")]
            if current == section:
                header = i
            continue
        if current != section:
            continue
        eq = l.find("=")
        if eq < 0:
            continue
        k = l[:eq].rstrip(" \t")
        if k == key:
            lines[i] = f"{key} = {value}"
            return
    if header is None:
        lines.append(f"[{section}]")
        header = len(lines) - 1
    lines.insert(header + 1, f"{key} = {value}")


def num(v: float) -> str:
    # std::ostringstream << float: 6 significant digits, no trailing zeros
    s = f"{v:.6g}"
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--modello", required=True, help="template profile (VUPIICS uses export2d/cabinet.ini)")
    ap.add_argument("--uscita", required=True)
    ap.add_argument("--dispositivo", type=int, default=5)
    ap.add_argument("--fascia", type=float, default=0.15)
    ap.add_argument("--pinmame", default="")
    # --dallalto: flat top-down view (the 2D editor TPS imports only flat bakes). The template is an «editor_dallalto»
    # profile (BGSet 2, no window autofit): its BGSet and CabinetAutofitMode are kept and esporta_2d.sh frames the
    # table afterwards (INQUADRA=1, stato_inquadratura.py R21J). Without --dallalto the profile is exactly WriteProfile
    # (BGSet 1 + CabinetAutofitMode 3: perspective view of the window).
    ap.add_argument("--dallalto", action="store_true")
    a = ap.parse_args()
    nome, w, h = DISPOSITIVI[a.dispositivo]
    band = min(max(a.fascia, 0.0), 0.4)
    # ScreenSetup 82-96 (defaults)
    zoom, move_x, move_y, viewer_z, tilt, stretch_x, stretch_y = 1.0, 0.0, 0.0, 70.0, 0.0, 1.0, 1.0
    backglass = (True, 0.3, 0.0, 0.4, 0.13)
    score = (False, 0.25, 0.02, 0.5, 0.08)
    with open(a.modello, encoding="utf-8", errors="surrogateescape") as f:
        lines = [l.rstrip("\n").rstrip("\r") for l in f]
    bake_w, bake_h, wnd_w, wnd_h = bake_size(w, h)
    # WriteProfile 255-283 (preview = false)
    if not a.dallalto:
        ini_set(lines, "Player", "BGSet", "1")
        ini_set(lines, "Player", "CabinetAutofitMode", "3")
    ini_set(lines, "Player", "PlayfieldFullScreen", "0")
    ini_set(lines, "Player", "PlayfieldWidth", str(wnd_w))
    ini_set(lines, "Player", "PlayfieldHeight", str(wnd_h))
    ini_set(lines, "Player", "AAFactor", "2.0")
    ini_set(lines, "Player", "PlayfieldTopBand", num(band))
    ini_set(lines, "Player", "Export2DZoom", num(zoom))
    ini_set(lines, "Player", "Export2DOffsetX", num(move_x))
    ini_set(lines, "Player", "Export2DOffsetY", num(move_y))
    ini_set(lines, "Player", "Play2DMode", "0")
    ini_set(lines, "Player", "ScreenPlayerZ", num(viewer_z))
    ini_set(lines, "Player", "ScreenInclination", num(tilt))
    ini_set(lines, "Player", "Export2DStretchX", num(stretch_x))
    ini_set(lines, "Player", "Export2DStretchY", num(stretch_y))

    def area(section, prefix, ar):
        on, x, y, aw, ah = ar
        ini_set(lines, section, prefix + "Output", "2" if on else "0")
        ini_set(lines, section, prefix + "WndX", str(lround(x * wnd_w)))
        ini_set(lines, section, prefix + "WndY", str(lround(y * wnd_h)))
        ini_set(lines, section, prefix + "Width", str(max(1, lround(aw * wnd_w))))
        ini_set(lines, section, prefix + "Height", str(max(1, lround(ah * wnd_h))))

    area("Backglass", "Backglass", backglass)
    area("ScoreView", "ScoreView", score)
    if a.pinmame:
        # PinMAME plugin enabled with the table folder
        ini_set(lines, "Plugin.PinMAME", "Enable", "1")
        ini_set(lines, "Plugin.PinMAME", "PinMAMEPath", a.pinmame)
    with open(a.uscita, "w", encoding="utf-8", errors="surrogateescape") as f:
        for l in lines:
            f.write(l + "\n")
    print(f"profilo {a.uscita}: {nome}{' (dall alto)' if a.dallalto else ''}, finestra {wnd_w}x{wnd_h}, cottura {bake_w}x{bake_h}, fascia {num(band)}")


if __name__ == "__main__":
    main()
