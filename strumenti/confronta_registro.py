#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
# confronta_registro.py (R18G, 07/12/2026): compares the fields that REALLY change during play (registro_gioco.json,
# written by the VPX recorder renderer/RegistroGioco.cpp) with what the current 2D bake follows.
#
# No table name and no part name is written in this file: the verdicts come from the type of the part and the name of
# the field (the catalog of R17E §2, Export2D.cpp / Play2D.cpp), plus what the package really contains (the image names,
# the bumper skirt, the script rotations). Use:
#   python3 strumenti/confronta_registro.py <registro_gioco.json> <cartella_pacchetto_2d> [--uscita file.txt]
import json
import os
import sys

NUMERI = ("Visible", "IsDropped", "Disabled", "Enabled", "RingVisible", "SkirtVisible", "DecalMode")
ALTEZZE = ("HeightBottom", "HeightTop", "WidthBottom", "WidthTop", "LeftWallHeight", "RightWallHeight", "Height")
MOVIMENTI = ("X", "Y", "Z", "TransX", "TransY", "TransZ", "RotX", "RotY", "RotZ", "ObjRotX", "ObjRotY", "ObjRotZ")


def leggi_pacchetto(cartella):
    """What the package really holds: text of editor2d.json (parts, images, script rotations) and of play2d.json."""
    testo = {"editor": "", "play2d": ""}
    for chiave, nome in (("editor", "editor2d.json"), ("play2d", "play2d.json")):
        p = os.path.join(cartella, nome)
        if os.path.isfile(p):
            with open(p, "r", encoding="utf-8", errors="replace") as f:
                testo[chiave] = f.read()
    return testo


def parti_registro(pac):
    """(part, field) -> number of poses, taken from the «registro» parts of the package (R18H).

    Those parts hold one image per value of a numeric field the game registry saw changing, and Play2D reads that same
    field live and draws the closest pose, so the field IS followed (by poses, not by an image of its own).
    """
    m = pac.get("registro")
    if m is not None:
        return m
    m = {}
    testo = pac.get("play2d", "")
    if testo:
        try:
            d = json.loads(testo)
            for p in d.get("parti", []):
                if p.get("tipo") != "registro":
                    continue
                for c in p.get("campi", []):
                    m[(p.get("nome", ""), str(c.get("nome", "")).lower())] = len(c.get("valori", []))
        except ValueError:
            pass
    pac["registro"] = m
    return m


