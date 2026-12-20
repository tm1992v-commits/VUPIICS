# Convert to 2D — a short guide

How to convert a VPX table, or only a group of its parts, into 2D.
Simple English. One procedure at a time.

![Convert to 2D panel](convert_to_2d_panel.png)

## What a group is

A **group** is a set of parts chosen by their type. You do not pick single parts: the program
takes all the parts of the group for you. The same groups work for every table.

| Group | What it holds |
|---|---|
| Table shape | The table itself: walls, slingshots and rubbers. |
| Ramps | The ramps. |
| Plungers | The plungers (the springs that shoot the ball). |
| Moving parts | Flippers, bumpers, targets, spinners, gates, kickers and triggers. |
| Lights | Lamps, flashers and light sequences. |
| Whole table | Every part of the table (timers and the ball are not included). |

A group never holds the timers or the ball. The table script is not copied into a group.

## With graphics or without graphics

- **With graphics**: the 2D images of the group are baked too. The view is flat top-down, the
  same view the whole table export uses for the Pinball Editor 2D. The screen size is the size
  of the saved Screen & Framing settings (default: a tall phone screen, 1080 x 2400).
  The images show **only the group**: lights and shadows are the ones of the table without the
  other parts. Do not paste the baked image of a group into another table.
- **Without graphics**: only the pieces are written (a VPZ pack with all their fields), with no
  images. The Pinball Editor 2D and the part library of VUPIICS can read this pack.

## How to use it in the editor

1. Start VUPIICS in live editor mode with your table: `VPinballX_BGFX -LiveEdit my_table.vpx`
   (or use `scripts/vpcommunity/editor.sh`).
2. Save the table (`File > Save`), if it was not saved yet.
3. Open the menu **Export 2D** and click **Convert to 2D...**. The Export 2D window opens with
   the section **CONVERT TO 2D** at the top.
4. Click one group in the list. Each group has one line that says what it holds.
5. Tick **With graphics** to bake the 2D images too. Leave it empty for the pieces only.
6. Click **Convert to 2D**.
7. Wait. When the work is done, the message at the bottom says where the folder was written
   (or says what went wrong).

The result is in this folder, next to the table:

```
my_table_2d/gruppi/<group>/
   tavolo/            the VPZ pack of the group (all the fields of the pieces, no script)
   pacchetto.json     the manifest (schema 1) with the group field and the SHA-256 of every file
   play2d.json, fondo.png, editor2d.json, ...   only with graphics: the standard Export 2D bake
```

The export of the whole table is not changed: it still writes `my_table_2d/`.

## How to use the result

- **In the Pinball Editor 2D**: open `tavolo/` as a new table (the pack). With graphics, import
  the group folder as its 2D graphics.
- **In VUPIICS**: the part library can import `tavolo/` as a pack of ready pieces.
- The pack keeps the table name, author, version, description and rules of the original table:
  **the credits of the table author travel with the pieces**. `pacchetto.json` records the name
  of the source table in `gruppo.tavolo_origine`.

## From the command line

```
VPinballX_BGFX -Export2DGroup my_table.vpx rampe
VPX_EXPORT2D_GRAFICA=0 VPinballX_BGFX -Export2DGroup my_table.vpx rampe
```

Without `VPX_EXPORT2D_GRAFICA=0` the group is baked with graphics. `VPX_EXPORT2D_GRAFICA=0`
writes only the pack, with no window and no bake.

## Credits and private use (please read)

The **program** is free software (GPLv3+). The **contents** of a table (pieces, values, images,
sounds, script, table name and author) are **not** covered by the program license.

- A group exported from a table made by another author is material of that table. Keep it
  **private**: do not publish it, do not share it and do not sell it without the author's
  permission. A game exported with it is for private use only.
- The same rule applies to the other author's table itself.
- Your own pieces, and pieces with a written commercial license, are fine.
- Keep the author's name and the table credits with the pieces.
