/* ROM-free checks of the view indoors. */
#include "zelda_indoor_view.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c) do { if (!(c)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define NEAR(a, b, d) (abs((a) - (b)) <= (d))

/* The game's limits for a room at the origin: one quadrant or a joined pair. */
static ZeldaSpan across(int room, int right, bool joined) {
  return joined ? (ZeldaSpan){room, room + 256}
                : (ZeldaSpan){room + 256 * right, room + 256 * right};
}
static ZeldaSpan down(int room, int lower, bool joined) {
  return joined ? (ZeldaSpan){room, room + 272}
                : (ZeldaSpan){room + 256 * lower, room + 256 * lower + 16};
}

static const int kWindows[][2] = {
    {960, 720}, {1280, 720}, {1920, 1080}, {3440, 1440}, {900, 1500}, {768, 672}};

/* Nothing outside the area while the area is larger than the view, all of the
 * area otherwise. Exact scale from 100% up; below it never larger than 100%,
 * and each step out shows at least as much as the one before. */
static void resting(ZeldaIndoorArea a) {
  const int aw = a.right - a.left, ah = a.bottom - a.top;
  for (unsigned i = 0; i < sizeof(kWindows) / sizeof(kWindows[0]); i++) {
    const int dw = kWindows[i][0], dh = kWindows[i][1];
    int last = 0;
    for (int zoom = 8; zoom >= 1; zoom--)
      for (int fx = a.left; fx < a.right; fx += 7)
        for (int fy = a.top; fy < a.bottom; fy += 31) {
          const ZeldaIndoorView v = ZeldaIndoorViewFor(a, dw, dh, zoom, 3, fx, fy);
          if (zoom >= 3) {
            CHECK(v.width == (dw / zoom < 128 ? 128 : dw / zoom));
            CHECK(v.height == (dh / zoom < 96 ? 96 : dh / zoom));
          } else {
            CHECK(v.width >= dw / 3 && v.height >= dh / 3);
            CHECK(v.width <= dw / zoom && v.height <= dh / zoom);
          }
          CHECK(v.width >= last);
          if (dw / zoom >= 128 && dh / zoom >= 96) CHECK(abs(v.width * dh - v.height * dw) <= dw + dh);
          if (aw >= v.width) CHECK(v.x >= a.left && v.x + v.width <= a.right);
          else CHECK(v.x < a.left && NEAR(a.left - v.x, v.x + v.width - a.right, 1));
          if (ah >= v.height) CHECK(v.y >= a.top && v.y + v.height <= a.bottom);
          else CHECK(v.y < a.top && NEAR(a.top - v.y, v.y + v.height - a.bottom, 1));
          if (fx + 7 >= a.right && fy + 31 >= a.bottom) last = v.width;
        }
  }
}

/* A scroll begins and ends at the resting areas and never jumps, at any zoom,
 * while Link walks through the door between them. */
static void scroll(ZeldaSpan ax, ZeldaSpan ay, ZeldaSpan bx, ZeldaSpan by) {
  const bool sideways = bx.lo > ax.hi || bx.hi < ax.lo;
  const int from = sideways ? (bx.lo > ax.hi ? ax.hi : ax.lo) : (by.lo > ay.hi ? ay.hi : ay.lo);
  const int to = sideways ? (bx.lo > ax.hi ? bx.lo : bx.hi) : (by.lo > ay.hi ? by.lo : by.hi);
  const ZeldaIndoorArea a = ZeldaIndoorReach(ax, ay), b = ZeldaIndoorReach(bx, by);
  ZeldaIndoorArea last = a;
  const int step = to > from ? 4 : -4;
  /* The seam, and Link 20 pixels before it at first and 20 past it at last. */
  const int seam = to > from ? (sideways ? b.left : b.top) : (sideways ? a.left : a.top);
  const int fixed = sideways ? a.top + 120 : a.left + 120;
  int walked = seam - (to > from ? 20 : -20);
  for (int p = from;; p += step) {
    if (to > from ? p > to : p < to) p = to;
    const ZeldaIndoorArea s = sideways ? ZeldaIndoorBetween(ax, ay, bx, by, p, ay.lo)
                                       : ZeldaIndoorBetween(ax, ay, bx, by, ax.lo, p);
    if (p == from) CHECK(s.left == a.left && s.top == a.top && s.right == a.right && s.bottom == a.bottom);
    CHECK(NEAR(s.left, last.left, 9) && NEAR(s.right, last.right, 9));
    CHECK(NEAR(s.top, last.top, 9) && NEAR(s.bottom, last.bottom, 9));
    for (unsigned i = 0; i < sizeof(kWindows) / sizeof(kWindows[0]); i++) {
      const int dw = kWindows[i][0], dh = kWindows[i][1];
      for (int zoom = 1; zoom <= 8; zoom++) {
        const int now = seam + (to > from ? 1 : -1) * (40 * (p - from) / (to - from) - 20);
        const ZeldaIndoorView v = ZeldaIndoorViewFor(last, dw, dh, zoom, 3,
            sideways ? walked : fixed, sideways ? fixed : walked);
        const ZeldaIndoorView w = ZeldaIndoorViewFor(s, dw, dh, zoom, 3,
            sideways ? now : fixed, sideways ? fixed : now);
        if (zoom >= 3) {
          CHECK(v.width == w.width && v.height == w.height);
          CHECK(NEAR(v.x, w.x, 9) && NEAR(v.y, w.y, 9));
        } else {
          CHECK(NEAR(v.width, w.width, 45) && NEAR(v.height, w.height, 19));
          CHECK(NEAR(v.x, w.x, 32) && NEAR(v.y, w.y, 19));
        }
      }
    }
    walked = seam + (to > from ? 1 : -1) * (40 * (p - from) / (to - from) - 20);
    last = s;
    if (p == to) break;
  }
  CHECK(last.left == b.left && last.top == b.top && last.right == b.right && last.bottom == b.bottom);
}