def verdict(tipo, campo, pezzo, valori, pac, testo):
    """'segue' / 'in parte: ...' / 'non segue: ...' / 'non classificato' for one part/field that changes."""
    c = campo
    script = False
    if c.startswith("Script."):
        script = True
        c = c[len("Script."):]
    basso = c.lower()
    reg = parti_registro(pac)
    # a timer, a light sequence or a flipper coil have no picture of their own: they move the light show, not a part
    if tipo in ("timer", "altro") or basso in ("interval", "updateinterval", "eostorque", "strength", "blinkinterval",
                                             "blinkpattern", "timerinterval", "useteam", "collidable"):
        return "senza effetto visivo", "non e' un campo del disegno (timer / bobina / sequenza): nessuna posa da cuocere"
    # --- the state the script writes and Play2D reads LIVE from the game (R17E §2, Play2D ReadBool/ReadFloat/ReadString)
    if basso in ("visible", "isdropped"):
        return "segue", "stato vivo letto dal gioco (Play2D legge Visible/IsDropped della partita)"
    if basso in ("disabled", "enabled"):
        return "non segue", "il gioco non rilegge Enabled/Disabled: la posa resta quella cotta"
    if basso in ("image", "imagea", "imageb", "sideimage"):
        if valori == [""] or valori == []:
            return "non segue", "immagine vuota (""): niente da seguire" if False else "immagine vuota: nessun nome da seguire"
        for v in valori:
            if v and v in testo["editor"]:
                return "segue", "il pacchetto ha la posa con questa immagine, il gioco la sceglie dal nome vivo"
        return "non segue", "il nome immagine non compare nel pacchetto: nessuna posa per questo valore"
    # --- geometry the game cannot change on a baked sprite
    if basso in ("heightbottom", "heighttop", "widthbottom", "widthtop", "leftwallheight", "rightwallheight", "height"):
        if (pezzo, basso) in reg:
            return "segue", "pose del registro di gioco: il gioco legge lo stesso campo dal vivo e sceglie la posa piu' vicina"
        return "non segue", "altezza/forma: il gioco non la cambia su uno sprite cotto (una sola posa)"
    if c in ("X", "Y", "Z", "TransX", "TransY", "TransZ") and tipo not in ("palla", "luce"):  # esatti: B e' minuscolo
        return "non segue", "posizione: il gioco non sposta le parti cotte (una sola posa, Play2D non applica Trans)"
    if basso in ("rotx", "roty", "rotz", "objrotx", "objroty", "objrotz"):
        if (pezzo, basso) in reg:
            return "segue", "pose del registro di gioco (angolo letto dal vivo, distanza sul cerchio)"
        if pezzo in testo["editor"] and "script_rot" in testo["editor"]:
            return "in parte", "12 pose fisse ogni 30 gradi; il gioco prende l'angolo piu' vicino"
        return "non segue", "rotazione: nessuna posa per questo pezzo"
    # --- engine state
    if tipo == "bumper" and basso == "anello":
        return "in parte", "poche pose fisse dell'anello (0, -lim/2, -lim), il motore lo muove in continuo"
    if tipo == "bumper" and basso in ("gonnarotx", "gonnaroty"):
        if "gonna" in testo["play2d"]:
            return "in parte", "il pacchetto ha le pose della gonna, ma la scelta e' a pose fisse"
        return "non segue", "la gonna del bumper non e' nel pacchetto: nessuna posa inclinata"
    if tipo == "bersaglio" and basso == "caduta":
        return "segue", "pose sul valore vero della caduta/colpo"
    if tipo == "trigger" and basso == "affondo":
        return "in parte", "3 pose; la posa a fondo corsa puo' essere vuota (parte dietro la prepass)"
    if tipo == "lanciatore" and basso == "posizione":
        return "segue", "pose sulla corsa vera della molla (R18B), scelta dal valore vivo"
    if tipo == "flipper" and basso == "angolo":
        return "segue", "il gioco ruota lo sprite attorno al perno con l'angolo vivo"
    if tipo in ("spinner", "cancello") and basso in ("angolo", "open"):
        return "in parte", "1 posa utile + schiacciamento dello sprite, non la sequenza del motore"
    if tipo == "luce" and basso in ("intensita", "state", "intensityscale"):
        return "in parte", "1 immagine per luce, scalata con l'intensita' viva (`Intensita`)"
    if tipo == "luce" and basso == "color":
        return "non segue", "il colore della luce non e' usato dal gioco: l'immagine cotta e' una sola"
    if tipo == "palla" and c in ("X", "Y", "Z"):
        return "segue", "la pallina e' disegnata viva dal gioco"
    if tipo == "palla" and basso == "color":
        return "non segue", "il colore della pallina e' cotto una volta sola: se il tavolo la colora, il 2D non lo segue"
    if tipo == "palla" and basso in ("image", "decalmode"):
        return "non segue", "l'immagine/decal della pallina e' cotta una volta sola"
    if tipo == "primitiva" and basso in ("color", "alpha"):
        return "non segue", "colore/opacita' della primitiva non sono riletti dal gioco"
    if c in NUMERI:
        return "non classificato", "campo non previsto dalla tabella"
    return "non classificato", "campo non previsto dalla tabella"


