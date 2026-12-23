// The PSP's distance fade: for a VDP1 command the game makes, the opacities of its four corners, kept beside the command
// list by the command's place in VDP1 VRAM. A hash of the command's own words tells a tag from what an earlier list left
// in that place (Touring Car chains its commands by their link words, so the command itself has no room for a tag).
#pragma once

#include <cstdint>
#include <cstring>

namespace spe::gfx {

inline constexpr std::uint32_t kFadeValid = 1u << 20;  // over the four 5-bit opacities (corners A B C D, 31 opaque)
inline constexpr std::uint32_t kFadeCommands = 4096;   // (M2E's lists: 2 x 0x5FC commands from 0x14 / 4 on)
struct FadeTag {
    std::uint32_t hash = 0, fade = 0;
};
inline FadeTag g_fade_tags[kFadeCommands] = {};

// Of the command's bytes 4..0x1b: mode, colour, texture, size and corners.
inline std::uint32_t fade_hash(const std::uint8_t* cmd) {
    std::uint32_t h = 2166136261u;
    for (int i = 4; i < 0x1c; i += 4) {
        std::uint32_t w;
        std::memcpy(&w, __builtin_assume_aligned(cmd + i, 4), 4);
        h = (h ^ w) * 16777619u;
    }
    return h;
}
// `command`: its number, its VRAM offset / 0x20. `fade`: the opacities | kFadeValid.
inline void fade_put(std::uint32_t command, const std::uint8_t* cmd, std::uint32_t fade) {
    if (command < kFadeCommands) g_fade_tags[command] = {fade_hash(cmd), fade};
}
inline void fade_clear(std::uint32_t command) {
    if (command < kFadeCommands) g_fade_tags[command].fade = 0;
}
inline std::uint32_t fade_get(std::uint32_t command, const std::uint8_t* cmd) {
    if (command >= kFadeCommands) return 0;
    const FadeTag& t = g_fade_tags[command];
    return t.fade && t.hash == fade_hash(cmd) ? t.fade : 0;
}

}  // namespace spe::gfx
