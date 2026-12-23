#include "zelda_wide.h"

static int least(int a, int b) { return a < b ? a : b; }
static int clamp(int v, int max) { return v < 0 ? 0 : v < max ? v : max; }

/* a and b touch, and pos is on the way from one to the other. */
static bool between(ZeldaSpan a, ZeldaSpan b, int pos) {
  if (b.lo > a.hi)
    return b.lo - a.hi <= 256 && pos >= a.hi && pos <= b.lo;
  if (b.hi < a.lo)
    return a.lo - b.hi <= 256 && pos >= b.hi && pos <= a.lo;
  return false;
}

ZeldaWideView ZeldaWideViewFor(ZeldaSpan ax, ZeldaSpan ay, ZeldaSpan bx,
                               ZeldaSpan by, int x, int y) {
  ZeldaWideView v = {kZeldaWideStill, ax, bx, 0, false, false};
  if (between(ax, bx, x)) {
    v.scroll = kZeldaWideSideways;
  } else if (between(ay, by, y) && (by.lo > ay.hi || by.hi < ay.lo)) {
    v.scroll = kZeldaWideUpDown;
    v.a_above = by.lo > ay.hi;
    v.seam = v.a_above ? by.lo : ay.lo;
  }
  return v;
}

bool ZeldaWideEntered(const ZeldaWideView *v, int world_x, int world_y) {
  if (v->scroll == kZeldaWideSideways)
    return v->bx.lo > v->ax.hi ? world_x >= v->bx.lo : world_x < v->ax.lo;
  if (v->scroll == kZeldaWideUpDown)
    return (world_y >= v->seam) == v->a_above;
  return true;
}

void ZeldaWideRowMargins(const ZeldaWideView *v, int x, int world_y,
                         int extra, int *left, int *right) {
  if (v->scroll == kZeldaWideSideways) {
    const bool rightward = v->bx.lo > v->ax.hi;
    int lead = rightward ? least(v->bx.hi - x, x - v->ax.hi)
                         : least(x - v->bx.lo, v->ax.lo - x);
    int trail = rightward ? least(x - v->ax.lo, v->bx.lo - x)
                          : least(v->ax.hi - x, x - v->bx.hi);
    lead = clamp(lead, extra);
    if (v->streamed) {
      lead = least(lead, kZeldaWideStreamedLead);
      trail = least(trail, kZeldaWideStreamedTrail);
    }
    /* Both scenes share one tilemap: at most its width can be shown. */
    trail = clamp(least(trail, kZeldaWideTilemapSpare - lead), extra);
    *left = rightward ? trail : lead;
    *right = rightward ? lead : trail;
    return;
  }
  const ZeldaSpan s = ZeldaWideEntered(v, x, world_y) ? v->bx : v->ax;
  *left = clamp(x - s.lo, extra);
  *right = clamp(s.hi - x, extra);
}

static int root(int v) {
  int r = 0;
  for (int bit = 1 << 14; bit; bit >>= 1)
    if ((r + bit) * (r + bit) <= v) r += bit;
  return r;
}

bool ZeldaWideSpotlightRow(int win_left, int win_right, int center_x,
                           int from_center_y, int radius,
                           int *left, int *right) {
  if (win_left > win_right) return false;
  int half;
  if (win_right < 255) {
    half = win_right - center_x;
  } else if (win_left > 0) {
    half = center_x - win_left;
  } else {
    /* Both edges are past the native picture: the row covers it at least. */
    const int d = radius * radius - from_center_y * from_center_y;
    half = d > 0 ? 2 * root(d) : 0;
    if (half < center_x) half = center_x;
    if (half < 255 - center_x) half = 255 - center_x;
  }
  *left = center_x - half;
  *right = center_x + half;
  return true;
}
