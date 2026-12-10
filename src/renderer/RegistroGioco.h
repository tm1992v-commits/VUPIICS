// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// RegistroGioco: RECORDER of what really changes while the table runs (R18G, 07/12/2026).
//
// TEST ONLY, off by default: it works only with VPX_EXPORT2D_PASSO=registra (and VPX_EXPORT2D=<folder>, the folder the
// bake already uses). No step of the baking and no behaviour of the game are touched: with the switch off the only cost
// is one bool read once (see Attivo()).
//
// Every frame, right after the animations of the parts and the New Frame script event (Player::PrepareFrame, after
// FireTimers(-1)), it reads the VISUAL STATE of every part and writes to <folder>/registro_gioco.json only the fields
// that CHANGED, with the instant, the part, the field and the value. Two ways are used, both generic (no table name, no
// part name in this code):
//  A) direct members already public, i.e. what the engine itself changes (ring and skirt of a bumper, drop of a target,
//     sink of a trigger, plunger travel, flipper/spinner/gate angle, light intensity, primitive frame, ball colour) plus
//     the fields of BaseProperty (Visible, Image) and the main visual data of each type (heights, position, rotations,
//     colour, alpha);
//  B) IDispatch (the same route the script uses), only for the properties the table script really assigns
//     (NAME.PROPERTY = ... read in the script text, and PROPERTY of a For Each loop variable), so a property that is not
//     in the list of A is recorded too, for any table.

#pragma once

class PinTable;
class ScriptInterpreter;

namespace RegistroGioco
{
// True when the recorder is asked for (VPX_EXPORT2D_PASSO=registra). The environment is read once.
bool Attivo();

// R20B: called by the player BETWEEN ScriptInterpreter::Start() and Evaluate() (player.cpp). It copies the script text
// in memory adding, on the same line as the header of every Sub/Function/Property, a call to a small script item that
// counts how many times the function really ran, and registers that item with ScriptInterpreter::AddItem(). The .vpx
// file is never touched. With the recorder off it returns immediately.
void PreparaCopertura(PinTable* tavolo, ScriptInterpreter* interp, string& script);

// Called every frame by Player::PrepareFrame when Attivo() is true: reads the state, records the changes, runs the
// automatic scenario (attract, coin + start, one hit event per part with an event, flippers) and, at the end, writes
// registro_gioco.json and closes the game.
void Fotogramma();
} // namespace RegistroGioco
