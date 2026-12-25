/* Title policy and world compositor on the shared engine host. */
#include "desktop/host_main.h"
#include "desktop/config.h"
#include "desktop/widescreen_mod.h"
#include "mod_runtime.h"
#include "snesrecomp_rom_identity.h"
#include "snes/ppu.h"
#include "widescreen.h"
#include "zelda_rtl.h"
#include "zelda_world.h"
#include "zelda_spc_player.h"
#include <string.h>

#ifdef RECOMP_LAUNCHER
#include "recomp_launcher.h"
#ifdef RECOMP_LAUNCHER_HAS_CAMERA_ZOOM
static void configure_camera(RecompLauncherCGameInfo *info) {
  info->camera_zoom_feature = "seamless-world";
  info->camera_zoom_pixel_base = 3;
}
#endif
#endif

extern const RtlGameInfo kSmwGameInfo;
static void prepare_frame(int dw, int dh, int *width, int *height) {
  SnesWidescreenSettings settings = SNES_WIDESCREEN_DEFAULTS;
  /* The seamless world view projects from the 256-wide picture and fills the
   * window by itself; Widescreen covers the scenes it leaves to the game. */
  settings.enabled = g_config.widescreen && !ZeldaWorldDrawsScene();
  char aspect[16] = "fit";
  snes_mod_runtime_feature_option_value_c("zelda-alttp.enhancement.widescreen",
      "widescreen", "aspect", aspect, sizeof(aspect));
  settings.aspect = !strcmp(aspect, "16:9") ? SNES_WIDESCREEN_16_9 :
      !strcmp(aspect, "21:9") ? SNES_WIDESCREEN_21_9 :
      !strcmp(aspect, "32:9") ? SNES_WIDESCREEN_32_9 : SNES_WIDESCREEN_FIT;
  *width = SnesWidescreenFrameWidth(&settings, dw, dh, 256, 224, kPpuMaxFrameWidth);
  *height = 224;
}
static void begin_frame(unsigned number) {
  (void)number;
  if (g_ws_active) {
    /* The PPU only writes the columns inside the current side margins. Clear
     * the frame first, or the rest keeps the pixels of earlier frames. */
    memset(g_ppu->renderBuffer, 0, (size_t)g_ppu->renderPitch * 224);
    ZeldaConfigurePpuSideSpace();
  }
  ZeldaWorldPrepareNativeHud();
}
static int world_event(const SDL_Event *event) { return ZeldaWorldEvent(event); }
static int world_pause(int paused) { return ZeldaWorldPollUI(paused != 0); }
static int present_world(const uint8_t *field, int width, int height,
    int dw, int dh, SnesDesktopPresentSurface *out) {
  if (!ZeldaWorldEnabled()) return 0;
  static uint8_t native[kPpuMaxFrameWidth * 240 * 4];
  RtlWidescreenPresent(native, (size_t)width * 4, field, width, height);
  int w = width, h = height;
  const uint32_t *world = ZeldaWorldPresent((const uint32_t *)native, width, dw, dh, &w, &h);
  out->pixels = world ? world : (const uint32_t *)native;
  out->width = world ? w : width;
  out->height = world ? h : height;
  out->pitch = (size_t)out->width * 4;
  return 1;
}
static void viewport(int fw, int fh, int dw, int dh, SnesDisplayViewport *out) {
  if (ZeldaWorldDrawsScene())
    *out = SnesDisplayAspect_FitViewport((double)fw / fh, dw, dh);
}
int main(int argc, char **argv) {
  const SnesDesktopHostGame game = {
#ifdef RECOMP_LAUNCHER_HAS_CAMERA_ZOOM
      .configure_launcher = configure_camera,
#endif
      .display_name = "The Legend of Zelda: A Link to the Past",
      .window_title = "The Legend of Zelda: A Link to the Past",
      .launcher_title = "The Legend of Zelda: A Link to the Past", .region = "USA",
      .rom_file = SNESRECOMP_ROM_FILE,
      .expected_sha256_hex = SNESRECOMP_ROM_EXPECTED_SHA256,
      .expected_crc32_hex = SNESRECOMP_ROM_EXPECTED_CRC32,
      .game_id = SNESRECOMP_ROM_GAME_ID, .build_version = SNESRECOMP_BUILD_VERSION,
      .game_info = &kSmwGameInfo, .num_players = 1, .debug_port = 4380,
      .sram_path = "saves/zelda.srm",
      .rewind_settings = 1, .in_game_launcher = 1, .display_aspect_supported = 1,
      .shader_supported = 1, .widescreen_supported = 1, .native_widescreen = 1,
      .prepare_frame = prepare_frame, .begin_sim_frame = begin_frame,
      .create_spc_player = SmwSpcPlayer_Create, .on_machine_ready = ZeldaWorldSetup,
      .attach_window = ZeldaWorldAttachWindow, .handle_event = world_event,
      .poll_pause = world_pause, .present_frame = present_world, .compute_viewport = viewport,
  };
  return snesrecomp_desktop_main(&game, argc, argv);
}
