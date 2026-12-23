#include "zelda_rtl.h"
#include "variables.h"
#include "common_cpu_infra.h"
#include "snes/snes.h"
#include "cpu_state.h"
#include "funcs.h"
#include "debug_server.h"
#include "cpu_trace.h"
#include "widescreen.h"  // g_ws_extra, PpuSetExtraSideSpace via snes/ppu.h
#include "snes/interp_bridge.h"
#include "snes/cart.h"
#include "zelda_wide.h"
#include "zelda_world.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef ZELDA_SCHEDULER_LLE
#define ZELDA_SCHEDULER_LLE 0
#endif

static void ZeldaCallThreadRoutine(RecompReturn (*routine)(CpuState *),
                                   uint16 return_address, bool long_call,
                                   unsigned entry_mode);

/* HLE the polyhedral coroutine that the SNES runs on a separate stack
 * (NMI tail context-switches into it; it loops at $09:F81D, runs one
 * slice of Poly_RunFrame, then yields back to main).
 *
 * Our HLE invokes Interrupt_NMI as a plain C call, so the context
 * switch into $09:F81D never executes — `intro_did_run_step` ($7E:1F00)
 * latches at 1 after Intro_AnimateTriforce's first call, and
 * Intro_RunStep is never re-entered. submodule_index sticks at 3
 * (Intro_HandleAllTriforceAnimations only animates; the transition to
 * submodule 4 lives inside Intro_RunStep's case 1, gated on poly_config1
 * decrementing below 225).
 *
 * Mirror the poly thread's loop body exactly (asm at $09:F81D):
 *   if ($7E:1F00 == 0) return;            ; intro_did_run_step
 *   if ($7E:1F0C != 0) return;            ; nmi_flag_update_polyhedral
 *   JSL Polyhedral_EmptyBitMapBuffer
 *   JSR Polyhedral_SetShapePointer
 *   JSR Polyhedral_SetRotationMatrix
 *   JSR Polyhedral_OperateRotation
 *   JSR Polyhedral_DrawPolyhedron
 *   STZ $00      ; intro_did_run_step = 0
 *   LDA #$FF     ; (m=1)
 *   STA $0C      ; nmi_flag_update_polyhedral = $FF
 *
 * One slice per host frame. NMI_UpdateIRQGFX at $80:9347 will clear
 * nmi_flag_update_polyhedral back to 0 on the next vblank-equivalent
 * (it's emitted by the recomp as part of Interrupt_NMI's chain), so the
 * two-flag handshake remains intact.
 *
 * Poly thread enters at $09:F81D with D=$1F00, DB=$09, PB=$09, P=$30
 * (m=1, x=1) per kPolyThreadInit. Follow each callee's width changes;
 * save/restore main-thread CPU context around the slice so subsequent
 * main-thread code keeps its own registers and stack.
 */
static void ZeldaRunPolyLoop(void) {
  if (g_ram[0x1F00] == 0)    return;   /* intro_did_run_step */
  if (g_ram[0x1F0C] != 0)    return;   /* nmi_flag_update_polyhedral */

  cpu_mirrors_to_p(&g_cpu);
  const CpuState main_cpu = g_cpu;

  /* kPolyThreadInit restores 13 bytes from $1F32..$1F3E before
   * entering $09:F81D. Guest calls must use that thread's stack and
   * paired return frames, rather than popping through the main stack
   * into the HUD variables at $0202. */
  g_cpu.S      = 0x1F3E;
  g_cpu.D      = 0x1F00;
  g_cpu.DB     = 0x09;
  g_cpu.PB     = 0x09;
  g_cpu.P      = 0x30;            /* m=1, x=1, others clear */
  cpu_p_to_mirrors(&g_cpu);

  /* Preserve the original callees' width transitions: shape leaves M0X0,
   * the matrix leaves M0X1, and rotation restores M1X1. */
  ZeldaCallThreadRoutine(Polyhedral_EmptyBitMapBuffer_M1X1, 0xF828, true, 3);
  ZeldaCallThreadRoutine(Polyhedral_SetShapePointer_M1X1, 0xF82B, false, 3);
  ZeldaCallThreadRoutine(Polyhedral_SetRotationMatrix_M0X0, 0xF82E, false, 0);
  ZeldaCallThreadRoutine(Polyhedral_OperateRotation_M0X1, 0xF831, false, 1);
  ZeldaCallThreadRoutine(Polyhedral_DrawPolyhedron_M1X1, 0xF834, false, 3);

  /* The coroutine has separate registers, but its bus work still elapsed. */
  const uint64_t cycles = g_cpu.cycles;
  const uint64_t master_cycles = g_cpu.master_cycles;
  const uint64_t coprocessor_master_cycles = g_cpu.coprocessor_master_cycles;
  const uint8 open_bus = g_cpu.open_bus;
  g_cpu = main_cpu;
  g_cpu.cycles = cycles;
  g_cpu.master_cycles = master_cycles;
  g_cpu.coprocessor_master_cycles = coprocessor_master_cycles;
  g_cpu.open_bus = open_bus;

  g_ram[0x1F00] = 0x00;
  g_ram[0x1F0C] = 0xFF;
}

