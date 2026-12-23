// The light of lights.h on the PSP's vector unit, four points at a time (mv_glow_points and mv_glow_rows of game/m2e_vfpu.S). The
// numbers are light_at's and light_word's.
#pragma once

#include <cstdint>
#include <cstring>

#include "gfx/lights.h"

#if defined(__PSP__) || defined(SUPRA_VEC_C)
#define SUPRA_GLOW 1
extern "C" void mv_glow_points(const void* in, std::uint32_t* out, int fours, const float* k);
extern "C" void mv_glow_rows(const float* in, std::uint32_t* out, int fours, const float* k);
#else
#define SUPRA_GLOW 0
#endif

namespace spe::gfx::lights {

// `beyond` has one bit more here: the point gets some light. Its bits for the beams, for the tail lamps:
constexpr std::uint32_t kSomeLight = 1u << 13, kBeyondBeams = 0xffu, kBeyondTail = 0x1f00u;

struct Glow {
    alignas(16) float k[88];
    std::uint32_t dark = 0;  // the word of a point without any light
    void of(const Inverse& car) {
        const float turns[22] = {0.95f, 0.31f, kHeadX, 1.45f, 1 / 38.0f, -0.35f, 0.75f, 0.055f, kReach / 40.0f, -1 / 40.0f, 0.3f,
                                 0.14f, 2.6f, 0.42f, 0.42f, 0.3f, 0.5f, 0.25f, 1 / 26.0f, 2.9f, kTail - kNose, 1.25f};
        std::memcpy(k, turns, sizeof turns);
        k[22] = 0.35f, k[23] = 1 / 8.0f, k[24] = 0.4f, k[25] = -0.4f, k[26] = -0.3f, k[27] = 0.17f;
        const float s = 127.5f, red = (car.lit ? 0.55f : 0.0f) + 1.1f * car.brake;
        const float more[16] = {car.lit ? 1.0f : 0.0f, red, float(kSomeLight), kLeast,
                                g_hour[0] * s + 0.5f, g_hour[1] * s + 0.5f, g_hour[2] * s + 0.5f, 0,
                                s, 0.93f * s, 0.765f * s, 0, s, 0.07f * s, 0.05f * s, 0};
        std::memcpy(k + 32, more, sizeof more);
        const float move[3] = {car.t[0], car.t[1] - kGround, car.t[2] - kNose};
        for (int i = 0; i < 3; ++i) k[48 + 4 * i] = car.r[3 * i], k[49 + 4 * i] = car.r[3 * i + 1], k[50 + 4 * i] = car.r[3 * i + 2], k[51 + 4 * i] = move[i];
        const bool no_red = !car.lit && car.brake < 0.05f;
        const float rest[24] = {0, 1, 2, 3, move[0], move[1], move[2], 1 / 160.0f,
                                -0.4f, kReach, 3.6f, -3.6f,
                                -0.3f, 8.0f, no_red ? 1e9f : 0.1f - kGround, float((car.lit ? 0 : 1 << 4) | (no_red ? 1 << 12 : 0)),
                                1, 2, 4, 8, 256, 512, 1024, 2048};
        std::memcpy(k + 64, rest, sizeof rest);
        dark = std::uint32_t(more[4]) | std::uint32_t(more[5]) << 8 | std::uint32_t(more[6]) << 16;
    }
};

#if SUPRA_GLOW
// Whether the vector unit gives what the C++ gives; found out once.
inline bool glow_trial() {
    Inverse car;
    const float r[9] = {0.8f, 0, 0.6f, 0, 1, 0, -0.6f, 0, 0.8f};
    std::memcpy(car.r, r, sizeof r);
    car.t[0] = 1, car.t[1] = 0.2f, car.t[2] = 3, car.brake = 0.7f, car.lit = true;
    alignas(16) static Glow g;
    g.of(car);
    struct { alignas(16) std::int32_t p[32][4]; } in;
    alignas(16) std::uint32_t out[64], row[8];
    std::uint32_t s = 99;
    const auto rnd = [&s](int n) { return s = s * 1103515245u + 12345u, int((s >> 12) % unsigned(n)); };
    for (auto& p : in.p) p[0] = rnd(30 << 16) - (15 << 16), p[1] = rnd(1 << 16) - (50000), p[2] = rnd(60 << 16) - (12 << 16), p[3] = 0;
    mv_glow_points(in.p, out, 8, g.k);
    const auto near = [](std::uint32_t a, std::uint32_t b) {
        for (int i = 0; i < 24; i += 8)
            if (const int d = int(a >> i & 255u) - int(b >> i & 255u); d > 3 || d < -3) return false;
        return true;
    };
    const auto wanted = [&car](float x, float y, float z) {
        Rgb sum;
        float o[3];
        car.apply(x, y, z, o), light_at(o[0], o[1], o[2], car.brake, car.lit, sum);
        return light_word(sum);
    };
    for (int i = 0; i < 32; ++i) {
        const float u = 1 / 65536.0f, x = float(in.p[i][0]) * u, y = float(in.p[i][1]) * u, z = float(in.p[i][2]) * u;
        const std::uint32_t* const o = out + i / 4 * 8 + i % 4;
        if (!near(o[0], wanted(x, y, z)) || ((o[4] & ~kSomeLight) != car.beyond(x, y, z))) return false;
    }
    // A row on the road, 30 to 9 metres away.
    alignas(16) float in2[16];
    const auto put = [&](int k, float iz) {
        const float x = -0.1f, y = -0.05f;
        for (int e = 0; e < 3; ++e) in2[8 * k + e] = car.r[3 * e] * x + car.r[3 * e + 1] * y + car.r[3 * e + 2], in2[8 * k + 4 + e] = car.r[3 * e] * 0.02f;
        for (int e = 0; e < 3; ++e) in2[8 * k + e] += in2[8 * k + 4 + e] * 4 * float(k);
        in2[8 * k + 3] = iz, in2[8 * k + 7] = 0.01f;
    };
    put(0, 1 / 30.0f), put(1, 1 / 30.0f + 0.04f);
    mv_glow_rows(in2, row, 2, g.k);
    for (int i = 0; i < 8; ++i) {
        const float z = 1 / (1 / 30.0f + 0.01f * float(i));
        if (!near(row[i], wanted((-0.1f + 0.02f * float(i)) * z, -0.05f * z, z))) return false;
    }
    return true;
}
inline void mv_glow(const void* points, std::uint32_t* out, int fours, const Glow& g) { mv_glow_points(points, out, fours, g.k); }
inline int g_glow = 0;  // 1: the vector unit does it; -1: it does not
inline bool glow_vec() {
    if (g_glow == 0) g_glow = glow_trial() ? 1 : -1;
    return g_glow > 0;
}
#endif

}  // namespace spe::gfx::lights
