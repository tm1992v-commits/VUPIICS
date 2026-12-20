# VUPIICS architecture

VUPIICS is VPX 10.9.0 plus three additions. For VPX itself start from [docs/README.md](docs/README.md) and
[docs/LiveUI.md](docs/LiveUI.md). This page explains only what we added. See all our changes with:

```bash
git diff 5779a6f216b9ba3ed7bb87b04d7b17aa36e68544 vpcommunity -- src make
```

## The idea

```
 PC (Linux)                                                   small device
 ┌──────────────────────────────────────────┐                 ┌───────────────────────────────┐
 │ table.vpx ──► VPX 3D renderer            │                 │ table.vpx + table_2d/         │
 │              │  (Export2D, bake steps)   │   copy both     │ VPX physics + table script    │
 │              ▼                           │ ──────────────► │ Play2D: draws baked images    │
 │ table_2d/ : fondo.png, sopra.png, atlas, │                 │ (no 3D pipeline)              │
 │             depth, sprites, play2d.json  │                 └───────────────────────────────┘
 └──────────────────────────────────────────┘
```

Physics, script, sounds and events are never changed: only the drawing is replaced.

## 1. Export2D — `src/renderer/Export2D.h/.cpp`

Enabled by environment variables, read once:

| Variable | Meaning |
|---|---|
| `VPX_EXPORT2D=<folder>` | work folder; VPX plays the table, bakes, and quits |
| `VPX_EXPORT2D_PASSO=<step>` | step: `fondo`, `palette`, `luci`, `pezzi`, `palla`, `tutti`, `misura`, `esporta` |
| `VPX_EXPORT2D_USCITA=<folder>` | optional destination of the final folder (default `<table>_2d` next to the table) |
| `VPX_EXPORT2D_LUCI=0` | skip the lights |
| `VPX_EXPORT2D_GRUPPO=<group>` | export one preset group of parts instead of the whole table: `forma`, `rampe`, `molle`, `mobili`, `luci`, `tutto` (`src/renderer/Export2DGroups.h`) |
| `VPX_EXPORT2D_GRAFICA=0` | with a group: write only the parts pack, no bake (default: the pack and its graphics bake) |
| `VPX_EXPORT2D_GRUPPO_COTTURA=1` | set by the group bake itself: this run IS the graphics bake of the pack of a group (`<...>/gruppi/<group>/tavolo`) |

Flow of one bake:
1. `SnapshotFingerprints()` stores a fingerprint of each part and of the script *before* the script runs (timers
   excluded). The **asset register** (`registro.json`) compares them later to know which step must be redone.
2. `RequestCapture()` is called when the static prepass is fully accumulated: color (RGBA16F) + depth (D32F) +
   camera are read back → background (`fondo`).
3. Sprite jobs: `BeforeRender()` puts one part in one state (flipper angle, light on, spinner angle, target down…),
   `SkipPart()` hides everything else, `AfterDynamics()` reads back the pixels **in front of** the static depth and
   saves them cropped. Flippers: 24 angles. Lights: each light alone, compared with the same frame with all lights
   off. Parts attached to flippers by the script are found by comparing primitives at rest and raised.
4. `esporta`: checks the register, then writes the final folder: tonemapped background (VPX AgX), `sopra.png`
   (static parts above the ball: ramps, wire rails), sprite atlases, depth map, `play2d.json`.
   Also **table weight** (`src/renderer/Export2DWeight.h`, `peso.json` + one log line "Peso del tavolo: ..."): the same
   summary as the Pinball Editor 2D CHECK (memory, lights, images on the playfield, collision shapes, same thresholds
   and text). Collision shapes are exact; lights match the editor when every visible light is baked; images on the
   playfield and memory are estimates (`peso.json` says which).
5. `misura` + Screen & Framing settings (`Player.Export2DZoom/OffsetX/OffsetY/StretchX/StretchY`,
   `Player.PlayfieldTopBand`, `ScreenPlayerZ`, `ScreenInclination`) fit the table to the target screen.

## 1b. Export2D groups — `src/renderer/Export2DGroups.h/.cpp`

A preset group is a set of part types (the table shape, ramps, plungers, moving parts, lights, everything) exported on
its own into `<table>_2d/gruppi/<group>/`:

- `tavolo/` — a regular VPZ pack with only those parts and all their fields (`PinTable::SavePartsToJSONPack`, then
  `PinTable::SaveToJSON` for `table.json` with the table definition of the original table, no script);
- `pacchetto.json` — the same manifest of the whole-table export (schema 1) with the additive `gruppo` field
  (`nome`, `con_grafica`, `tavolo_origine`, `pezzi`) and the SHA-256 of every file;
- with graphics (the default): the standard Export 2D bake of the pack — `play2d.json`, `fondo.png`, `sopra.png`,
  atlases, `editor2d.json`, `peso.json`, ... — in the same folder.

