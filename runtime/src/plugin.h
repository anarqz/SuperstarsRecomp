// Native plugins (nx/nx_plugin.h, docs/PLUGINS.md): the runtime's side.
//
// A mod's files are data until the player says otherwise: a plugin is loaded only when its mod is on and listed in
// <data root>/plugins.txt (the launcher's Mods page writes it) or in NX_PLUGINS=a,b. The list is outside mods/, so an
// archive cannot allow itself. NX_NO_PLUGINS=1 loads none.
#pragma once

#include <cstdint>
#include <string>

#include <nx/cpu.h>

namespace nx::plugins {

// ---- the launcher. `mod` is the folder's name, without the '-' of a mod that is off
bool has_code(const std::string& mod);  // it brings a plugin for this system
bool allowed(const std::string& mod);   // in plugins.txt
bool set_allowed(const std::string& mod, bool on);

// ---- the game's life
void load();         // before load_modules
void game_loaded();  // after it
void module_loaded(const char* name, uint64_t base, uint64_t size);
void guest_frame(CPU& c, uint64_t frame);
void on_exit();

}  // namespace nx::plugins