static void ZeldaRestoreMainCpuAbi(void) {
  /* Host-frame entry/exit calls are not real JSR/IRQ return paths. Keep the
   * top-level main stack at the reset-loop baseline before handing control
   * back to generated game code. */
  g_cpu.S  = 0x01FF;
  g_cpu.D  = 0x0000;
  g_cpu.DB = 0x00;
  g_cpu.PB = 0x00;
}

// Read-only accessors over the recompiled ROM's WRAM image. Offsets are the
// US-ROM WRAM addresses documented by snesrev/zelda3 (src/variables.h); the
// recompiled game maintains the same variables at the same addresses (banks
// $00-$3F mirror WRAM $0000-$1FFF, see common_rtl.c). g_ram is the 128KB WRAM.
extern uint8 g_ram[];
#define ZW8(off)  ((int)g_ram[(off)])
#define ZW16(off) ((int)(g_ram[(off)] | (g_ram[(off) + 1] << 8)))

static int ZwMax0(int v) { return v > 0 ? v : 0; }

void ZeldaAdjustSpritePrepHorizontalCull(CpuState *cpu) {
  if (!g_ws_active || g_ws_extra <= 0)
    return;

  // Sprite_PrepOamCoordOrDoubleRet uses a 64-pixel safety band around the
  // authentic 256-pixel view. Preserve that band while moving both horizontal
  // limits outward by the adaptive framebuffer margin. This hook runs after
  // the generated routine's stock CMP, so it only needs to replace Carry.
  int extra = g_ws_extra > kZeldaWsExtraMax ? kZeldaWsExtraMax : g_ws_extra;
  uint16 x = (uint16)ZW16(cpu->D);
  bool outside = (uint16)(x + 0x40 + extra) >=
                 (uint16)(0x170 + extra * 2);
  cpu->_flag_C = outside;
  if (outside)
    cpu->P |= 0x01;
  else
    cpu->P &= (uint8)~0x01;
}

/* The picture of the current frame: which scenes it shows, and where. */
static struct {
  ZeldaWideView view;
  int x, y, extra, bottom;
  bool rows;        /* margins are set per row from `view` */
  bool wave;        /* rows are shifted one by one */
  bool spotlight;   /* the closing or opening circle is up */
} s_wide;

/* The room Link leaves through a door. By the time the scroll starts, the
 * game has replaced half of its tilemap with the next room. */
static struct {
  bool valid;
  uint64_t generation;
  ZeldaSpan x, y;
  uint16_t map[2][64 * 64];
} s_left_room;

/* Exits and entrances run the spotlight in modules of their own, over the
 * scene that is still or already on screen. */
static int ZwSceneModule(int main_module) {
  switch (main_module) {
    case 0x06: case 0x08:             /* loading, with the picture off */
    case 0x0f: case 0x10:             /* spotlight closes, opens */
    case 0x11: case 0x12:             /* falling into a dungeon, game over */
      return ZW8(0x1b) ? 7 : 9;       /* player_is_indoors */
    case 0x0e:                        /* a menu: the module it overlays */
      return ZW8(0x10c);
    default:
      return main_module;
  }
}

/* The light cone of a dark room is made for the 256-wide view. */
static bool ZwLanternCone(void) {
  return ZW8(0x458) && ZW8(0x1d);     /* hdr_dungeon_dark_with_lantern, TS_copy */
}

static ZeldaSpan ZwRoomSpan(int bounds, int fullsize) {
  const int i = (fullsize >> 1) * 2;
  return (ZeldaSpan){ZW16(bounds + i), ZW16(bounds + 4 + i)};
}

