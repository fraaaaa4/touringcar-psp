// What a PSP adds to the race's pause menu (0x0602EE20, 0x0602EEB8): a fifth item, OPTIONS, and the page it opens over the
// same panel. The game's four items stay its own. The host gives the page's rows and draws the added words; without rows
// the menu is the game's, untouched. Host side only: nothing of it is in game RAM.
#pragma once

namespace spe::game::more {

inline bool g_one_player = false;                 // one pad, one small screen: no VS RACE in the front end's menu, and its
                                                  // KEY CONFIG has one player and two types (0x06004E43: 0 A, 1 B), whose
                                                  // buttons the host writes on the page
// The option list's lines that open a page say "(Press A or C button)": the host writes its own button there instead.
struct PressLine {
    int row;   // the line's cell row on the 88 x 56 page
    bool lit;  // the chosen one
};
inline PressLine g_press[2];
inline int g_presses = 0, g_press_page = 0;       // how many; fields the host still shows them for
inline int g_key_page = 0;                        // fields the host still shows them for (the page's passes set it)
inline int g_rows = 0;                            // the page's rows (the host's), a BACK after them; 0: no fifth item
inline void (*g_change)(int row, int way) = nullptr;  // a row's value moved on (1) or back (-1)
inline bool g_open = false;                       // the page shows
inline int g_row = 0;                             // its cursor: 0 .. g_rows (BACK)
constexpr int kItem = 4;                          // the fifth item's place in the menu's cursor (0x06046084)

// A pass of the open page: `pressed` the pad's new presses.
inline void page(unsigned pressed) {
    if (pressed & 0x1000) g_row = g_row > 0 ? g_row - 1 : g_rows;
    else if (pressed & 0x2000) g_row = g_row < g_rows ? g_row + 1 : 0;
    else if (pressed & 0x0100 || (g_row == g_rows && pressed & 0x0c00)) g_open = false;
    else if (g_row < g_rows && g_change && pressed & 0xcc00) g_change(g_row, pressed & 0x4000 ? -1 : 1);
}

}  // namespace spe::game::more
