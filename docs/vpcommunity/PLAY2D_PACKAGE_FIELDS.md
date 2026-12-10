# Package fields added in R20D (2D bake → Play2D)

One line per field. "bake" = `src/renderer/Export2D.cpp` (steps `tutti` / `esporta`), "game" = `src/renderer/Play2D.cpp`,
"registry" = `src/renderer/RegistroGioco.cpp` (step `registra`, file `registro_gioco.json`). No table and no part name is
ever used: every rule is written in terms of the kinds and of the values.

## Lights (`parti[]` with `tipo` `luce` / `luce_alone`)

| Field | Written by | Read by | Meaning |
|---|---|---|---|
| `colore` (frame) | bake | game | The light colour (Color, integer) this image was baked with; the game draws the frame whose `colore` equals the live colour of the light. Absent for a light with a single colour (the package of before). |
| `colore_pieno` (frame) | bake | game | The full colour (ColorFull, integer) that belongs to the `colore` of the same image; absent when the registry did not have it. |
| `intensita_cotta` (frame) | bake | game | Intensity really used in the bake of that image (intensity × intensity scale of the moment). The game divides the live intensity by this one instead of by the one of the .vpx: the table script may set another intensity than the .vpx one. Absent in older packages (the game then uses the .vpx intensity). |
| `mobile` (part) | bake | game | True when the game registry saw X or Y of the light change by more than one table unit: the light is moved by the table script. The image is baked where the light stands in the .vpx and the game translates its rectangle to the live position. |
| `rif` (part, [x, y, z]) | bake | game | The centre (x, y) and the bulb halo height (z) used in the bake of a moving light: the game translates the rectangle by (projection of the live centre and halo height) − (projection of `rif`) with the camera of the bake. |
| `tinge` (part) | bake | game | True for a light that multiplies the table instead of adding light (bulb light with `modulate_vs_add ≥ 0.5`). Its baked image holds the table under it and is NOT drawn: the game draws ONLY the `bagliore` of the live colour (the two-pass halo of R20D3, with the mask in the alpha of the target, came out as squares on the phone and was removed). |
| `falloff` (part) | bake | game | Falloff of the light used in the bake (never forced): radius of the halo of a light that tinges. |
| `falloff_power` (part) | bake | game | Falloff power of the light used in the bake: exponent of the halo mask. |
| `modula` (part) | bake | game | `modulate_vs_add` of the light used in the bake (1 = the halo multiplies the table). |
| `k` (frame) | bake | game | Coefficient measured on the baked image (least squares, mean of the three channels) of the model sprite = table × mask × colour × intensity × k: kept so that a Play2D of before R20D4 reads the same package. |
| `k_rgb` (frame, [kr, kg, kb]) | bake | game | The same coefficient per channel (the tonemap of VPX is not linear per channel). The game uses these when present, else the single `k`. |
| `bagliore` (frame, object) | bake | game | The glow of that colour of a light that tinges: `{ pagina, u0, v0, u1, v1, w, h }` in baked pixels. It is a SOFT ROUND DISC of the colour of the light, drawn ADDITIVE, centred on the live light and scaled by the live intensity / the cooked one. Since R21B it holds the WHOLE halo of VPX and not a made up part of it: the alpha of a texel at distance `d` (table units) is `clamp(pow(max(1 - d/falloff, 0), falloff_power) * intensita_cotta, 0, 1)` and the radius of the disc is the `falloff` of the light. That is the amount VPX itself gives (`1 + atten * intensity * colour`, one alpha channel is enough because `alpha * colour_k = clamp(atten*I) * colour_k`); before R21B it was `pow(1 - d/R, 2) * 0.55` with `R = falloff / 2`, a peak of 0.55 and half of the radius, which on the phone left the glow almost invisible. Absent in older packages. |
| `errore` (frame) | bake | (report) | Mean residual in 8-bit levels of that measurement: how much the model differs from the image VPX drew. |

## Ball (`parti[]` with `tipo` `palla`)

| Field | Written by | Read by | Meaning |
|---|---|---|---|
| `immagine` (frame) | bake | game | Ball image of this frame (the `BallImage` of the table when the ball was baked; empty = a dark ball, as VPX draws it). |
| `decal_mode` (frame) | bake | game | `BallDecalMode` of this frame (0/1). Absent in older packages: the frame is chosen by position only. |
| `decal` (frame) | bake | game | `BallFrontDecal` of this frame (empty = no decal image). |
| `variante` (sprite entry, bake only) | bake | — | Index of the appearance among the ones of the registry (0 = the appearance of the table at the bake, the only one of every package before R20D). Used only inside the bake to cut one clean disc per appearance. |

## Registry (`registro_gioco.json`, `riepilogo`)

| Field | Written by | Read by | Meaning |
|---|---|---|---|
| `X`, `Y` (light) | registry | bake | Position of the centre of the light; a run wider than one table unit makes the light `mobile`. |
| `ColorFull` (light) | registry | bake | The full colour of the light (code, distinct values). |
| `Colori` (light) | registry | bake | The pairs "color/colorfull" seen together (the state after every colour event): one image per pair. |
| `BulbHaloHeight` (light) | registry | bake | Height of the bulb halo: the `z` of `rif` of a moving light. |
| `Falloff` (light) | registry | bake | Falloff of the light: logged with the run the registry saw, never forced. |
| `Palla` (table) | registry | bake | The appearance of the ball as one value "image\|decalmode\|decal": the combinations that really existed, one baked ball per combination. |
