// The pause menu's added words (game/pause_more.h says how the item and its page work): where they stand on the menu's panel
// and what the rows say. No PSP headers: the PC test draws the same.
#pragma once
#include <cstdio>
#include <cstring>

#include "game/pause_more.h"
#include "gfx/renderer_psp.h"
#include "sat/machine.h"

namespace supra {

struct PauseRow {
    const char* name;
    const char* value;
};

// The words over this field's picture: none unless the race is paused and the panel stands still.
inline void pause_words(spe::sat::Machine& m, const PauseRow* rows, int n) {
    using namespace spe;
    auto& mem = m.mem;
    int& count = gfx::g_menu_texts;
    count = 0;
    const bool paused = mem.r32(0x06006200) == 1 && mem.r32(0x06006204) == 5 && mem.r8(0x06006208) == 1;
    if (!paused) game::more::g_open = false;
    if (!paused || mem.r32(0x06046080) != 0 || mem.r8(0x06046090) != 1) return;
    constexpr int kMiddle = 352, kLeft = 224, kRight = 480;  // of the panel, in dots
    constexpr int kWide = 17, kSmall = 12;  // dots a letter: the item and BACK as the menu's own, the page's rows
    const auto put = [&](int x, int y, int step, bool lit, const char* text) {
        gfx::MenuText& t = gfx::g_menu_text[count++];
        t.x = std::int16_t(x), t.y = std::int16_t(y), t.step = std::int16_t(step), t.tall = 1, t.lit = lit;
        std::snprintf(t.text, sizeof t.text, "%s", text);
    };
    const auto width = [](const char* t, int step) { return int(std::strlen(t)) * step; };
    if (!game::more::g_open) {
        put(kMiddle - width("OPTIONS", kWide) / 2, 169, kWide, mem.r8(0x06046084) == game::more::kItem, "OPTIONS");
        return;
    }
    for (int i = 0; i < n; ++i) {
        const bool lit = i == game::more::g_row;
        put(kLeft, 108 + i * 12, kSmall, lit, rows[i].name);
        put(kRight - width(rows[i].value, kSmall), 108 + i * 12, kSmall, lit, rows[i].value);
    }
    put(kMiddle - width("BACK", kWide) / 2, 108 + n * 12 + 4, kWide, game::more::g_row == n, "BACK");
}

// The words of the front end's KEY CONFIG page (0x06065DF0): what each PSP button does in the chosen type.
inline void key_words(bool pedals) {
    using namespace spe;
    if (game::more::g_press_page > 0) {  // the option list before it (0x06065B88)
        --game::more::g_press_page;
        gfx::g_menu_texts = game::more::g_presses;
        for (int i = 0; i < game::more::g_presses; ++i) {
            gfx::MenuText& t = gfx::g_menu_text[i];
            t.x = 376, t.y = std::int16_t(game::more::g_press[i].row * 8 + 4), t.step = 12, t.tall = 2;
            t.lit = game::more::g_press[i].lit;
            std::snprintf(t.text, sizeof t.text, "PRESS X");
        }
        return;
    }
    if (game::more::g_key_page <= 0) return;
    --game::more::g_key_page;
    static constexpr const char* kRows[6][3] = {{"ACCEL", "X", "R"},          {"BRAKE", "SQUARE", "L"},
                                                {"SHIFT UP", "R", "CIRCLE"},  {"SHIFT DOWN", "L", "SQUARE"},
                                                {"VIEW", "TRIANGLE", "TRIANGLE"}, {"LIGHTS", "CIRCLE", "X"}};
    int& count = gfx::g_menu_texts;
    count = 0;
    for (int i = 0; i < 6; ++i)
        for (int k = 0; k < 2; ++k) {
            const char* const text = kRows[i][k ? (pedals ? 2 : 1) : 0];
            gfx::MenuText& t = gfx::g_menu_text[count++];
            t.step = 12, t.tall = 2, t.lit = false;
            t.x = std::int16_t(k ? 488 - int(std::strlen(text)) * 12 : 216), t.y = std::int16_t(140 + i * 32);
            std::snprintf(t.text, sizeof t.text, "%s", text);
        }
}

}  // namespace supra