int main(void) {
  /* Link's house: only the lower right quadrant, as the game limits it. */
  const ZeldaIndoorArea house = ZeldaIndoorReach(across(2048, 1, false), down(8192, 1, false));
  CHECK(house.left == 2304 && house.right == 2560 && house.top == 8448 && house.bottom == 8688);
  ZeldaIndoorView v = ZeldaIndoorViewFor(house, 960, 720, 1, 3, 2424, 8664);
  CHECK(v.width == 320 && v.height == 240 && v.x == 2272 && v.y == 8448);
  /* 100% and the steps below it are the same picture when all of it fits. */
  for (int zoom = 1; zoom <= 3; zoom++) {
    v = ZeldaIndoorViewFor(house, 3440, 1440, zoom, 3, 2424, 8664);
    CHECK(v.width == 1146 && v.height == 480 && v.x == 1859 && v.y == 8328);
  }
  v = ZeldaIndoorViewFor(ZeldaIndoorReach(across(0, 0, true), down(0, 0, true)), 960, 720, 1, 3, 250, 250);
  CHECK(v.height == 496 && v.y == 0 && v.width == 661);

  for (int joined_x = 0; joined_x < 2; joined_x++)
    for (int joined_y = 0; joined_y < 2; joined_y++) {
      resting(ZeldaIndoorReach(across(512, 1, joined_x), down(1024, 0, joined_y)));
      for (int to_x = 0; to_x < 2; to_x++)
        for (int to_y = 0; to_y < 2; to_y++) {
          /* Room to room, all four ways. */
          const ZeldaSpan ax = across(512, 1, joined_x), ay = down(1024, 1, joined_y);
          scroll(ax, ay, across(1024, 0, to_x), down(1024, 1, to_y));
          scroll(across(512, 0, joined_x), ay, across(0, 1, to_x), down(1024, 1, to_y));
          scroll(ax, ay, across(512, 1, to_x), down(1536, 0, to_y));
          scroll(ax, down(1024, 0, joined_y), across(512, 1, to_x), down(512, 1, to_y));
        }
    }
  /* Between quadrants of one room. */
  scroll(across(0, 0, false), down(0, 1, true), across(0, 1, false), down(0, 1, false));
  scroll(across(0, 0, true), down(0, 1, false), across(0, 0, true), down(0, 0, false));

  /* Rooms that do not touch are a cut. */
  const ZeldaIndoorArea far = ZeldaIndoorBetween(across(0, 0, true), down(0, 0, true),
      across(2048, 0, true), down(2048, 0, true), 100, 100);
  CHECK(far.left == 2048 && far.top == 2048);

  /* A wall blown open widens the view a little each frame. */
  ZeldaIndoorArea s = {256, 0, 512, 240};
  const ZeldaIndoorArea t = {0, 0, 512, 496};
  for (int i = 0; i < 32; i++) s = ZeldaIndoorToward(s, t, 8);
  CHECK(s.left == 0 && s.top == 0 && s.right == 512 && s.bottom == 496);
  puts("indoor_view_test: ok");
  return 0;
}
