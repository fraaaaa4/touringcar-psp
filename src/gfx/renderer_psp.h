// The PSP's renderer (renderer_psp.cpp): the VDP1's lists and the VDP2's layers on the PSP's graphics chip.
#pragma once

#include <cstdint>

#include "gfx/renderer.h"

namespace spe::gfx {

void psp_init();
void psp_shutdown();
// Shows the frame the GE drew. The host calls it at the paced start of a field, in the vertical blank when the machine is
// on time; a new frame's drawing calls it too, as the buffer it draws into must be the hidden one.
void psp_present();
// Builds the picture of the VDP1 list in `vram` (the live VDP1 VRAM: called when the VDP1 starts to draw it).
void psp_vdp1_list(const std::uint8_t* vram, std::uint16_t erase_word);
// Draws a frame: the VDP2's layers as `vdp2` has them (its `sprite` is not read) with the last list built.
void psp_render_frame(const Vdp2View& vdp2);

extern void (*g_overlay)(std::uint32_t fb);  // the host's text over a finished frame (its video memory offset)
extern char g_psp_missing[96];               // what the last picture asked for and the renderer does not do; "" nothing
extern std::uint64_t g_prof_ge_wait_us;
// The chip's own time: of all pictures since the host last took it (from the list's end to its last dot), and, for one
// picture after g_ge_probe was set, of its parts: what lies under the polygons, the polygons, what lies over them.
extern volatile unsigned g_ge_us, g_ge_pictures;
extern bool g_ge_probe;
extern unsigned g_ge_part_us[3];
// Words the host puts over a 704-dot picture, in the pause menu's manner: light letters on a plate (menu_font.h).
struct MenuText {
    std::int16_t x = 0, y = 0;  // the first letter's top left, in the picture's dots
    std::int16_t step = 16;     // dots a letter (the menu's own words: 16 to 18)
    std::int16_t tall = 1;      // 2: on a picture of 448 lines
    bool lit = false;           // the chosen one
    char text[28] = {};
};
extern MenuText g_menu_text[12];
extern int g_menu_texts;
extern int g_psp_time;  // the colours of the course and its sky: 0 the game's, 1 dawn, 2 sunset, 3 night
struct PspStats {
    unsigned commands = 0, textures = 0, cells = 0, layers = 0;  // the last frame's
    unsigned plates = 0;  // times a sky was laid out
};
extern PspStats g_psp_stats;

}  // namespace spe::gfx