/* quadrant_fullsize_x/y as the game sets them after the scroll ($02B5E0). */
static void ZwEnteredRoomSize(int *fullsize_x, int *fullsize_y) {
  const uint8_t *flags = cart_getRomPtr(g_snes->cart, 0x02, 0xb5ac);
  *fullsize_x = ZW8(0xa6);
  *fullsize_y = ZW8(0xa7);
  if (!flags) return;
  const int f = flags[(ZW8(0x40e) | ZW8(0xa9) | ZW8(0xaa)) & 31];
  *fullsize_x = ZW8(0x452) || !(f & (ZW8(0xa9) ? 2 : 1)) ? 2 : 0;
  *fullsize_y = ZW8(0x453) || !(f & (ZW8(0xaa) ? 8 : 4)) ? 2 : 0;
}

static ZeldaSpan ZwAreaSpan(int first, int size) {
  return (ZeldaSpan){first, first + size - 256};
}

/* The two tilemaps of a room, as 64 x 64 cells in reading order. */
static unsigned ZwMapWord(int layer, int col, int row) {
  return (PPU_bgTilemapAdr(g_ppu, layer) + ((row & 31) << 5 | (col & 31)) +
          (col & 32 ? 0x400 : 0) + (row & 32 ? 0x800 : 0)) & 0x7fff;
}

static void ZwKeepRoomTiles(void) {
  for (int layer = 0; layer < 2; layer++) {
    if ((g_ppu->bgXsc[layer] & 3) != 3) {
      s_left_room.valid = false;
      return;
    }
    for (int row = 0; row < 64; row++)
      for (int col = 0; col < 64; col++)
        s_left_room.map[layer][row * 64 + col] =
            g_ppu->vram[ZwMapWord(layer, col, row)];
  }
}

static void ZwKeepRoom(void) {
  s_left_room.valid = true;
  ZwKeepRoomTiles();
  s_left_room.x = ZwRoomSpan(0x608, ZW8(0xa6));
  s_left_room.y = ZwRoomSpan(0x600, ZW8(0xa7));
  s_left_room.generation = RtlStateGeneration();
}

/* The world position a 10-bit scroll register shows, near a known one. */
static int ZwScrolledTo(int near_pos, int ppu) {
  const int d = (ppu - near_pos) & 0x3ff;
  return near_pos + (d & 0x200 ? d - 0x400 : d);
}

/* The picture still shows the last frame's scroll position. */
static int ZwShownScroll(int wram, int ppu) {
  const int shown = ZwScrolledTo(wram, ppu);
  return abs(shown - wram) <= 16 ? shown : wram;
}

/* Finds the two scenes of a scroll. True when the rows need `s_wide.view`. */
static bool ZwScrollView(int main_module, int submodule) {
  const int x = ZwShownScroll(ZW16(0xe2), g_ppu->hScroll[1]);
  const int y = ZwShownScroll(ZW16(0xe8), g_ppu->vScroll[1]);
  ZeldaSpan ax, ay, bx, by;
  if (main_module == 9 && submodule >= 1 && submodule <= 8 && ZW16(0x8a) < 128) {
    /* The bounds change when the scroll has ended, the area number before. */
    const uint8_t *heads = cart_getRomPtr(g_snes->cart, 0x02, 0xa5ec);
    if (!heads) return false;
    const int area = heads[ZW8(0x8a) & 63];
    int size = 512;
    for (int i = 0; i < 64; i++)
      if (i != area && heads[i] == area) size = 1024;
    ax = (ZeldaSpan){ZW16(0x604), ZW16(0x606)};
    ay = (ZeldaSpan){ZW16(0x600), ZW16(0x602)};
    bx = ZwAreaSpan((area & 7) * 512, size);
    by = ZwAreaSpan((area >> 3) * 512, size);
  } else if (main_module == 7 && (submodule == 1 || submodule == 2) &&
             !ZwLanternCone() && s_left_room.valid &&
             s_left_room.generation == RtlStateGeneration()) {
    int fullsize_x, fullsize_y;
    ZwEnteredRoomSize(&fullsize_x, &fullsize_y);
    ax = s_left_room.x;
    ay = s_left_room.y;
    bx = ZwRoomSpan(0x608, fullsize_x);
    by = ZwRoomSpan(0x600, fullsize_y);
  } else if (main_module == 9 && submodule == 0x23) {
    /* Magic mirror: every row waves, the area's edge with it. */
    ax = bx = (ZeldaSpan){ZW16(0x604), ZW16(0x606)};
    ay = by = (ZeldaSpan){ZW16(0x600), ZW16(0x602)};
    s_wide.wave = true;
  } else {
    return false;
  }
  s_wide.view = ZeldaWideViewFor(ax, ay, bx, by, x, y);
  s_wide.view.streamed = main_module == 9;
  s_wide.x = x;
  s_wide.y = y;
  return true;
}

