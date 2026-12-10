// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Part of the 2D export (not upstream VPX).
// Format number of the 2D package (play2d.json "formato_play2d").
// The bake writes it; the 2D player reads it and warns when a package is newer than what it can read.
// RULE: raise PLAY2D_FORMAT by 1 whenever the bake writes something the player must read to play correctly
// (a new field, a new file, a changed meaning). Changes that only make the pictures better keep the number.
// The apps that play packages baked by another program (for example the online app) must receive the
// player part of every change that raises this number. Packages without the field are format 1.

#pragma once

namespace Play2DFormat
{
constexpr int PLAY2D_FORMAT = 1;
}
