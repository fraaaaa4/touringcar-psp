// A pass of the main loop whose picture the host leaves out (a PSP that falls behind the clock): the game's step runs
// whole, but the 3D engine's job draws no model and the list the pass ends with is not shown. Host side, never in game
// RAM; without g_want every pass draws.
#pragma once

#include "game/m2e_fast.h"
#include "game/port.h"
#include "gfx/lights.h"

namespace spe::game::picture {

inline bool (*g_want)() = nullptr;  // asked once as each pass starts: draw this one?
inline bool g_out = false;          // the pass that runs is not drawn

inline void begin() {
    steady(G<int>(0x06006200) == 1 && G<int>(0x06006204) == 5);
    g_out = g_want && !g_want(), m2e::g_course = false, gfx::lights::g_cars = 0; }

}  // namespace spe::game::picture
