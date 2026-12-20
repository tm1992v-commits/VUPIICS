# VUPIICS: current state

Short snapshot. Details live in [README.md](../../../README.md), [ROADMAP.md](../../../ROADMAP.md) and
[ARCHITECTURE.md](../../../ARCHITECTURE.md): do not copy them here, update the links instead.

## What the fork is
Independent public fork of Visual Pinball X 10.9.0 (upstream base commit `5779a6f`, 2026-11-23), branch
`vpcommunity` of `tm1992v-commits/vpcommunity`. Not affiliated with the VPX team. Source only: no prebuilt download.
Idea: bake a table once on a PC into images (Export2D), then draw only those images on small hardware (Play2D),
while VPX physics and table script stay unchanged.

## Parts added by the fork
| Part | Where |
|---|---|
| Export2D (bake steps, asset register, final export) | `src/renderer/Export2D.cpp/.h` |
| Export2D groups (preset groups of parts, pack + manifest, `-Export2DGroup`) | `src/renderer/Export2DGroups.cpp/.h` |
| Play2D (lightweight 2D player, `Player.Play2DMode = 2`) | `src/renderer/Play2D.cpp/.h` |
| LiveEdit "Export 2D" menu and Screen & Framing panel | `src/ui/live/editor/EditorChrome.cpp`, `src/ui/live/EditorUI.cpp` |
| Small hooks in upstream files | listed in ARCHITECTURE.md ("Small hooks in VPX files") |
| Helper scripts | `scripts/vpcommunity/` (`editor.sh`, `export_2d.sh`, `play_2d.sh`, `profiles/`, `raspberry/`) |
| Public docs | repo root (`*.md`) and `docs/vpcommunity/` (pictures) |

## What works (per ROADMAP "Done" and README status table)
- Export 2D on our Linux PC test tables: background with depth, flippers (24 angles), lights, spinners, gates,
  bumper rings, drop/hit targets, plunger, ball; separate steps with asset register and check before export.
- Table weight (PERF-007b, 2026-12-02): the final export prints one line "Peso del tavolo: ..." (memory, lights, images on the
  playfield, collision shapes, with traffic lights) and writes `peso.json`; same counts, thresholds and text as the CHECK of
  the Pinball Editor 2D (`src/renderer/Export2DWeight.h`). Collision shapes exact; lights equal when every visible light is
  baked; images on the playfield and memory are estimates (the file says so).
- Visible triggers (rollover wires, buttons, stars) are baked as moving parts of kind `trigger` (3 states: up, half, down;
  `animazione` data in `play2d.json`) and no longer painted at rest in the rest layer; Play2D draws them by state (not tried
  on a screen yet). Visible state parts that are completely behind other static parts are listed in `parti_nascoste`.
- Play2D: about 60 FPS on a Redmi Note 11 (older build); 3D on the same phone about 4.5 FPS.
- Export 2D menu and Screen & Framing panel in LiveEdit (panel only partly tested by hand).
- Export 2D of a preset group of parts (2026-12-20): `VPX_EXPORT2D_GRUPPO=forma|rampe|molle|mobili|luci|tutto` or
  `-Export2DGroup <table> [group]`. Writes `<table>_2d/gruppi/<group>/`: the VPZ pack of the group (`tavolo/`, with
  `table.json` of the original table, no script), `pacchetto.json` with the additive `gruppo` field and, by default, the
  standard Export 2D bake of the pack (`play2d.json`, `fondo.png`, `editor2d.json`, ...). `VPX_EXPORT2D_GRAFICA=0` writes
  the pack only (no window, no bake). Tests: `tests/misc/test-export2d-groups.cpp` (unit) + real runs on blankTable.vpz.
- "Convert to 2D" panel (2026-12-20): section of the Export 2D window in the live editor: list of the groups with one
  line each, "With graphics" switch, Convert button, status message with the folder written. With graphics the bake uses
  the flat top-down view the Pinball Editor 2D reads (saved Screen & Framing screen size). Guide:
  `docs/vpcommunity/EXPORT2D_GROUPS_GUIDE.md`.
- The asset register of Export 2D leaves out the objects the player adds at run time (implicit playfield mesh, balls the
  script creates at init): they are not in the table file and their moment of appearance varied from run to run, which
  could make the final step ask to redo the whole bake for a runtime ball.
- Verified build: Linux Mint 22.3, x86_64, GCC 13.3 (see BUILD.md).

## What is not verified
- Android build of the current version (only an older build was tested).
- `scripts/vpcommunity/raspberry/build_rpi.sh`: written, never run.
- Windows: the Export 2D menu uses POSIX shell commands.
- Automated tests for Export2D/Play2D: only the plain logic of the weight summary (`tests/misc/test-export2d-weight.cpp`); the baking itself has none.
- The newer Export2D (script parts also hidden at start, `editor2d.json`, manifest, transparency map) was ported on 2026-12-03: Linux build OK; the VPX example table (`assets/exampleTable.vpz`) bakes and exports (137 images of 74 parts, `trasparenza.bin`, `distanza_opaca.bin`, `pacchetto.json`, table properties 89); not yet tried in Play2D on a screen or on Android.
- `vpx-test` (Linux, `--test-case-exclude="*[render]*"`): 236 passed, 3 failed; the same 3 fail with the code before the port (JPEG quality estimate in the table audit, flipper end cap contact, AreaLayout NaN sizes): not caused by Export2D, to be checked upstream.

## Planned
See ROADMAP.md "To do" and "Long term". The "Record" step is only partly present: `TrackMovingPrimitives()` in
`Export2D.cpp` detects primitives moved during baking and keeps them out of the static layer, but their states are
not recorded or baked yet.

## Known problems
See ROADMAP.md "Known problems" (script-driven parts not baked, Play2D differs from 3D, rare stall seen once,
LiveEdit is a preview upstream, AI-only contributions not accepted by upstream VPX).

## Repository housekeeping
- Branch `vpcommunity` is the fork; `master` mirrors upstream and receives no fork changes.
- `BUILD.md` no longer cites a missing Android commit; the Android build state is described there.
