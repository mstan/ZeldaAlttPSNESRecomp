#include "zelda_fade.h"

unsigned ZeldaSceneBrightness(const uint8_t *ram, bool transition) {
  if (!ram[0x1b] && !transition) return 15;
  return ram[0x13] & 0x80 ? 0 : ram[0x13] & 15;
}

void ZeldaSceneFade(uint32_t *pixels, size_t count, unsigned brightness) {
  if (brightness >= 15) return;
  for (size_t i = 0; i < count; i++) {
    const uint32_t p = pixels[i];
    const unsigned r = ((p >> 16) & 255) * brightness / 15;
    const unsigned g = ((p >> 8) & 255) * brightness / 15;
    const unsigned b = (p & 255) * brightness / 15;
    pixels[i] = 0xff000000u | (r << 16) | (g << 8) | b;
  }
}
