// The helpers of port.h that are not inline. The registration of every function is registry.cpp.
#include <cstdio>
#include <cstring>

#include "game/port.h"
#include "sat/machine.h"

namespace spe::game {

namespace {
bool g_steady = false;
constexpr std::uint32_t kKnown = 512;
struct Known {
    std::uint32_t address = 0;
    sat::Thunk fn = nullptr;
} g_known[kKnown];
}  // namespace

std::uint32_t call(std::uint32_t address, std::uint32_t r4, std::uint32_t r5, std::uint32_t r6, std::uint32_t r7) {
    if (g_steady) {  // (what the race calls again and again, found once)
        static_assert((kKnown & (kKnown - 1)) == 0);
        Known& k = g_known[(address >> 2 ^ address >> 11) & (kKnown - 1)];
        if (__builtin_expect(k.address != address, 0)) {
            sat::Machine& m = sat::machine();
            std::uint32_t key = address;
            const sat::CodeEntry* const e = m.routine(key);
            if (!e || !e->fn || m.trace_calls) return m.call(address, r4, r5, r6, r7);
            k = {address, e->fn};
        }
        sat::note_call(address);
        return k.fn(r4, r5, r6, r7);
    }
    return sat::machine().call(address, r4, r5, r6, r7);
}

void steady(bool on) {
    if (on == g_steady) return;
    g_steady = on;
    for (Known& k : g_known) k = {};
}

void unported(std::uint32_t address) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "reached unported function f_%08x (field %llu)", address,
                  static_cast<unsigned long long>(sat::machine().field));
    sat::fatal(buf);
}


#if SPE_GAME_FAST_WH
std::uint32_t low32(std::uint32_t a) {
    if (__builtin_expect((a & 0xDFF00003u) != 0x00200000u, 0)) return slow_load(a, 4);
    std::uint32_t v;
    std::memcpy(&v, __builtin_assume_aligned(sat::g_wl_base + (a & 0xFFFFFu), 4), 4);
    return __builtin_bswap32(v);
}
std::uint32_t low16(std::uint32_t a) {
    if (__builtin_expect((a & 0xDFF00001u) != 0x00200000u, 0)) return slow_load(a, 2);
    std::uint16_t v;
    std::memcpy(&v, __builtin_assume_aligned(sat::g_wl_base + (a & 0xFFFFFu), 2), 2);
    return __builtin_bswap16(v);
}
std::uint32_t slow_load(std::uint32_t a, int size) {
    // Work RAM low: the course's and the models' tables, most of what comes here.
    if ((a & (0xDFF00000u | std::uint32_t(size - 1))) == 0x00200000u) {
        const std::uint8_t* const p = sat::g_wl_base + (a & 0xFFFFFu);
        if (size == 4) {
            std::uint32_t v;
            std::memcpy(&v, __builtin_assume_aligned(p, 4), 4);
            return __builtin_bswap32(v);
        }
        if (size == 2) {
            std::uint16_t v;
            std::memcpy(&v, __builtin_assume_aligned(p, 2), 2);
            return __builtin_bswap16(v);
        }
        return p[0];
    }
    return size == 1 ? mem().r8(a) : size == 2 ? mem().r16(a) : mem().r32(a);
}
void slow_store(std::uint32_t a, std::uint32_t v, int size) {
    if (size == 1) mem().w8(a, std::uint8_t(v));
    else if (size == 2) mem().w16(a, std::uint16_t(v));
    else mem().w32(a, v);
}
#endif

}  // namespace spe::game