/* The game uploads the entered room in quarters, the far half only after the
 * scroll, over the room being left. Give the side columns both rooms: the
 * new one from the game's own room map in WRAM, the old one from our copy.
 * Drawing memory only. */
static const uint16_t *ZwDoorTiles(void) {
  static uint16_t vram[0x8000];
  /* Submodule 1 scrolls within one room: nothing is replaced. */
  if (ZW8(0x10) != 7 || ZW8(0x11) != 2 || !s_wide.rows) return NULL;
  for (int layer = 0; layer < 2; layer++)
    if ((g_ppu->bgXsc[layer] & 3) != 3) return NULL;
  memcpy(vram, g_ppu->vram, sizeof(vram));
  for (int layer = 0; layer < 2; layer++) {
    const int room = layer ? 0x2000 : 0x4000;   /* dung_bg2, dung_bg1 */
    const int hs = g_ppu->hScroll[layer], vs = g_ppu->vScroll[layer];
    for (int row = vs >> 3; row <= (vs + 224) >> 3; row++) {
      const int world_y = s_wide.y + row * 8 + 4 - vs;
      int left, right;
      ZeldaWideRowMargins(&s_wide.view, s_wide.x, world_y, s_wide.extra,
                          &left, &right);
      for (int col = (hs - left) >> 3; col <= (hs + 255 + right) >> 3; col++) {
        if (col >= hs >> 3 && col <= (hs + 255) >> 3) continue;
        const int world_x = s_wide.x + col * 8 + 4 - hs;
        const int cell = (row & 63) * 64 + (col & 63);
        vram[ZwMapWord(layer, col, row)] =
            ZeldaWideEntered(&s_wide.view, world_x, world_y)
                ? (uint16_t)ZW16(room + cell * 2)
                : s_left_room.map[layer][cell];
      }
    }
  }
  return vram;
}

/* The hardware window ends at the native picture; continue its circle over
 * the sides, and over the status bar that stands there. */
static void ZwCutSpotlightRow(int line, int win_left, int win_right) {
  const int radius = ZW8(0x67c) + (ZW8(0x67e) ? -7 : 7);  /* already stepped */
  const int width = 256 + 2 * g_ppu->extraLeftRight;
  uint32_t *row = (uint32_t *)&g_ppu->renderBuffer[(line - 1) * g_ppu->renderPitch];
  int left, right;
  if (!ZeldaWideSpotlightRow(win_left, win_right,
          ZW16(0x22) - ZW16(0xe2) + 8,
          line - 1 - (ZW16(0x20) - ZW16(0xe8) + 12), radius, &left, &right)) {
    left = width;
    right = width;
  }
  left += g_ppu->extraFrameLeft;
  right += g_ppu->extraFrameLeft + 1;
  for (int x = 0; x < width; x++)
    if (x < left || x >= right) row[x] = 0;
}

static bool ZwSpotlightShown(void) {
  const int m = ZW8(0x10);
  return (m == 0x0f || m == 0x10 || m == 0x12 || m == 0x06 || m == 0x08 ||
          (m == 7 && ZW8(0x11) == 0x0f)) &&
      IS_SCREEN_WINDOWED(g_ppu, 0, 1) && (GET_WINDOW_FLAGS(g_ppu, 1) & 3) == 3;
}

