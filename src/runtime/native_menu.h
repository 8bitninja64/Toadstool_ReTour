// "Recomp Options" inside the game's own Options screen: the port's settings (settings.h, the same ones the
// F1 menu changes) shown in the game's message windows with its font, sounds and controls. See native_menu.cpp.
#pragma once

#include <cstdint>

namespace nativemenu {

// What a change needs from the window app (applied on its thread, like the F1 menu's actions).
enum Apply : uint32_t {
  kApplyDisplay = 1u << 0,     // widescreen, HUD, resolution: overlay Actions::applyDisplay
  kApplyGraphics = 1u << 1,    // post-processing: Actions::applyGraphics
  kApplyFullscreen = 1u << 2,  // Actions::setFullscreen(settings.fullscreen)
  kApplyVolume = 1u << 3,      // Actions::setVolume
  kSave = 1u << 4,             // settings::save()
  kOpenMods = 1u << 5,         // open the mods folder in the file manager (an action row, not a setting)
};

// The changes made since the last call (window app, once per presented frame).
uint32_t takePending();
// The page is open (the game sees no pad input).
bool isOpen();

}  // namespace nativemenu
