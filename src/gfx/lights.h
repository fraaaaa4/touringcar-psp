// The cars' lights, for the hours when they are wanted (a PSP's TIME OF DAY; not in the original game).
//
// How it works, from the game's side to the picture:
//   - 0x06037570 draws a car: its matrix (the camera from the car) is kept here for each car of the picture (add_car).
//   - m2e_fast.cpp makes the VDP1 commands. A command only knows places on the screen, so beside each one goes the plane its
//     polygon lies in, as 1/z over the screen (plane_put): z and with it the point in the world come back for any dot of it,
//     also where the engine cut the polygon at the screen's edge.
//   - renderer_psp.cpp builds its corners from the commands. A polygon near a lamp's reach is cut into a finer grid; each
//     corner's place in the car's own space gives the light that falls there (light_at), and the corner's colour is the hour's
//     own light plus that. The texture is then drawn with its daylight palette times those colours: what the beam meets shows
//     in its real colours, everything else as dark as the hour is, with no seam between the two.
//   - The lamps themselves are glows added to the picture right after the last polygon of their car (lamp_after), so whatever
//     stands nearer covers them.
// The GE computes all this with 8 bits a channel and dithers it into the 16-bit picture, so the beam ends without steps.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "gfx/fade_tag.h"

namespace spe::gfx::lights {

constexpr int kCars = 16;
struct Car {
    float m[12];     // the camera's place of a point of the car: rows x, y, z; columns x, y, z, move (metres)
    float brake = 0; // 0..1
    bool own = false;    // the player's
    bool lit = true;     // its lamps are lit (its brake lamps work either way)
    bool seen = true;    // its body is in the picture (not from inside it)
    bool mirror = false; // in the driver's mirror: another camera, so only its glows
    float focal[2] = {144, 120}, side = 1;  // of the camera that sees it (as g_focal, g_side)
};
inline bool g_on = false;              // the host's: it is dark, the cars' lamps count
inline bool g_own_lit = true;          // the player's are lit (a button); each rival's by chance, race by race
inline std::uint32_t g_chance = 1;     // the race's draw
inline Car g_car[kCars];
inline int g_cars = 0;                 // of the picture being made
inline float g_focal[2] = {144, 120};  // the projection's, dots of the 352 x 224 picture
inline float g_side = 1;               // -1: a mirrored course

// What the light does to a command's polygon. A small one: the light at its corners is enough (`corner`, in the command's
// order, as light_word has it). A larger one: its plane, 1/z = a x + b y + c, x and y the command's own places (from the
// screen's middle), so that the light can be found at any dot of it.
struct Plane {
    std::uint32_t hash = 0;
    std::uint32_t kind = 0;  // 0 none, kCorners a small one, kPlane
    union {
        struct { float a, b, c; };
        std::uint32_t corner[4];
    };
};
constexpr std::uint32_t kCorners = 1, kPlane = 2;
constexpr int kSmallX = 26, kSmallY = 18;  // dots: larger ones have their plane
inline Plane g_plane[kFadeCommands];
inline std::uint8_t g_lamp_before[kFadeCommands] = {};  // the car whose first command this is, + 1
inline std::uint8_t g_lamp_after[kFadeCommands] = {};  // the car whose last command this is, + 1

inline void plane_put(std::uint32_t command, const std::uint8_t* cmd, float a, float b, float c) {
    if (command >= kFadeCommands) return;
    Plane& p = g_plane[command];
    p.hash = fade_hash(cmd), p.kind = c != 0 ? kPlane : 0, p.a = a, p.b = b, p.c = c;
}
inline void corners_put(std::uint32_t command, const std::uint8_t* cmd, std::uint32_t c0, std::uint32_t c1, std::uint32_t c2, std::uint32_t c3) {
    if (command >= kFadeCommands) return;
    Plane& p = g_plane[command];
    p.hash = fade_hash(cmd), p.kind = kCorners, p.corner[0] = c0, p.corner[1] = c1, p.corner[2] = c2, p.corner[3] = c3;
}
// Whether the rival in the car's slot `k` drives this race with its lamps lit: about two in three do.
inline bool rival_lit(std::uint32_t k) {
    std::uint32_t h = (g_chance ^ (k + 1) * 0x9e3779b9u) * 2654435761u;
    h ^= h >> 15, h *= 2246822519u, h ^= h >> 13;
    return h % 100u < 64u;
}
inline const Plane* plane_get(std::uint32_t command, const std::uint8_t* cmd) {
    if (command >= kFadeCommands) return nullptr;
    const Plane& p = g_plane[command];
    return p.kind != 0 && p.hash == fade_hash(cmd) ? &p : nullptr;
}

// ---- The lamps, in the car's space: x to the side, y up, z ahead; metres; the ground is at kGround. All four cars and the
// pace car are 1.8 wide and 4.6 long, so one set of places serves them.
constexpr float kNose = 2.25f, kTail = -2.28f, kGround = -0.36f;
constexpr float kHeadX = 0.66f, kHeadY = 0.22f, kTailX = 0.43f, kTailY = 0.41f;

constexpr float kReach = 80.0f;  // of the beams, ahead of the nose

struct Rgb { float r = 0, g = 0, b = 0; };
// The light with the hour's own as a corner's colour, 0xBBGGRR, half its strength a channel (the GE doubles it).
inline float g_hour[3] = {0.3f, 0.35f, 0.5f};
inline std::uint32_t light_word(const Rgb& o) {
    const auto ch = [](float v) { return std::uint32_t(std::min(v, 1.99f) * 127.5f + 0.5f); };
    const float k = 1.0f - 0.17f * std::min(o.r, 2.9f);  // (strong light gains less: a white wall keeps its marks)
    return ch(g_hour[0] + o.r * k) | ch(g_hour[1] + o.g * k) << 8 | ch(g_hour[2] + o.b * k) << 16;
}
constexpr float kLeast = 0.012f;  // light that shows

// What the lamps of a car throw on a point of its space.
// (`lit`: its lamps are; else only what its brakes light.)
inline void light_at(float x, float y, float z, float brake, bool lit, Rgb& o) {
    const float high = y - kGround;
    if (const float d = z - kNose; lit && d > -0.4f && d < kReach) {
        // Two dipped beams: each widens with the way, soft at its sides, strongest some metres ahead, cut off above.
        const float w = 1.0f / (0.95f + 0.31f * d);
        float beam = 0;
        for (const float lamp : {-kHeadX, kHeadX}) {
            const float u = (x - lamp) * w, e = 1.0f - u * u;
            if (e > 0) beam += e * e;
        }
        if (beam > 0) {
            const float way = d * (1.0f / 38.0f), end = std::min(1.0f, (kReach - d) * (1.0f / 40.0f));
            const float rise = d < 5.0f ? 0.3f + std::max(0.0f, d) * 0.14f : 1.0f;
            const float up = std::max(0.0f, high - 0.35f) / (0.75f + 0.055f * d);
            beam *= 1.45f * rise * end / ((1.0f + way * way) * (1.0f + up * up));
            o.r += beam, o.g += beam * 0.93f, o.b += beam * 0.76f;
        }
        // And what spills to the sides, near the car.
        if (d < 26.0f) {
            const float u = x / (2.6f + 0.42f * d), e = 1.0f - u * u, f = 1.0f - d * (1.0f / 26.0f);
            if (e > 0) {
                const float spill = 0.42f * e * e * f * std::min(1.0f, 0.5f + d * 0.25f) / (1.0f + std::max(0.0f, high - 0.3f));
                o.r += spill, o.g += spill * 0.93f, o.b += spill * 0.78f;
            }
        }
    }
    if (const float d = kTail - z; d > -0.3f && d < 8.0f && high < 0.4f) {  // the tail lamps' red on the road
        const float u = x / (1.25f + 0.35f * d), e = 1.0f - u * u, f = 1.0f - d * (1.0f / 8.0f);
        if (e > 0) {
            const float red = e * f * f * (0.4f - std::max(0.0f, high)) * ((lit ? 0.55f : 0.0f) + 1.1f * brake);
            o.r += red, o.g += red * 0.07f, o.b += red * 0.05f;
        }
    }
}

// The car's space from the camera's.
struct Inverse {
    float r[9], t[3];
    float brake;
    bool lit;
    void of(const Car& c) {
        const float* const m = c.m;
        const float s = 1.0f / std::max(1e-6f, m[0] * m[0] + m[4] * m[4] + m[8] * m[8]);  // (a turn, and any one scale)
        for (int i = 0; i < 3; ++i) {
            for (int k = 0; k < 3; ++k) r[3 * i + k] = m[4 * k + i] * s;
            t[i] = -(r[3 * i] * m[3] + r[3 * i + 1] * m[7] + r[3 * i + 2] * m[11]);
        }
        brake = c.brake, lit = c.lit;
    }
    void apply(float x, float y, float z, float (&o)[3]) const {
        for (int i = 0; i < 3; ++i) o[i] = r[3 * i] * x + r[3 * i + 1] * y + r[3 * i + 2] * z + t[i];
    }
    // Where a point lies about this car's light, a bit for each side it is beyond: a polygon with one bit common to all its
    // corners, in the beams' half (the low bits) and in the tail lamps' (the high ones), gets nothing.
    std::uint32_t beyond(float x, float y, float z) const {
        float o[3];
        apply(x, y, z, o);
        const float d = o[2] - kNose, wide = 2.6f + 0.42f * d, e = kTail - o[2];
        std::uint32_t c = 0;
        if (!lit) c |= 1u << 4;
        if (d < -0.4f) c |= 1u;
        if (d > kReach) c |= 2u;
        if (o[0] > wide) c |= 4u;
        if (o[0] < -wide) c |= 8u;
        if (e < -0.3f) c |= 1u << 8;
        if (e > 8.0f) c |= 2u << 8;
        if (o[0] > 3.6f) c |= 4u << 8;
        if (o[0] < -3.6f) c |= 8u << 8;
        if (o[1] > 0.1f || (!lit && brake < 0.05f)) c |= 1u << 12;
        return c;
    }
};

}  // namespace spe::gfx::lights