void ZeldaConfigurePpuSideSpace(void) {
  // Reimplementation of zelda3's ConfigurePpuSideSpace (snesrev/zelda3, MIT)
  // over the recomp's live WRAM. Derives the per-side visible margin from the
  // current scroll position and room/overworld bounds, clamped so backgrounds
  // never reveal past the real room edge; PpuSetExtraSideSpace further clamps
  // each side to the configured framebuffer capacity (g_ws_extra). On screens
  // not handled here the margin stays 0 => centered pillarbox.
  //
  // Re-establish the centering budget every frame (ppu_reset zeroes it on soft
  // reset / load-state) and start the per-side margins at 0 (pillarbox).
  PpuSetExtraSpaceCentered(g_ppu, (uint8_t)g_ws_extra);

  int extra_left = 0, extra_right = 0, extra_bottom = 0;

  int main_module = ZW8(0x10);          // main_module_index   ($7E:0010)
  int submodule   = ZW8(0x11);          // submodule_index     ($7E:0011)
  // The seamless world view draws its own scene changes.
  int mod = !ZeldaWorldEnabled() ? ZwSceneModule(main_module) :
      main_module == 14 ? ZW8(0x10C) : main_module;

  int bg2hofs = ZW16(0xE2);             // BG2HOFS_copy2 (horiz scroll, $7E:00E2)
  int bg2vofs = ZW16(0xE8);             // BG2VOFS_copy2 (vert scroll,  $7E:00E8)

  if (mod == 9) {
    // Overworld. ow_scroll_vars0 @ $7E:0600 = uint16 {ystart,yend,xstart,xend}.
    if (main_module == 14 && submodule == 7 && ZW8(0x200) >= 4) {
      // World map (overworld_map_state >= 4): full margin, no bounds to clamp.
      extra_left = extra_right = kPpuExtraLeftRight;
      extra_bottom = 16;
    } else {
      int ow_yend   = ZW16(0x602);
      int ow_xstart = ZW16(0x604);
      int ow_xend   = ZW16(0x606);
      extra_left   = bg2hofs - ow_xstart;
      extra_right  = ow_xend - bg2hofs;
      extra_bottom = ow_yend - bg2vofs;
    }
  } else if (mod == 7) {
    // Dungeon. room_bounds_x @ $7E:0608, room_bounds_y @ $7E:0600 (uint16 v[4]).
    // Skip the horizontal widen while the dark-room lantern light cone is up.
    if (!ZwLanternCone()) {
      int qm = ZW8(0xA6) >> 1;          // quadrant_fullsize_x >> 1  (0 or 1)
      int bx_lo = ZW16(0x608 + qm * 2);         // room_bounds_x.v[qm]
      int bx_hi = ZW16(0x608 + (qm + 2) * 2);   // room_bounds_x.v[qm+2]
      extra_left  = ZwMax0(bg2hofs - bx_lo);
      extra_right = ZwMax0(bx_hi - bg2hofs);
    }
    int qy = ZW8(0xA7) >> 1;            // quadrant_fullsize_y >> 1
    int by_hi = ZW16(0x600 + (qy + 2) * 2);     // room_bounds_y.v[qy+2]
    extra_bottom = ZwMax0(by_hi - bg2vofs);
  } else if (mod == 20 || mod == 0 || mod == 1) {
    // Attract/intro/title scenes that pan a full scene: full margin.
    extra_left = extra_right = kPpuExtraLeftRight;
    extra_bottom = 16;
  }

  PpuSetExtraSideSpace(g_ppu, extra_left, extra_right, extra_bottom);

  memset(&s_wide, 0, sizeof(s_wide));
  s_wide.extra = g_ws_extra;
  s_wide.bottom = extra_bottom;
  if (!ZeldaWorldEnabled()) {
    s_wide.spotlight = ZwSpotlightShown();
    s_wide.rows = ZwScrollView(main_module, submodule);
    if (main_module == 7 && submodule == 0)
      ZwKeepRoom();
    else if (main_module == 7 && submodule == 2 && ZW8(0xb0) <= 4)
      ZwKeepRoomTiles();                /* a shutter may still be moving */
  }

  // --- Tier D: widescreen HUD split (self-contained; revert this block to ----
  // pluck it out). The BG3 status strip is 256-wide tilemap content that
  // otherwise floats centered in the wide frame. Re-anchor its outer groups to
  // the screen edges: left group = magic meter (tiles 2-4) + Y-item box (5-7)
  // -> left edge; center = rupee/bomb/arrow/key counts (8-19) -> stay centered;
  // right group = hearts + LIFE (20+) -> right edge. The magic-meter column is
  // the tallest element and (with BG3's gameplay scroll) its lower rows reach
  // ~scanline 63, so the split band is 64px tall to keep the whole bar in one
  // piece rather than vertically clipping it. Only during
  // actual gameplay (overworld 9 / dungeon 7), where BG3 shows just the status
  // strip. Module 14/submodule 2 is the text renderer layered over the saved
  // gameplay module, so retain the split there; other interface states such as
  // dungeon/world maps and item menus render normally. The PPU primitive also
  // self-disables on any frame
  // BG3 carries a real window (e.g. transition irises). Entirely BG3 tiles —
  // no OAM elements in the bar, so nothing is left behind. (snesrev/zelda3 +
  // xander-haj/Z3R HUD-rearrange concept; see IMPROVEMENTS.md.)
  bool gameplay_hud = main_module == 7 || main_module == 9 ||
      (main_module != 14 && !ZeldaWorldEnabled() && (mod == 7 || mod == 9)) ||
      (main_module == 14 && submodule == 2 && (mod == 7 || mod == 9));
  if (gameplay_hud) {
    PpuSetWidescreenHudSplit(g_ppu, 64, 64, 160);
    PpuSetWidescreenHudAlwaysVisible(g_ppu, true);
  } else {
    PpuSetWidescreenHudSplit(g_ppu, 0, 0, 0);
    PpuSetWidescreenHudAlwaysVisible(g_ppu, false);
  }
  // --- end Tier D HUD split -----------------------------------------------
}

