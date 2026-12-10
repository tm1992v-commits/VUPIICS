// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// Play2D: lightweight 2D runtime of the Export2D experiment (not upstream VPX).
// Physics, script and events stay the normal VPX ones; only the drawing changes: instead of the 3D pipeline (HDR targets,
// static prepass blits, post processing), the frame is composed directly on the output from images baked on the PC:
//  - fondo.png : the whole static table, already tonemapped (8 bits)
//  - sopra.png : the parts of the static table above the ball (ramps, wire rails...), drawn over balls on the playfield
//  - palla.png : ball sprite
//  - play2d.json : baking parameters (height threshold of the 'sopra' layer, ...)
// The baked folder is '<table name>_2d' next to the table file. Enabled with the setting Player.Play2DMode = 2.

#pragma once

class RenderView;
class PinTable;

namespace Play2D
{
   // True when the baked folder of the table is present and its images are loaded
   bool IsReady(PinTable* table);

   // R21M (08/12/2026): true while the table is baked by the 2D export or played by the 2D game. Those two modes have no
   // desktop backbox (the phone and the Raspberry have no backglass above the playfield), so the table has to answer the
   // script like a cabinet: many tables choose how to show their score from Table1.ShowDT (MIB: "If Table1.ShowDT = True
   // then UseFlexDMD = False Else UseFlexDMD = True"), and on the desktop answer they draw the score on their own digits
   // and never create a display. Only the answer changes: the camera and the view mode are untouched.
   bool RispostaCabinato(PinTable* table);

   // Records the whole frame of the view (game logic included). The caller adds the LiveUI.
   void Render(RenderView* view, bool runGameLogic);
   void TestGrid(); // test only: balls held still on a grid (PLAY2D_PROVA_GRIGLIA), in 2D and in 3D

   // Releases the loaded images (end of play)
   void Release();
}
