// The SH-2's on-chip divide unit in 64/32 mode (DVSR, DVDNTH:DVDNTL) as the game uses it: the quotient towards zero,
// saturated on overflow or divide by zero. Without the C library's 64-bit division, which costs a PSP several times this.
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>

namespace spe::game {

// hi:lo / d for hi < d (Knuth's division with 16-bit digits).
inline std::uint32_t udiv_64_32(std::uint32_t hi, std::uint32_t lo, std::uint32_t d) {
    if (hi == 0) return lo / d;
    const int s = std::countl_zero(d);
    if (s) d <<= s, hi = hi << s | lo >> (32 - s), lo <<= s;
    const std::uint32_t d1 = d >> 16, d0 = d & 0xffffu;
    std::uint32_t q1 = hi / d1, r = hi - q1 * d1;
    while (q1 >= 0x10000u || q1 * d0 > (r << 16 | lo >> 16)) {
        --q1, r += d1;
        if (r >= 0x10000u) break;
    }
    const std::uint32_t mid = (hi << 16 | lo >> 16) - q1 * d;
    std::uint32_t q0 = mid / d1;
    r = mid - q0 * d1;
    while (q0 >= 0x10000u || q0 * d0 > (r << 16 | (lo & 0xffffu))) {
        --q0, r += d1;
        if (r >= 0x10000u) break;
    }
    return q1 << 16 | q0;
}
inline std::uint32_t sh2_div64(std::int64_t n, std::int32_t d) {
    if (d == 0) return n < 0 ? 0x80000000u : 0x7fffffffu;
    const bool minus = (n < 0) != (d < 0);
    const std::uint64_t u = n < 0 ? 0 - std::uint64_t(n) : std::uint64_t(n);
    const std::uint32_t v = d < 0 ? 0u - std::uint32_t(d) : std::uint32_t(d), hi = std::uint32_t(u >> 32);
    if (hi >= v) return minus ? 0x80000000u : 0x7fffffffu;
    const std::uint32_t q = udiv_64_32(hi, std::uint32_t(u), v);
    if (minus) return q > 0x80000000u ? 0x80000000u : 0u - q;
    return q > 0x7fffffffu ? 0x7fffffffu : q;
}

// The square root of hi:lo rounded down, as Newton's method from above finds it (0x060D62E0): begun next to the answer.
inline std::uint32_t root64(std::uint32_t hi, std::uint32_t lo) {
    const float f = std::sqrt(float(hi) * 4294967296.0f + float(lo));
    std::uint32_t x = std::uint32_t(f), prev;
    x += (x >> 21) + 2u;  // (never below it)
    do {
        const std::uint32_t q = udiv_64_32(hi, lo, x);  // (hi < x: the root is above hi when hi < 2^32)
        prev = x, x = (x + q) >> 1;
    } while (prev > x);
    return prev;
}

}  // namespace spe::game