void ZeldaDrawPpuFrame(void) {
  SimpleHdma hdma_chans[3];

  Dma *dma = g_dma;

  dma_startDma(dma, HDMAEN_copy, true);

  SimpleHdma_Init(&hdma_chans[0], &dma->channel[5]);
  SimpleHdma_Init(&hdma_chans[1], &dma->channel[6]);
  SimpleHdma_Init(&hdma_chans[2], &dma->channel[7]);

  int trigger = g_snes->vIrqEnabled ? g_snes->vTimer + 1 : -1;

  const bool wide = g_ws_active && g_ppu->renderBuffer && PpuPixelsRequested();
  if (wide) g_ppu->renderVram = ZwDoorTiles();
  for (int i = 0; i <= 224; i++) {
    if (wide && s_wide.rows) {
      int left, right;
      const int x = s_wide.wave ? ZwScrolledTo(s_wide.x, g_ppu->hScroll[1])
                                : s_wide.x;
      ZeldaWideRowMargins(&s_wide.view, x, s_wide.y + i, s_wide.extra,
                          &left, &right);
      PpuSetExtraSideSpace(g_ppu, left, right, s_wide.bottom);
    }
    const int win_left = g_ppu->window1left, win_right = g_ppu->window1right;
    ppu_runLine(g_ppu, i);
    if (wide && s_wide.spotlight && i) ZwCutSpotlightRow(i, win_left, win_right);
    SimpleHdma_DoLine(&hdma_chans[0]);
    SimpleHdma_DoLine(&hdma_chans[1]);
    SimpleHdma_DoLine(&hdma_chans[2]);
    //    dma_doHdma(snes->dma);
    if (i == trigger) {
      // Simulate hardware IRQ latch: I_IRQ's first instruction reads HW_TIMEUP
      // ($4211) and branches on the N flag to distinguish timer-IRQ from
      // other sources. recomp_hw.c's ReadReg(0x4211) returns g_snes->inIrq<<7
      // and clears the flag; assert it here so the handler takes the
      // timer-IRQ path instead of exiting immediately.
      CpuState saved_cpu = g_cpu;
      g_snes->inIrq = true;
      I_IRQ(&g_cpu);
      g_cpu = saved_cpu;
      trigger = g_snes->vIrqEnabled ? g_snes->vTimer + 1 : -1;
    }
  }
  if (wide) g_ppu->renderVram = NULL;
}

static bool g_did_reset, g_first_frame_done;
uint32_t ZeldaFrameDriverState(void) {
  return g_did_reset | (g_first_frame_done << 1);
}
void ZeldaRestoreFrameDriverState(uint32_t state) {
  g_did_reset = (state & 1) != 0;
  g_first_frame_done = (state & 2) != 0;
}

static void ZeldaCallThreadRoutine(RecompReturn (*routine)(CpuState *),
                                   uint16 return_address, bool long_call,
                                   unsigned entry_mode) {
  CpuState *cpu = &g_cpu;
  const uint16 stack = cpu->S;
  const uint8 bank = cpu->PB;
  if ((((unsigned)cpu->m_flag << 1) | cpu->x_flag) != entry_mode) {
    fprintf(stderr, "[zelda] unexpected scheduler widths before return $%04X\n",
            return_address + 1u);
    abort();
  }
  /* Native RTS/RTL reads the guest return frame. Use the real address so
   * a routine that observes its caller sees the original stack bytes. */
  if (long_call) {
    cpu_write8(cpu, 0, cpu->S, bank);
    --cpu->S;
  }
  cpu_write8(cpu, 0, cpu->S, (uint8)(return_address >> 8));
  --cpu->S;
  cpu_write8(cpu, 0, cpu->S, (uint8)return_address);
  --cpu->S;
  cpu->host_return_valid = long_call ? 3 : 2;
  if (routine(cpu) != RECOMP_RETURN_NORMAL || cpu->S != stack) {
    fprintf(stderr, "[zelda] invalid scheduler return at $%04X, stack $%04X (expected $%04X)\n",
            return_address + 1u, cpu->S, stack);
    abort();
  }
  cpu->host_return_valid = 0;
  cpu->PB = bank;
}

