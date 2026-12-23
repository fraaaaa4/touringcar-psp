// A PC test of app/pad_map.h: under each type of the game's KEY CONFIG, and in both layouts, a PSP button does the same.
//   g++ -std=c++20 -Isrc tests/psp/pad_map_test.cpp -o pad_map_test && ./pad_map_test
#include <cstdio>
#include <initializer_list>

#include "app/pad_map.h"

using P = supra::PadMap;
int main() {
    // gas, brake, gear up, gear down, view: the game's types A, B, C (read from its table in a race)
    static constexpr std::uint16_t kTypes[3][5] = {
        {0x0100, 0x0600, 0x0080, 0x0008, 0x0070}, {0x0100, 0x0600, 0x0080, 0x0008, 0x0010}, {0x0100, 0x0600, 0x2000, 0x1000, 0x0070}};
    int bad = 0;
    const auto check = [&](bool ok, const char* what, int type, bool pedals) {
        if (!ok) ++bad, std::printf("type %c, pedals %d: %s\n", 'A' + type, pedals, what);
    };
    for (int t = 0; t < 3; ++t)
        for (const bool pedals : {false, true}) {
            P p;
            p.pedals = pedals;
            const auto& k = kTypes[t];
            p.assign(k[0], k[1], k[2], k[3], k[4]);
            const auto press = [&](std::uint32_t b) { p.field(0, 0, 0, true, false); return p.field(b, 0, 0, true, false); };
            check(press(pedals ? P::kR : P::kCross) == k[0], "gas", t, pedals);
            check(press(pedals ? P::kL : P::kSquare) == k[1], "brake", t, pedals);
            check(press(pedals ? P::kCircle : P::kR) == k[2], "gear up", t, pedals);
            check(press(pedals ? P::kSquare : P::kL) == k[3], "gear down", t, pedals);
            check(press(P::kTriangle) == k[4], "view", t, pedals);
            check(press(P::kStart) == P::sStart, "pause", t, pedals);
            p.switch_lamps = false;
            check(press(pedals ? P::kCross : P::kCircle) == 0 && p.switch_lamps, "lights", t, pedals);
            p.field(0, 0, 0, true, false);
            check(p.field(0, 0, 100, true, false) == 0 && p.field(0, 0, -100, true, false) == 0, "the nub up or down shifts", t, pedals);
        }
    std::printf("%d wrong\n", bad);
    return bad != 0;
}
