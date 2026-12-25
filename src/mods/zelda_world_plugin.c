#include "mod_runtime.h"
#include "zelda_world.h"

static void activate(void) {
  ZeldaWorldEnable();
}
SNES_MOD_CONSTRUCTOR(zelda_register_world_plugin) {
  (void)snes_mod_register_reset_callback(ZeldaWorldDisable);
  (void)snes_mod_register_activation_plugin("zelda-alttp.seamless-world",activate);
}
