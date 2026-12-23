#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Widescreen side margins while the game changes scenes. Pure calculations;
 * zelda_rtl.c reads the guest state and applies the results to the picture. */

/* First and last horizontal (or vertical) scroll position of a room or area. */
typedef struct ZeldaSpan { int lo, hi; } ZeldaSpan;

typedef enum ZeldaWideScroll {
  kZeldaWideStill = 0,
  kZeldaWideSideways,   /* from span ax to bx, side by side */
  kZeldaWideUpDown,     /* rows above `seam` belong to one scene, below to the other */
} ZeldaWideScroll;

typedef struct ZeldaWideView {
  ZeldaWideScroll scroll;
  ZeldaSpan ax, bx;     /* the scene being left, the scene being entered */
  int seam;             /* world row, kZeldaWideUpDown only */
  bool a_above;
  bool streamed;        /* set by the caller: the game loads the entered scene
                         * column by column during the scroll (outdoors) */
} ZeldaWideView;

enum {
  /* Columns of a 512-wide tilemap beyond the native 256, less one tile. */
  kZeldaWideTilemapSpare = 248,
  /* Outdoors the tilemap holds 112 columns ahead of the native picture and
   * 144 behind it. */
  kZeldaWideStreamedLead = 104,
  kZeldaWideStreamedTrail = 136,
};

/* The view for two scenes and the current scroll position. Anything but a
 * plain scroll between neighbours is kZeldaWideStill in the entered scene. */
ZeldaWideView ZeldaWideViewFor(ZeldaSpan ax, ZeldaSpan ay, ZeldaSpan bx,
                               ZeldaSpan by, int x, int y);

/* Margins of one picture row, at most `extra` columns each. In a sideways
 * scroll one side opens and the other closes with the scroll, so the picture
 * meets the resting margins of both scenes without a jump. */
void ZeldaWideRowMargins(const ZeldaWideView *view, int x, int world_y,
                         int extra, int *left, int *right);

/* True when this world position shows the scene being entered. */
bool ZeldaWideEntered(const ZeldaWideView *view, int world_x, int world_y);

/* The spotlight is an ellipse, twice as wide as high. The hardware window can
 * only describe native columns 0..255; this gives its true edges for a row.
 * win_left/win_right are that row's window. False: the row is closed. */
bool ZeldaWideSpotlightRow(int win_left, int win_right, int center_x,
                           int from_center_y, int radius,
                           int *left, int *right);
