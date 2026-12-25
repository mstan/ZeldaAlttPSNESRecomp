/* ROM-free checks of the scene brightness. */
#include "zelda_fade.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c) do { if (!(c)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* The scene's brightness and one pixel of it, as the compositor draws them. */
static uint32_t draw(uint8_t indoors, uint8_t screen, bool transition, uint32_t pixel) {
  static uint8_t ram[0x20000];
  ram[0x1b] = indoors;
  ram[0x13] = screen;
  ZeldaSceneFade(&pixel, 1, ZeldaSceneBrightness(ram, transition));
  return pixel;
}

int main(void) {
  /* Walking into Link's house: the room is loaded with the screen off, its
   * palette arrives a frame later. The frame between showed the new room in
   * the outdoor colors. */
  CHECK(draw(1, 0x80, false, 0xfff8f8f8u) == 0xff000000u);
  CHECK(draw(1, 0x8f, false, 0xfff8f8f8u) == 0xff000000u);
  CHECK(draw(1, 0x0f, false, 0xff392929u) == 0xff392929u);
  /* Indoor fades keep the native steps. */
  CHECK(draw(1, 0x05, false, 0xff0f1e2du) == 0xff050a0fu);
  CHECK(draw(1, 0x00, false, 0xfff8f8f8u) == 0xff000000u);
  /* Outdoors only transitions follow the screen. */
  CHECK(draw(0, 0x80, false, 0xff123456u) == 0xff123456u);
  CHECK(draw(0, 0x80, true, 0xff123456u) == 0xff000000u);
  CHECK(draw(0, 0x05, true, 0xff0f1e2du) == 0xff050a0fu);
  puts("scene fade: ok");
  return 0;
}
