#pragma once
#include "zelda_wide.h"

/* What the view may show indoors. Pure calculations; zelda_world.c
 * reads the guest state. A room is 512x512 pixels, but the game often lets the
 * camera move in only part of it, and fills the rest with other or unused
 * rooms. The game's own camera limits say how much belongs together. */

typedef struct ZeldaIndoorArea { int left, top, right, bottom; } ZeldaIndoorArea;
typedef struct ZeldaIndoorView { int width, height, x, y; } ZeldaIndoorView;

/* Everything the native 256x224 picture can show between its scroll limits. */
ZeldaIndoorArea ZeldaIndoorReach(ZeldaSpan x, ZeldaSpan y);

/* The area during a scroll between neighbours: the edges travel with the
 * game's own camera at (x, y), so both ends meet the resting areas. Scenes
 * that do not touch give the entered one. */
ZeldaIndoorArea ZeldaIndoorBetween(ZeldaSpan ax, ZeldaSpan ay, ZeldaSpan bx,
                                   ZeldaSpan by, int x, int y);

/* Moves each edge by at most `step` pixels. */
ZeldaIndoorArea ZeldaIndoorToward(ZeldaIndoorArea from, ZeldaIndoorArea to, int step);

/* The view for a window at `zoom` window pixels per game pixel, `normal` being
 * 100%. Zooming out stops where the whole area is visible, or at 100% if that
 * already shows it. From 100% up the scale is exactly `zoom`. The view keeps
 * the window's shape, stays inside the area while that is larger than the view,
 * and centers it otherwise. */
ZeldaIndoorView ZeldaIndoorViewFor(ZeldaIndoorArea area, int window_width,
                                   int window_height, int zoom, int normal,
                                   int follow_x, int follow_y);
