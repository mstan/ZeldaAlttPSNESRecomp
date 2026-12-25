#include "zelda_indoor_view.h"

ZeldaIndoorArea ZeldaIndoorReach(ZeldaSpan x, ZeldaSpan y) {
  return (ZeldaIndoorArea){x.lo, y.lo, x.hi + 256, y.hi + 224};
}

/* How far pos has come from a to b, out of *whole; false if they do not touch. */
static bool progress(ZeldaSpan a, ZeldaSpan b, int pos, int *done, int *whole) {
  if (b.lo > a.hi) {
    *whole = b.lo - a.hi;
    *done = pos - a.hi;
  } else if (b.hi < a.lo) {
    *whole = a.lo - b.hi;
    *done = a.lo - pos;
  } else {
    return false;
  }
  if (*done < 0) *done = 0;
  if (*done > *whole) *done = *whole;
  return *whole <= 256;
}

static int mix(int a, int b, int done, int whole) {
  return a + (b - a) * done / whole;
}

ZeldaIndoorArea ZeldaIndoorBetween(ZeldaSpan ax, ZeldaSpan ay, ZeldaSpan bx,
                                   ZeldaSpan by, int x, int y) {
  const ZeldaIndoorArea a = ZeldaIndoorReach(ax, ay), b = ZeldaIndoorReach(bx, by);
  int done, whole;
  if (!progress(ax, bx, x, &done, &whole) && !progress(ay, by, y, &done, &whole))
    return b;
  return (ZeldaIndoorArea){
      mix(a.left, b.left, done, whole), mix(a.top, b.top, done, whole),
      mix(a.right, b.right, done, whole), mix(a.bottom, b.bottom, done, whole)};
}

static int toward(int from, int to, int step) {
  if (to > from + step) return from + step;
  if (to < from - step) return from - step;
  return to;
}

ZeldaIndoorArea ZeldaIndoorToward(ZeldaIndoorArea from, ZeldaIndoorArea to, int step) {
  return (ZeldaIndoorArea){
      toward(from.left, to.left, step), toward(from.top, to.top, step),
      toward(from.right, to.right, step), toward(from.bottom, to.bottom, step)};
}

static int place(int lo, int hi, int size, int follow) {
  if (hi - lo <= size) return lo - (size - (hi - lo)) / 2;
  const int pos = follow - size / 2;
  return pos < lo ? lo : pos > hi - size ? hi - size : pos;
}

ZeldaIndoorView ZeldaIndoorViewFor(ZeldaIndoorArea area, int window_width,
                                   int window_height, int zoom, int normal,
                                   int follow_x, int follow_y) {
  const double fit_x = (double)window_width / (area.right - area.left);
  const double fit_y = (double)window_height / (area.bottom - area.top);
  double scale = fit_x < fit_y ? fit_x : fit_y;
  if (scale < zoom) scale = zoom;
  if (scale > normal) scale = normal;
  ZeldaIndoorView v;
  v.width = (int)(window_width / scale + 0.001);
  v.height = (int)(window_height / scale + 0.001);
  if (v.width < 128) v.width = 128;
  if (v.height < 96) v.height = 96;
  v.x = place(area.left, area.right, v.width, follow_x);
  v.y = place(area.top, area.bottom, v.height, follow_y);
  return v;
}
