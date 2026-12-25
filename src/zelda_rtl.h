#ifndef ZELDA_RTL_H_
#define ZELDA_RTL_H_
#include "common_rtl.h"
#include "common_cpu_infra.h"
#include "snes/snes_regs.h"
#include "zelda_wide.h"

// ALttP's widescreen policy is authored for the snesrev/zelda3 446px logical
// limit: 256 native columns plus 95 columns per side. Wider shared-engine caps
// can expose wrapped tilemap content beyond this game's validated room data.
enum { kZeldaWsExtraMax = 95 };

void ZeldaDrawPpuFrame(void);
void RunOneFrameOfGame(void);
uint32_t ZeldaFrameDriverState(void);
void ZeldaRestoreFrameDriverState(uint32_t state);

// Widescreen game policy (read-only): derive the PPU's per-side visible margin
// from live WRAM (room / scroll bounds) each frame and apply it. Called from
// RtlDrawPpuFrame only while widescreen is active. Reimplemented from snesrev's
// zelda3 ConfigurePpuSideSpace (MIT); see IMPROVEMENTS.md / attribution.
void ZeldaConfigurePpuSideSpace(void);

// Replaces Sprite_PrepOamCoordOrDoubleRet's stock horizontal Carry result
// with bounds expanded by the current adaptive framebuffer margin.
void ZeldaAdjustSpritePrepHorizontalCull(CpuState *cpu);

// The camera's scroll limits indoors. The game keeps one pair for a single
// quadrant and one for a joined row or column ($0600 vertical, $0608
// horizontal), and picks one with quadrant_fullsize_x/y ($A6/$A7); see
// Dungeon_HandleCamera at $02:BA31.
enum { kZeldaRoomLimitsY = 0x600, kZeldaRoomLimitsX = 0x608 };
ZeldaSpan ZeldaRoomSpan(int bounds, int fullsize);

// quadrant_fullsize_x/y as the game sets them after a scroll ($02:B5DC): from
// the room's layout ($040E) and quadrant, and from walls blown open there.
void ZeldaEnteredRoomSize(int *fullsize_x, int *fullsize_y);

#endif  // ZELDA_RTL_H_