def main():
    if len(sys.argv) < 3:
        print("uso: confronta_registro.py <registro_gioco.json> <cartella_pacchetto_2d> [--uscita file.txt]")
        return 2
    registro = sys.argv[1]
    cartella = sys.argv[2]
    uscita = None
    if "--uscita" in sys.argv:
        uscita = sys.argv[sys.argv.index("--uscita") + 1]
    with open(registro, "r", encoding="utf-8") as f:
        reg = json.load(f)
    pac = leggi_pacchetto(cartella)
    if not pac["editor"]:
        print("ATTENZIONE: editor2d.json non trovato in", cartella)
    righe = []

    def scrivi(s=""):
        righe.append(s)

    peso = os.path.getsize(registro)
    scrivi("CONFRONTO REGISTRO DI GIOCO  contro  COTTURA 2D (R18G)")
    scrivi("=" * 100)
    scrivi(f"registro : {registro}  ({peso} B)")
    scrivi(f"pacchetto: {cartella}  (editor2d.json {len(pac['editor'])} B, play2d.json {len(pac['play2d'])} B)")
    scrivi(f"fotogrammi registrati: {reg.get('fotogrammi')}   durata: {reg.get('durata_ms')} ms   "
           f"cambiamenti: {reg.get('eventi_totali')}   coppie pezzo/campo: {reg.get('campi')}")
    scrivi()

    segue, in_parte, non_segue, ignoto, senza = [], [], [], [], []
    # route A and route B can find the same field twice (HeightBottom and Script.heightbottom): the second is dropped
    diretti = {}
    for chiave in reg.get("riepilogo", {}):
        pezzo, _, campo = chiave.partition("|")
        if not campo.startswith("Script."):
            diretti.setdefault(pezzo, set()).add(campo.lower())
    for chiave, r in sorted(reg.get("riepilogo", {}).items()):
        pezzo, _, campo = chiave.partition("|")
        if campo.startswith("Script.") and campo[len("Script."):].lower() in diretti.get(pezzo, set()):
            continue  # already reported by route A (same field, same part)
        tipo = r.get("tipo", "?")
        if "valori" in r:
            valori = r["valori"]
            testo_val = "valori: " + ", ".join(str(v) for v in valori[:8])
        else:
            valori = []
            testo_val = f"min {r.get('min')}  max {r.get('max')}  ({r.get('n')} cambiamenti)"
        v, motivo = verdict(tipo, campo, pezzo, valori, pac, pac)
        voce = (chiave, tipo, r.get("n"), testo_val, motivo)
        if v == "segue":
            segue.append(voce)
        elif v == "in parte":
            in_parte.append((v,) + voce)
        elif v == "non segue":
            non_segue.append((v,) + voce)
        elif v == "senza effetto visivo":
            senza.append((v,) + voce)
        else:
            ignoto.append((v,) + voce)

    scrivi(f"COPPIE CHE CAMBIANO E SONO SEGUITE DALLA COTTURA: {len(segue)}")
    for k, t, n, tv, m in segue:
        scrivi(f"  segue      {k}  ({t}, {n} cambi)  {tv}")
    scrivi()
    scrivi(f"COPPIE CHE CAMBIANO E SONO SEGUITE SOLO IN PARTE: {len(in_parte)}")
    for _v, k, t, n, tv, m in in_parte:
        scrivi(f"  in parte   {k}  ({t}, {n} cambi)  {tv}  -> {m}")
    scrivi()
    scrivi(f"### CAMPI CHE CAMBIANO E LA COTTURA **NON** SEGUE: {len(non_segue)}")
    for _v, k, t, n, tv, m in non_segue:
        scrivi(f"  NON SEGUE  {k}  ({t}, {n} cambi)  {tv}  -> {m}")
    scrivi()
    scrivi(f"CAMPI CHE CAMBIANO SENZA EFFETTO SUL DISEGNO (timer, bobine, intervalli): {len(senza)}")
    for _v, k, t, n, tv, m in senza:
        scrivi(f"  senza disegno {k}  ({t}, {n} cambi)  {tv}")
    scrivi()
    scrivi(f"NON CLASSIFICATI (da guardare a mano): {len(ignoto)}")
    for _v, k, t, n, tv, m in ignoto:
        scrivi(f"  ?          {k}  ({t}, {n} cambi)  {tv}")
    scrivi()

    # the two checks asked by the director
    chiavi = reg.get("riepilogo", {})
    rc = [k for k in chiavi if k.endswith("|HeightBottom") and "croco" in k.lower()]
    scrivi("CONTROLLO 1 - la rampa del coccodrillo (altezza mossa dal flipper invisibile):")
    if rc:
        for k in rc:
            r = chiavi[k]
            scrivi(f"  PRESENTE {k}: min {r.get('min')} max {r.get('max')} ({r.get('n')} cambi) -> "
                   f"{verdict('rampa', 'HeightBottom', k.split('|')[0], [], pac, pac)[0]}")
    else:
        scrivi("  ASSENTE: nessun campo HeightBottom di una rampa con 'croco' nel nome. Il registratore e' da correggere.")
    palline = [k for k in chiavi if k.startswith("palla")]
    scrivi("CONTROLLO 2 - colore / immagine della PALLINA:")
    if not palline:
        scrivi("  nessuna pallina nel registro")
    for k in sorted(palline):
        r = chiavi[k]
        if k.split("|")[1] in ("Color", "Image", "DecalMode"):
            tv = (r.get("valori") if "valori" in r else f"min {r.get('min')} max {r.get('max')}")
            scrivi(f"  {k}: {r.get('n')} cambi, {tv} -> {verdict('palla', k.split('|')[1], k.split('|')[0], r.get('valori', []), pac, pac)[1]}")

    testo = "\n".join(righe) + "\n"
    print(testo)
    if uscita:
        with open(uscita, "w", encoding="utf-8") as f:
            f.write(testo)
        print(f"(scritto {uscita})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