#if !ZELDA_SCHEDULER_LLE
extern int g_interp_apu_driving;
static void (*zelda_previous_pc_hook)(uint32_t, int, int);
static void ZeldaRequireHostSchedulerOpcode(uint32_t pc, int m, int x) {
  /* The shared observer also sees region-paced native instructions. The
   * bridge clears its driving flag around those native calls, and invokes
   * this observer before interp816_runOpcode for an interpreted instruction. */
  /* This provider replaces the original main-loop scheduler only. Ordinary
   * guest routines retain the authoritative CPU dispatcher and its existing
   * AOT/interpreter coverage. No guest scheduler instruction may run here. */
  if (g_interp_apu_driving && pc >= 0x008034 && pc < 0x008061) {
    fprintf(stderr, "[zelda] HLE scheduler entered guest interpreter at $%06X M%dX%d\n",
            (unsigned)pc, m, x);
    abort();
  }
  if (zelda_previous_pc_hook) zelda_previous_pc_hook(pc, m, x);
}
static void ZeldaRequireHostScheduler(void) {
  static bool initialized;
  if (!initialized) {
    zelda_previous_pc_hook = g_interp_bridge_pc_hook;
    g_interp_bridge_pc_hook = ZeldaRequireHostSchedulerOpcode;
    fprintf(stderr, "[zelda] frame scheduler: HLE; owned scheduler interpretation disabled; guest CPU dispatcher active\n");
    initialized = true;
  }
}
#endif

