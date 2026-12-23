/* ROM-free checks of the widescreen margins during scene changes. */
#include "zelda_wide.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c) do { if (!(c)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

enum { kExtra = 43 };

static void margins(const ZeldaWideView *v, int x, int y, int *l, int *r) {
  ZeldaWideRowMargins(v, x, y, kExtra, l, r);
  CHECK(*l >= 0 && *l <= kExtra && *r >= 0 && *r <= kExtra);
}

/* A sideways scroll starts and ends at the resting margins, never jumps by
 * more than the scroll itself, and never shows space outside both scenes. */
static void sideways(ZeldaSpan a, ZeldaSpan b, int step) {
  const ZeldaSpan y = {0, 0};
  const int from = b.lo > a.hi ? a.hi : a.lo, to = b.lo > a.hi ? b.lo : b.hi;
  int last_l = 0, last_r = 0, l, r;
  for (int x = from; from < to ? x <= to : x >= to; x += from < to ? step : -step) {
    const ZeldaWideView v = ZeldaWideViewFor(a, y, b, y, x, 0);
    CHECK(v.scroll == kZeldaWideSideways);
    margins(&v, x, 0, &l, &r);
    CHECK(x - l >= (a.lo < b.lo ? a.lo : b.lo));
    CHECK(x + r <= (a.hi > b.hi ? a.hi : b.hi));
    if (x == from) {
      CHECK(l == (x - a.lo < kExtra ? x - a.lo : kExtra));
      CHECK(r == (a.hi - x < kExtra ? a.hi - x : kExtra));
    } else {
      CHECK(abs(l - last_l) <= step && abs(r - last_r) <= step);
    }
    last_l = l;
    last_r = r;
  }
  CHECK(last_l == (to - b.lo < kExtra ? to - b.lo : kExtra));
  CHECK(last_r == (b.hi - to < kExtra ? b.hi - to : kExtra));
}

int main(void) {
  const ZeldaSpan wide_a = {512, 768}, wide_b = {1024, 1280};
  const ZeldaSpan narrow_a = {768, 768}, narrow_b = {1024, 1024};
  int l, r;
  for (int step = 1; step <= 8; step *= 2) {
    sideways(wide_a, wide_b, step);
    sideways(wide_b, wide_a, step);
    sideways(narrow_a, wide_b, step);
    sideways(wide_a, narrow_b, step);
    sideways(narrow_b, narrow_a, step);
    sideways((ZeldaSpan){2048, 2816}, (ZeldaSpan){1536, 1792}, step);
  }

  /* Very wide pictures: never more columns than the tilemap has, and outdoors
   * no more than the game has loaded. Still no jump. */
  for (int streamed = 0; streamed < 2; ++streamed) {
    const ZeldaSpan y = {0, 0};
    int last_l = 0, last_r = 0;
    for (int x = wide_b.lo; x >= wide_a.hi; x -= 4) {
      ZeldaWideView v = ZeldaWideViewFor(wide_b, y, wide_a, y, x, 0);
      v.streamed = streamed;
      ZeldaWideRowMargins(&v, x, 0, 213, &l, &r);
      CHECK(l >= 0 && r >= 0 && l + r <= kZeldaWideTilemapSpare);
      if (streamed)
        CHECK(l <= kZeldaWideStreamedLead && r <= kZeldaWideStreamedTrail);
      if (x < wide_b.lo) CHECK(abs(l - last_l) <= 4 && abs(r - last_r) <= 4);
      last_l = l;
      last_r = r;
    }
  }

  /* Up and down: each row has the margins of the scene it shows. */
  {
    const ZeldaSpan x_a = {512, 768}, x_b = {512, 512};
    const ZeldaSpan above = {0, 256}, below = {512, 768};
    ZeldaWideView v = ZeldaWideViewFor(x_a, above, x_b, below, 600, 400);
    CHECK(v.scroll == kZeldaWideUpDown);
    margins(&v, 600, 511, &l, &r);
    CHECK(l == kExtra && r == kExtra && !ZeldaWideEntered(&v, 0, 511));
    margins(&v, 512, 512, &l, &r);
    CHECK(l == 0 && r == 0 && ZeldaWideEntered(&v, 0, 512));
    v = ZeldaWideViewFor(x_b, below, x_a, above, 512, 400);
    CHECK(v.scroll == kZeldaWideUpDown);
    CHECK(ZeldaWideEntered(&v, 0, 511) && !ZeldaWideEntered(&v, 0, 512));
  }

  /* Sideways: which columns belong to the scene being entered. */
  {
    const ZeldaSpan y = {0, 0};
    ZeldaWideView v = ZeldaWideViewFor(wide_a, y, wide_b, y, 900, 0);
    CHECK(!ZeldaWideEntered(&v, 1023, 0) && ZeldaWideEntered(&v, 1024, 0));
    v = ZeldaWideViewFor(wide_b, y, wide_a, y, 900, 0);
    CHECK(ZeldaWideEntered(&v, 1023, 0) && !ZeldaWideEntered(&v, 1024, 0));
  }

  /* Scenes that do not touch: only the entered one counts. */
  {
    const ZeldaWideView v = ZeldaWideViewFor(wide_a, wide_a,
        (ZeldaSpan){4096, 4352}, (ZeldaSpan){4096, 4352}, 4100, 4100);
    CHECK(v.scroll == kZeldaWideStill);
    margins(&v, 4100, 4100, &l, &r);
    CHECK(l == 4 && r == kExtra);
  }

  /* Spotlight: closed rows, rows the window describes, rows past it. */
  CHECK(!ZeldaWideSpotlightRow(255, 0, 128, 0, 50, &l, &r));
  CHECK(ZeldaWideSpotlightRow(100, 180, 140, 10, 21, &l, &r) && l == 100 && r == 180);
  CHECK(ZeldaWideSpotlightRow(0, 180, 60, 10, 60, &l, &r) && l == -60 && r == 180);
  CHECK(ZeldaWideSpotlightRow(20, 255, 200, 10, 90, &l, &r) && l == 20 && r == 380);
  CHECK(ZeldaWideSpotlightRow(0, 255, 128, 0, 126, &l, &r) && l == -124 && r == 380);
  CHECK(ZeldaWideSpotlightRow(0, 255, 128, 119, 119, &l, &r) && l == 0 && r == 256);
  puts("wide_transition_test: ok");
  return 0;
}
