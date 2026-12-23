// The PSP's data cache holds lines of 64 bytes, and a line that is not in it costs some hundred cycles.
//   line_new(p): the line at `p` (a multiple of 64) is about to be written whole, so what memory has of it need not be read
//   first. Until then the line holds anything.
//   line_soon(p): the line that holds `p` is wanted soon.
// On other machines they do nothing (in the cost simulator's program line_new fills the line with rubbish, as a check).
#pragma once

#include <cstdint>
#include <cstring>

namespace spe::core {

#if defined(__PSP__)
inline void line_new(void* p) { __asm__ volatile("cache 0x18, 0(%0)" : : "r"(p) : "memory"); }
inline void line_soon(const void* p) { __asm__ volatile("cache 0x1e, 0(%0)" : : "r"(p)); }
#elif defined(SUPRA_LINE_NEW)
extern "C" void line_new(void* p);
inline void line_soon(const void*) {}
#else
inline void line_new(void*) {}
inline void line_soon(const void*) {}
#endif

// Zeroes from `p` (a multiple of 64) on, whole lines: at least `bytes`.
inline void lines_zero(void* p, unsigned bytes) {
    unsigned* w = static_cast<unsigned*>(p);
    for (unsigned* const end = w + (bytes + 63) / 64 * 16; w != end; w += 16) {
        line_new(w);
        for (int i = 0; i < 16; i += 4) w[i] = 0, w[i + 1] = 0, w[i + 2] = 0, w[i + 3] = 0;
    }
}

// memcpy of a good many bytes to where nothing is in the cache.
inline void lines_copy(void* to, const void* from, unsigned bytes) {
    char* d = static_cast<char*>(to);
    const char* s = static_cast<const char*>(from);
    unsigned head = unsigned(-reinterpret_cast<std::intptr_t>(d) & 63);
    if (((reinterpret_cast<std::uintptr_t>(d) | reinterpret_cast<std::uintptr_t>(s) | bytes) & 3) || bytes < 128) {
        std::memcpy(to, from, bytes);
        return;
    }
    std::memcpy(d, s, head), d += head, s += head, bytes -= head;
    for (; bytes >= 64; bytes -= 64, d += 64, s += 64) {
        if (bytes >= 128) line_soon(s + 64);
        std::uint32_t *const w = reinterpret_cast<std::uint32_t*>(d);
        const std::uint32_t* const r = reinterpret_cast<const std::uint32_t*>(s);
        line_new(w);
        for (int i = 0; i < 16; i += 4) {
            const std::uint32_t a = r[i], b = r[i + 1], c = r[i + 2], e = r[i + 3];
            w[i] = a, w[i + 1] = b, w[i + 2] = c, w[i + 3] = e;
        }
    }
    std::memcpy(d, s, bytes);
}

}  // namespace spe::core