With graphics the bake is the standard one (steps `tutti` and `esporta`), run on the **pack of the group** as the table:
`Export2DGroups::BakeGroup` starts two new runs of the same program with the pack as `-Play` table, the group work folder
(`<work folder>/gruppi/<group>`, written from scratch) as `VPX_EXPORT2D`, the group folder as `VPX_EXPORT2D_USCITA` and
`VPX_EXPORT2D_GRUPPO_COTTURA=1`; `-PrefPath`, `-Ini` and `-TableIni` of the current command line are passed on, so the
group is framed and tonemapped like the table it comes from. In the bake `Export2D::IsGroupBake()` is true: the table
in play is the pack of the group, the normal bake runs on it (a table with no script bakes as any other), `WriteTablePack`
keeps the pack (it IS the table of the bake) and the final manifest keeps the `gruppo` field (`con_grafica` true).

From the command line: `-Export2DGroup <table> [group]` (the group name may come from `VPX_EXPORT2D_GRUPPO`).
`VPX_EXPORT2D_GRAFICA=0` writes only the pack, with no window and no bake. The same through the environment:
`VPX_EXPORT2D=<folder> VPX_EXPORT2D_GRUPPO=<group> -Play <table>`.

Note on the view: a group table has only the parts of the group, so the legacy camera has no bounding vertices to fit
for a group of lights or moving parts; `ViewSetup::ComputeMVP` then fits the part bounds (the playfield mesh added by
the player, i.e. the table rectangle) instead of producing a NaN camera.

## 2. Play2D — `src/renderer/Play2D.h/.cpp`

Setting `Player.Play2DMode = 2` and a folder `<table>_2d` next to the table. `RenderView` calls `Play2D::Render()`
instead of the 3D pipeline: background → moving-part sprites chosen from the **live physics state** (flipper angle,
spinner angle, target state, light intensity) → balls with exact per-pixel occlusion against the baked depth →
`sopra.png` → live flashers (score/DMD) → backglass in the top band. `Play2DMode = 1` is a performance test (only
balls and flippers over the static prepass).

## 3. Editor additions — `src/ui/live/editor/EditorChrome.cpp`, `src/ui/live/EditorUI.cpp`

- **Export 2D menu**: each step runs in a **separate VPX process** (`std::system`, POSIX shell), with a status line.
  Base profile: `<program>/export2d/cabinet.ini`.
- **Screen & Framing panel**: writes `<table>_2d_lavoro/schermo_2d.json` and a generated profile; color sample from
  `Export2D::LoadColorSample/TonemapColorSample`.
- **Convert to 2D** (section of the Export 2D window, opened from the Export 2D menu): the catalog of groups of
  `Export2DGroups` with one line of explanation each, a "With graphics" switch, and the Convert button. The button saves
  the table, loads a copy of the saved file on a worker thread and calls `Export2DGroups::RunConvertTo2D` (the same
  functions of `-Export2DGroup`). With graphics the bake gets a profile generated from the saved Screen & Framing
  settings with the **flat top-down view** of the whole table export for the Pinball Editor 2D (`BGSet = 2`, legacy view
  with no inclination/layback/perspective), so TPS reads the group bake. The choice/plan/dispatch were kept in
  `Export2DGroups` (no drawing) and are tested without a window (`tests/misc/test-export2d-groups.cpp`). Seen by the
  owner: `docs/vpcommunity/EXPORT2D_GROUPS_GUIDE.md` (panel picture taken with the program's own screenshot).
- `EditorUI::OnTableOpened`: on the first open of a table, parts hidden by the old Win32 editor but visible in game
  are shown, and each view is framed once per table.

## Small hooks in VPX files

`player.cpp` (top band, autofit mode 3, Export2D calls), `RenderDevice.cpp` (frame hook), `RenderView.cpp`
(Play2D switch, framing matrix), `ViewSetup.cpp`, `Renderer.cpp`, `flasher/light.cpp` and part headers (small
accessors for the sprite states), `Settings_properties.inl` (new settings), `make/CMakeLists_sources.txt`.

## Italian names (glossary)

The project started in Italian. Step names and JSON keys are still Italian, because exported folders already use
them. Renaming them is a welcome task, keeping compatibility.

| Italian | English |
|---|---|
| fondo | background |
| sopra | above (layer over the ball) |
| palette | flippers |
| luci / luce | lights / light |
| pezzi | (moving) parts |
| palla / pallina | ball |
| tutti | all |
| esporta | export |
| misura | measure / fit |
| passo / passi | step / steps |
| registro | register |
| controllo | check |
| lavoro | work (folder) |
| schermo | screen |
| uscita | output |
| larghezza / altezza | width / height |
| formato_versione | format version |
