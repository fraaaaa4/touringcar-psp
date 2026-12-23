// The race's polygons on their way from the game's 3D engine (game/m2e_fast.cpp) to the PSP's renderer, without a detour
// through the VDP1's memory: a polygon that is drawn whole is kept here under the number its command would have, and the
// order the engine's depth buckets give as a chain of numbers. What the engine still makes commands of (polygons cut at the
// screen's edge or behind the near plane) lies here in the same place, as the command's own bytes (kCommand).
#pragma once

#include <cstdint>

#include "gfx/fade_tag.h"
#include "gfx/lights.h"

namespace spe::gfx::direct {

struct Poly {
    std::int16_t q[8];    // corners A B C D as the command's: x and y of each, before the list's local coordinates
    std::uint32_t tex;    // the command's words 4 and 5: the texture's place, its size above
    std::uint16_t colr, pmod;
    std::uint32_t fade;   // as fade_tag.h; 0: none
    std::uint16_t pass;   // the list it was made for
    std::uint8_t flip;    // bits 4 and 5 of the command word
    std::uint8_t kind;    // kTextured, kLight: what the lamps do to it is in g_light; kCommand: the first 28 bytes are a command's
};
static_assert(sizeof(Poly) == 32);
constexpr std::uint8_t kTextured = 1, kLight = 2, kCommand = 4;

struct Chain {
    std::uint32_t start = ~0u, after = 0;  // the VRAM address that leads into it; where the list goes on
    std::uint32_t n = 0;
    std::uint16_t pass = 0;
    int set = 0;
    std::uint16_t number[2048];
};

inline bool g_on = false;  // a renderer that knows of this draws the lists
// A list can be in the making when the one before is drawn, and the engine does not always change to the other half of the
// VDP1's memory for it. So each list has a set of its own.
constexpr int kSets = 4;
constexpr std::uint32_t kSet = 0x604;  // (numbers of one half of the engine's lists: from 5 on, from 0x602 on)
alignas(64) inline Poly g_poly[kSets][kSet];
inline lights::Plane g_light[kSets][kSet];
inline int g_set = 0;  // the one being filled
inline Chain g_chain[4];
inline int g_chain_at = 0;
inline std::uint16_t g_pass = 1;
inline std::uint32_t place(std::uint32_t number) { return number >= 0x602u ? number - 0x602u : number; }

inline void next_pass() {  // a new list begins
    g_set = g_set + 1 & (kSets - 1);
    if (++g_pass) return;
    g_pass = 1;
    for (auto& set : g_poly) for (Poly& p : set) p.pass = 0;
    for (Chain& c : g_chain) c.start = ~0u;
}
inline void forget() {  // nothing that was chained is in the list any more
    for (Chain& c : g_chain) c.start = ~0u;
}
inline const Chain* chain_at(std::uint32_t address) {
    for (const Chain& c : g_chain)
        if (c.start == address) return &c;
    return nullptr;
}

}  // namespace spe::gfx::direct