void RunOneFrameOfGame(void) {
#if !ZELDA_SCHEDULER_LLE
  ZeldaRequireHostScheduler();
#endif
  // First-call reset gate. Was previously `if (*(uint16*)$7F8000 == 0) I_RESET()`,
  // which silently relied on WRAM being zero-initialized at power-on. Real hardware
  // (and snes9x) power-on WRAM is 0x55, so that check would never fire and I_RESET
  // would be skipped, leaving $0100 (GameMode) at 0x55 — out-of-bounds for the
  // 42-entry dispatch table at PC 0x009329. Use a host-side bool instead so the
  // gate is independent of WRAM contents.
  if (!g_did_reset) {
    cpu_state_init(&g_cpu, g_ram);
    cpu_trace_px_breadcrumb(&g_cpu, 0x1000, "after_cpu_state_init");
    I_RESET(&g_cpu);
    cpu_trace_px_breadcrumb(&g_cpu, 0x1001, "after_I_RESET");
    g_did_reset = true;
  }
  cpu_trace_px_breadcrumb(&g_cpu, 0x2000, "before_NMI_or_Internal");
  // NMI handler runs BEFORE the main-loop game code each frame.
  //
  // On real hardware NMI fires at vblank start (between frames).
  // Its handler polls HW_JOY ($4218/$4219) into the $15-$18 mirror;
  // the next frame's game logic reads that mirror. Demo inputs are
  // applied INSIDE the main loop by overwriting $15/$16; if NMI's
  // poll runs LAST it clobbers the demo bytes with the empty
  // controller state ($00) and the end-of-frame mirror reads as 0.
  //
  // Per snes9x oracle trace at GM=07: emu's per-frame writer order
  // is poll($86B2/$86C1) → DamagePlayer($F62F/$F631) → GameMode07
  // demo-override($9C93/$9C9C); demo bytes are LAST and stick. With
  // recomp's prior `Internal(); auto_00_816A()` order, PollJoypad
  // ran last instead, leaving $15/$16=$00. End-of-frame snapshot
  // diverges from oracle, and demo timing skews because the
  // VariousPromptTimer / TitleInputIndex tick keys off observable
  // input state.
  //
  // Frame 0 is special: real hardware fires the first NMI AFTER
  // I_RESET completes AND the main loop has had time to set up flags
  // (notably SEP #$10 → x=1). If we run I_NMI before Internal on the
  // very first frame, I_NMI's PHP captures I_RESET-end's P (x=0); its
  // RTI then restores x=0 to the main loop. Subsequent ProcessGameMode
  // → UploadGraphicsFiles_Layer3 → TAY at $00:A9A5 then runs as 16-bit,
  // copying A's polluted high byte into Y, indexing past the GFX bank
  // table and writing $7E (instead of $0B) to $7E:008C. Skip I_NMI on
  // frame 0 so the order matches hardware: I_RESET → main loop →
  // (vblank) → I_NMI → main loop → ...
  // Assert NMI-pending so the recompiled NMI handler's read of $4210
  // (RDNMI) returns bit 7 = 1, matching real hardware. snes_readReg
  // clears the latch on read.
  if (g_first_frame_done) {
    CpuState saved_cpu = g_cpu;
    g_snes->inNmi = true;
    /* NMI handler at $00:80C9. zelda3 names it Interrupt_NMI; recompiler
     * emits the body under that name (no `I_NMI` alias). */
    cpu_push_interrupt_frame(&g_cpu);
    Interrupt_NMI(&g_cpu);
    /* HLE thread-context-switch restore (2026-05-17). Interrupt_NMI's
     * asm ends with a polyhedral-thread context switch (TCS to poly
     * stack + PLB/PLD/PLY/PLX/PLA from kPolyThreadInit, then RTI). On
     * real hardware RTI pops PC from the poly stack and resumes the
     * poly thread, which eventually yields back to the main thread
     * (restoring main's D=0, etc.). Our HLE invokes Interrupt_NMI as
     * a plain C function — RTI just returns to C, leaving D=$1F00
     * (the poly-thread state pulled off the switched stack). That
     * leaks into Module_MainRouting / Module00_Intro, whose DP-rel
     * accesses then land at $7E:1Fxx instead of $7E:00xx. Module00's
     * dispatch reads $7E:1F11 (= 0 because Polyhedral wiped it),
     * dispatches case 0 → Intro_Init, jingle replays every cycle.
     * Snes9x oracle confirmed: real game has submodule_index at
     * $7E:0011 (D=0); recomp had it at $7E:1F11 (D=$1F00). Restore
     * main-thread CPU state here so the stack-switch branch cannot leak
     * S/A/X/Y/P either. Then re-establish the host ABI's D/DB/PB=0
     * contract so subsequent C-host module calls see the correct memory map. */
    g_cpu = saved_cpu;
    ZeldaRestoreMainCpuAbi();
    cpu_trace_px_breadcrumb(&g_cpu, 0x2001, "after_I_NMI");
    /* One slice of the polyhedral coroutine per host frame. See
     * ZeldaRunPolyLoop comment for the leak this fixes. */
    ZeldaRunPolyLoop();
  }
  cpu_trace_px_breadcrumb(&g_cpu, 0x2002, "before_Internal");
  ZeldaRestoreMainCpuAbi();
  /* Rearm the P.X tripwire here so the first x=1→0 transition INSIDE
   * Internal() (the main game loop) is captured fresh. The earlier
   * boot-time REP #$38 in I_RESET is expected and intentional; we only
   * want to know where x flips during ProcessGameMode dispatch. */
  cpu_trace_arm_px_tripwire();
  waiting_for_vblank = 0xFF;
#if ZELDA_SCHEDULER_LLE
  interp_bridge_run_scheduler(&g_cpu, 0x008034, 0x008034, 0x0012);
#else
  /* The host owns NMI and the polyhedral slice. Enter the active frame
   * with RESET's SEP #$30 widths and the results of the vblank read/CLI. */
  g_cpu.m_flag = g_cpu.x_flag = 1;
  g_cpu.X &= 0xFFu;
  g_cpu.Y &= 0xFFu;
  cpu_write_a_m(&g_cpu, waiting_for_vblank);
  g_cpu._flag_I = 0;
  const uint8 frame = (uint8)(cpu_read8(&g_cpu, 0, 0x1a) + 1);
  cpu_write8(&g_cpu, 0, 0x1a, frame);
  g_cpu._flag_N = (frame & 0x80) != 0;
  g_cpu._flag_Z = frame == 0;
  cpu_mirrors_to_p(&g_cpu);

  ZeldaCallThreadRoutine(ClearOamBuffer_M1X1, 0x8055, false, 3);
  ZeldaCallThreadRoutine(Module_MainRouting_M1X1, 0x8059, true, 3);
  ZeldaCallThreadRoutine(NMI_PrepareSprites_M1X1, 0x805c, false, 3);
  cpu_write8(&g_cpu, 0, 0x12, 0);
#endif
  ZeldaRestoreMainCpuAbi();
  cpu_trace_px_breadcrumb(&g_cpu, 0x2003, "after_Internal");
  g_first_frame_done = true;
}
