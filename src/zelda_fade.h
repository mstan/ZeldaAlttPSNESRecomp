#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The game hides scene changes with the console's screen brightness. The
 * expanded scene is drawn from RAM and must be hidden with it. */

/* Brightness of the expanded scene, 0 (dark) to 15, from the game's own copy
 * of INIDISP ($13). Indoors it always counts: a room is loaded with the screen
 * off, one frame before its colors reach the PPU. Outdoors it counts during
 * `transition` only. */
unsigned ZeldaSceneBrightness(const uint8_t *ram, bool transition);

/* Darkens opaque XRGB pixels; 15 leaves them alone. */
void ZeldaSceneFade(uint32_t *pixels, size_t count, unsigned brightness);
