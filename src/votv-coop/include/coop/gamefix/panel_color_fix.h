// coop/gamefix/panel_color_fix.h -- repairs all-zero console panel colors in save_settings_C.
//
// In VotV a0.10.0_2, ui_settings_C::load preset sets previousSettingsFile = loadedSettingsObject
// and runs processLockedSettings(), which unconditionally copies color_panelBase/Low/Mid/High/Console
// onto loadedSettingsObject and writes settings.sav. Triggered before those colors are initialized,
// all 5 FLinearColor entries are persisted as (0, 0, 0, 0) -- transparent black -- causing
// ui_consolesAtlas_C::setColors to tint every console text block, border, deco graph and bulb
// black while the red signal orb, freq/polar bars and radar remain visible.
//
// This lane checks activeSettingsFile on lib_C::setSettings PRE and on a throttled Tick() call.
// Only when ALL 5 colors are bitwise-zero (impossible from the UI picker where A == 1) does it
// restore factory defaults from Default__save_settings_C (or safe visible fallbacks if the CDO
// itself is zero), save settings.sav, and (from Tick) dispatch lib_C::setSettings to repaint live
// console widgets and lights immediately.

#pragma once

namespace coop::gamefix::panel_color_fix {

// Register the lib_C::setSettings PRE watch. Idempotent. Any thread.
void Install();

// Throttled game-thread check: heals activeSettingsFile even when lib_C::setSettings ran before
// the script gate was held (single-player and early co-op), then repaints live consoles.
void Tick();

}  // namespace coop::gamefix::panel_color_fix
