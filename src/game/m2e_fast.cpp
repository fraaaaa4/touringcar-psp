#include "core/lines.h"
#include "gfx/lights_vec.h"
#include "game/m2e_fast.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "game/functions.h"
#include "game/port.h"
#include "gfx/direct_list.h"
#include "gfx/fade_tag.h"
#include "gfx/lights.h"
#include "sat/machine.h"

#if defined(__PSP__) || defined(SUPRA_VEC_C)
#define SUPRA_VEC 1
extern "C" void mv_points(const void* in, std::int32_t* out, int fours, const float* k);
#else
#define SUPRA_VEC 0
#endif

namespace spe::game::m2e {

#if SPE_M2E_FAST
namespace {
constexpr uint kVerts = 0x060dd000, kQuad = 0x060d9244;

inline std::uint32_t be32(const std::uint8_t* p) {
    std::uint32_t v;
    std::memcpy(&v, __builtin_assume_aligned(p, 4), 4);
    return __builtin_bswap32(v);
}
inline int be16s(const std::uint8_t* p) {
    std::uint16_t v;
    std::memcpy(&v, __builtin_assume_aligned(p, 2), 2);
    return std::int16_t(__builtin_bswap16(v));
}
inline void put32(std::uint8_t* p, std::uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(__builtin_assume_aligned(p, 4), &v, 4);
}
inline void put16(std::uint8_t* p, std::uint32_t v) {
    const std::uint16_t w = __builtin_bswap16(std::uint16_t(v));
    std::memcpy(__builtin_assume_aligned(p, 2), &w, 2);
}
inline const std::uint8_t* host(std::uint32_t a) {
    if ((a & 0xDFF00003u) == 0x06000000u) return sat::g_wh_base + (a & 0xFFFFFu);
    if ((a & 0xDFF00003u) == 0x00200000u) return sat::g_wl_base + (a & 0xFFFFFu);
    return nullptr;
}
inline std::uint8_t* wh(std::uint32_t a) { return sat::g_wh_base + (a & 0xFFFFFu); }

struct Vert {
    std::int32_t x, y, z;
    std::int16_t sx, sy;  // -0x8000: no projection
};
alignas(16) Vert g_v[260];  // (kept from model to model: a corner behind the near plane has the place it had, as in the game's array)

// 2^32 / z of the divide unit for z > 0.
inline std::int32_t inverse(std::int32_t z) {
    if (z <= 1) return z == 1 ? 0x7fffffff : z == 0 ? 0x7fffffff : std::int32_t((std::int64_t(1) << 32) / z);
    const std::uint32_t d = std::uint32_t(z), q = 0xffffffffu / d, r = 0xffffffffu - q * d;
    const std::uint32_t v = q + (r + 1u == d ? 1u : 0u);
    return v > 0x7fffffffu ? 0x7fffffff : std::int32_t(v);
}

struct Lens {
    std::int32_t near_z, sx, sy;
};

void transform(const std::uint8_t* v, int n, const std::uint8_t* m, const Lens& l) {
    std::int32_t k[12];
    for (int i = 0; i < 12; ++i) k[i] = std::int32_t(be32(m + 4 * i));
    Vert* o = g_v;
    for (; n > 0; --n, v += 6, ++o) {
        const std::int32_t x = be16s(v) << 8, y = be16s(v + 2) << 8, z = be16s(v + 4) << 8;
        const auto row = [&](int b) {
            const std::int64_t s = std::int64_t(k[b]) * x + std::int64_t(k[b + 2]) * y + std::int64_t(k[b + 3]) * z;
            return std::int32_t(std::uint32_t(std::uint64_t(s) >> 16) + std::uint32_t(k[b + 1]));
        };
        o->z = row(0), o->y = row(4), o->x = row(8);
        if (o->z < l.near_z) continue;
        const std::int32_t q = inverse(o->z);
        const std::int32_t kx = l.sx == 0x10000 ? q : std::int32_t(std::uint64_t(std::int64_t(q) * l.sx) >> 16);
        const std::int32_t ky = l.sy == 0x10000 ? q : std::int32_t(std::uint64_t(std::int64_t(q) * l.sy) >> 16);
        const std::int32_t hx = std::int32_t(std::int64_t(o->x) * kx >> 32), hy = std::int32_t(std::int64_t(o->y) * ky >> 32);
        o->sx = std::int16_t(hx >= 0x8000 || hx <= -0x8000 ? -0x8000 : hx);
        o->sy = std::int16_t(hy >= 0x8000 || hy <= -0x8000 ? -0x8000 : -hy);
    }
}

#if SUPRA_VEC
// The same in floating point, four at a time. A place on the screen may be a dot off where the integers round the other
// way; beyond the screen's 16 bits it stays at the end of them (0x7fff, -0x8000). A corner behind the near plane gets a
// place too: nothing reads it.
void transform_vec(const std::uint8_t* v, int n, const std::uint8_t* m, const Lens& l) {
    alignas(16) float k[24];
    constexpr float one = 1.0f / 65536.0f;
    const auto at = [&](int i) { return float(std::int32_t(be32(m + 4 * i))) * one; };
    for (int row = 0; row < 3; ++row) {
        const int b = (2 - row) * 4;  // (the record's rows are z, y, x, each with its move second)
        k[4 * row] = at(b), k[4 * row + 1] = at(b + 2), k[4 * row + 2] = at(b + 3), k[4 * row + 3] = 0, k[12 + row] = at(b + 1);
    }
    k[15] = 0, k[16] = float(l.sx) * one, k[17] = float(l.sy) * -one, k[18] = k[19] = 0;
    k[20] = k[21] = k[22] = k[23] = 1.0f - 1.0f / 32768.0f;
    mv_points(v, &g_v[0].x, (n + 3) >> 2, k);
}
bool vec_trial() {
    alignas(16) static std::uint8_t v[64 * 6 + 32], m[48];
    std::uint32_t s = 4711;
    const auto rnd = [&s] { return s = s * 1103515245u + 12345u, s >> 12; };
    for (int i = 0; i < 64 * 3; ++i) put16(v + 2 * i, std::uint32_t(int(rnd() % 12000) - 6000));
    const std::int32_t rows[12] = {9000, 90 << 16, -21000, 61000, -12000, 3 << 16, 58000, 15000, 60000, -(5 << 16), 9000, -7000};
    for (int i = 0; i < 12; ++i) put32(m + 4 * i, std::uint32_t(rows[i]));
    const Lens l{0x8000, 200 << 16, 190 << 16};
    static Vert want[64];
    transform(v, 64, m, l);
    std::copy(g_v, g_v + 64, want);
    transform_vec(v, 64, m, l);
    const auto near = [](int a, int b, int d) { return a - b <= d && b - a <= d; };
    for (int i = 0; i < 64; ++i) {
        const Vert &a = want[i], &b = g_v[i];
        if (!near(a.x, b.x, 8) || !near(a.y, b.y, 8) || !near(a.z, b.z, 8)) return false;
        if (a.z >= l.near_z && a.sx != -0x8000 && a.sy != -0x8000 && (!near(a.sx, b.sx, 1) || !near(a.sy, b.sy, 1))) return false;
    }
    return true;
}
#endif

inline std::uint32_t pack(const Vert& v) { return std::uint32_t(std::uint16_t(v.sx)) << 16 | std::uint16_t(v.sy); }

// The facing test, 0x060D3A7C.
inline bool faces(const Vert& p0, const Vert& p1, const Vert& p2, const Vert& p3, bool flip) {
    const auto s = [](int a) { return int(std::int16_t(a)); };
    const int ax = p0.sx - p1.sx, ay = p1.sy - p0.sy;
    if (ax == 0 && ay == 0) {
        const int c = s(p3.sx - p2.sx) * s(p2.sy - p1.sy) + s(p1.sx - p2.sx) * s(p3.sy - p2.sy);
        return (c >= 0) != flip;
    }
    const int bx = p2.sx - p1.sx, by = p2.sy - p1.sy;
    if (bx == 0 && by == 0) {
        const int c = s(p0.sx - p3.sx) * s(ay) + s(ax) * s(p0.sy - p3.sy);
        return (c >= 0) == flip;
    }
    return (s(bx) * s(ay) + s(ax) * s(by) > 0) != flip;
}
inline int abs16(int v) { return v < 0 ? -v : v; }
}  // namespace

namespace {
// The cars of the draw list being filled (gfx/lights.h).
struct LampCar {
    std::uint32_t from = 0, to = 0;  // its records
    int bucket = 0x400, top = -1;    // of the command of it that is drawn last, and first
    std::uint32_t command = 0, first = 0;
    std::uint32_t car = 0;
};
LampCar g_lamp_cars[gfx::lights::kCars];
gfx::lights::Inverse g_own;   // the player's car, whose lamps light what they reach
gfx::lights::Glow g_own_glow;  // (the same for the vector unit)
bool g_own_here = false;     // it does this pass
int g_lamp_now = -1;         // the car whose models are being put in the list
LampCar* car_of(std::uint32_t rec) {
    for (int i = 0; i < gfx::lights::g_cars; ++i)
        if (rec >= g_lamp_cars[i].from && rec < g_lamp_cars[i].to) return &g_lamp_cars[i];
    return nullptr;
}
// Whether a car brakes: its brake lamps, 0..1. The players' cars by their brake pedal, which a replay plays back too; the
// computer's by the speed it wants (its controller's +0x90) below the speed it has (+0x8c). Lifting off or losing speed in
// a bend is no braking.
struct Pedal {
    std::uint32_t car = 0;
    std::uint64_t field = 0;
    float level = 0;
};
Pedal g_pedal[8];
float braking(std::uint32_t car) {
    const std::uint32_t slot = (car - 0x060461cc) / 0x60;
    if (slot >= 8) return 0;
    bool on = slot < 2 && G<byte>(0x060425da + slot * 44) > 0x30 + 13;  // (its byte: 0x30 let go, 0xb4 all of it)
    if (const std::uint32_t c = G<uint>(0x06006848) + slot * 0xf8; !on && (c >> 20) == 0x060 && G<uint>(c) == car) {
        const int has = G<int>(c + 0x8c), wants = G<int>(c + 0x90);
        on = slot != 0 && has > 0x4000 && wants > 0 && wants < has - has / 20;
    }
    Pedal& p = g_pedal[slot];
    const std::uint64_t now = sat::machine().field;
    if (p.car != car || now - p.field > 12) p = {car, now, on ? 1.0f : 0.0f};
    else if (now != p.field) {  // (a lamp takes a moment to glow and to go out)
        p.level = on ? std::min(1.0f, p.level + 0.5f * float(now - p.field)) : std::max(0.0f, p.level - 0.2f * float(now - p.field));
        p.field = now;
    }
    return p.level;
}
}  // namespace

// Where the car stands for the camera, and what of its lamps is lit.
static void lamps_of(int at, std::uint32_t car, bool mirror) {
    namespace L = gfx::lights;
    L::Car& c = L::g_car[at];
    const std::uint32_t m = G<uint>(0x060d939c);
    for (std::uint32_t i = 0; i < 12; ++i) c.m[i] = float(G<int>(m + i * 4)) / 65536.0f;
    c.brake = braking(car), c.own = car == G<uint>(0x060464cc), c.seen = false, c.mirror = mirror;
    c.focal[0] = float(G<int>(0x060d920c)) / 65536.0f, c.focal[1] = float(G<int>(0x060d9210)) / 65536.0f;
    c.side = (G<int>(0x06006b80) == 0) != mirror ? 1.0f : -1.0f;
    std::uint32_t n = 0;  // its place in the cars' table: 0 is the player's
    while (n < 16 && G<uint>(0x06046cac + n * 4) != car) ++n;
    c.lit = c.own ? L::g_own_lit : L::rival_lit(n);
    if (!mirror) L::g_focal[0] = c.focal[0], L::g_focal[1] = c.focal[1], L::g_side = c.side;
}
void car_lamps(std::uint32_t car, bool mirror) {
    namespace L = gfx::lights;
    g_lamp_now = -1;
    if (!L::g_on) return;
    int at = L::g_cars;  // (known already, course_lamps, unless this is the mirror)
    for (int i = 0; i < L::g_cars; ++i)
        if (!mirror && g_lamp_cars[i].car == car && !L::g_car[i].mirror) at = i;
    if (at >= L::kCars) return;
    if (at == L::g_cars) lamps_of(at, car, mirror), ++L::g_cars;
    L::g_car[at].seen = true;
    g_lamp_cars[g_lamp_now = at] = {0x060ce100 + G<uint>(0x060d93e8) * 56, 0, 0x400, -1, 0, 0, car};
}
void course_lamps() {
    namespace L = gfx::lights;
    const std::uint32_t car = G<uint>(0x060464cc);
    if (!L::g_on || (car >> 20) != 0x060 || L::g_cars >= L::kCars) return;
    // As 0x06037570 places a car; the engine's matrix stack is as it was afterwards.
    CodeRef{G<uint>(0x060d00c8)}();
    CodeRef{G<uint>(0x060d01e8)}(car, 0x1999);
    CodeRef{G<uint>(0x060d00ec)}(G<uint>(car + 0x1c));
    CodeRef{G<uint>(0x060d00e8)}(G<uint>(car + 0x18));
    CodeRef{G<uint>(0x060d00f0)}(G<uint>(car + 0x20));
    lamps_of(L::g_cars, car, false);
    g_own.of(L::g_car[L::g_cars]), g_own_here = g_own.lit || g_own.brake >= 0.05f;
    if (g_own_here) g_own_glow.of(g_own);
    g_lamp_cars[L::g_cars++] = {0, 0, 0x400, -1, 0, 0, car};
    CodeRef{G<uint>(0x060d00cc)}();
}
void car_done() {
    if (g_lamp_now >= 0) g_lamp_cars[g_lamp_now].to = 0x060ce100 + G<uint>(0x060d93e8) * 56;
}
void lamps_place() {
    for (int i = 0; i < gfx::lights::g_cars; ++i) {
        LampCar& c = g_lamp_cars[i];
        if (c.command && c.command < gfx::kFadeCommands) gfx::lights::g_lamp_after[c.command] = std::uint8_t(i + 1);
        if (c.first && c.first < gfx::kFadeCommands) gfx::lights::g_lamp_before[c.first] = std::uint8_t(i + 1);
        if (c.to) c.from = c.to = c.command = c.first = 0;  // (the next list of the pass has its records in the same place)
    }
}

static int g_batch_direct = 0;  // of the batch being made: polygons that have no command
void batch_open() { g_batch_direct = 0; }
bool batch_done(std::uint32_t dst, std::uint32_t src, int count) {
    using namespace gfx::direct;
    if (!g_on || g_batch_direct == count) return g_on;
    const std::uint32_t first = (dst & 0x7ffff) >> 5;
    for (int i = 0; i < count; ++i) {
        const std::uint32_t n = place(first + std::uint32_t(i));
        if (n >= kSet) return false;
        Poly& d = g_poly[g_set][n];
        if (g_batch_direct && d.pass == g_pass && !(d.kind & kCommand)) continue;
        std::memcpy(&d, wh(src + std::uint32_t(i) * 0x20), 28);
        d.pass = g_pass, d.kind = kCommand;
    }
    return true;
}
void list_begin() { gfx::direct::next_pass(); }
void list_reset() { gfx::direct::next_pass(), gfx::direct::forget(); }

bool draw_record(std::uint32_t rec) {
    const std::uint8_t* const r = host(rec);
    if (!r) return false;
    const std::uint32_t head = be32(r);
    const std::uint8_t* model = host(be32(r + 4));
    if (!model) return false;
    const std::uint32_t nv = be32(model);
    if (nv == 0 || nv > 256) return false;
    const std::uint8_t* const verts = model + 4;
    const std::uint8_t* poly = verts + nv * 6 + (nv & 1) * 2;
    std::uint32_t npoly = be32(poly);
    const std::uint32_t poly_at = be32(r + 4) + std::uint32_t(poly - model) + 4;
    poly += 4;

    // The state the ported routines would leave (0x060D33AE, 0x060D3DAC).
    const std::uint32_t base = head & 0xffff;
    G<ushort>(0x060d91a6) = ushort(base);
    G<ushort>(0x060d91a4) = (head >> 16 & 0xff) != 0 ? 0x100 : 0;
    const Lens lens{G<int>(0x060d91bc), G<int>(0x060d920c), G<int>(0x060d9210)};
    // The distance fade: opacity 31 up to `start`, 0 from `end` on.
    struct {
        std::int32_t end = 0x7fffffff, start = 0x7fffffff, inv = 0;
        int at(std::int32_t z) const { return z <= start ? 31 : z >= end ? 0 : ((end - z) >> 8) * inv >> 16; }
    } far;
    if (g_course && g_far_limit > 0) {
        far.end = std::int32_t(g_far_limit) << 16, far.start = far.end / 5 * 4, far.inv = (31 << 16) / ((far.end - far.start) >> 8);
        if (std::int32_t(be32(r + 12)) - (90 << 16) > far.end) return true;  // all of it beyond
    }
#if SUPRA_VEC
    if (g_vec == 0) g_vec = vec_trial() ? 1 : -1;
    if (g_vec > 0) transform_vec(verts, int(nv), r + 8, lens);
    else transform(verts, int(nv), r + 8, lens);
#else
    transform(verts, int(nv), r + 8, lens);
#endif

    const std::uint32_t clip = G<uint>(0x060d91a8), limit = G<uint>(0x060d91ac);
    const int cx = std::int16_t(clip >> 16), cy = std::int16_t(clip), lx = int(limit >> 16), ly = int(limit & 0xffff);
    const bool mirror = G<short>(0x060d919e) != 0, direct = gfx::direct::g_on;
    const std::uint32_t tex[2] = {G<ushort>(0x060d6078), G<ushort>(0x060d607a)};
    std::uint32_t cmd = G<uint>(0x060d9190);
    std::int32_t made = 0, listed = G<int>(0x060d9198);
    std::uint32_t index = G<ushort>(0x060d91a0);
    std::int32_t last_colour = -1, last_mode = 0;
    const auto save = [&] {
        if (!made) return;
        G<uint>(0x060d9190) = cmd, G<int>(0x060d9188) = G<int>(0x060d9188) + made, G<int>(0x060d9198) = listed;
        G<ushort>(0x060d91a0) = ushort(index), made = 0;
    };
    // The cars' lights: the plane of each polygon beside its commands, and which command is a car's last.
    namespace L = gfx::lights;
    const bool lit = L::g_on && clip == 0x00b00070;  // (the whole screen's camera: not the driver's mirror)
    LampCar* const lamp_car = L::g_on ? car_of(rec) : nullptr;
    float pa = 0, pb = 0, pc = 0;
    // Whether the light can reach this model, and of each corner on which sides of it it lies (Inverse::beyond).
    bool near = false;
    static std::uint32_t beyond[256];
#if SUPRA_GLOW
    alignas(64) static std::uint32_t glow[512 + 16];  // the vector unit's: for each four corners their light, then where they lie
    const bool vec = L::g_glow >= 0 && L::glow_vec();
#else
    constexpr bool vec = false;
#endif
    if (lit && g_own_here && !(lamp_car && L::g_car[lamp_car - g_lamp_cars].own)) {  // (a car does not light itself)
        constexpr float u = 1.0f / 65536.0f;
        const float mx = float(std::int32_t(be32(r + 8 + 36))) * u, my = float(std::int32_t(be32(r + 8 + 20))) * u, mz = float(std::int32_t(be32(r + 8 + 4))) * u;
        float o[3];
        g_own.apply(mx, my, mz, o);
        const float size = g_course && base == 0x500 ? 80.0f : 6.0f;
        near = o[2] + size >= L::kTail - 8.0f && o[2] - size <= L::kNose + L::kReach && std::fabs(o[0]) - size * 1.2f <= 2.6f + 0.42f * std::max(0.0f, o[2]);
#if SUPRA_GLOW
        if (near && vec) L::mv_glow(g_v, glow, int(nv + 3) >> 2, g_own_glow);
#endif
        if (near && !vec) for (std::uint32_t k = 0; k < nv; ++k) beyond[k] = g_own.beyond(float(g_v[k].x) * u, float(g_v[k].y) * u, float(g_v[k].z) * u);
    }
    const auto reached = [&](const std::uint8_t* q) {
#if SUPRA_GLOW
        if (vec) {
            const auto at = [](std::uint32_t i) { return glow[4 + (i & ~3u) * 2 + (i & 3u)]; };
            const std::uint32_t all = at(q[4]) & at(q[5]) & at(q[6]) & at(q[7]);
            return !(all & L::kBeyondBeams) || !(all & L::kBeyondTail);
        }
#endif
        const std::uint32_t all = beyond[q[4]] & beyond[q[5]] & beyond[q[6]] & beyond[q[7]];
        return !(all & 0xffu) || !(all >> 8);
    };
    // The light at a corner of the model, found once (kSome: there is some).
    constexpr std::uint32_t kSome = 1u << 24, kFound = 1u << 25;
    static std::uint32_t light[256];
    if (near && !vec) std::memset(light, 0, nv * 4);
    const auto light_of = [&](const Vert* v) {
#if SUPRA_GLOW
        if (vec) {
            const std::uint32_t i = std::uint32_t(v - g_v), *const o = glow + (i & ~3u) * 2 + (i & 3u);
            return o[0] | (o[4] & L::kSomeLight ? kSome : 0);
        }
#endif
        std::uint32_t& w = light[v - g_v];
        if (!w) {
            constexpr float u = 1.0f / 65536.0f;
            const float x = float(v->x) * u, y = float(v->y) * u, z = float(v->z) * u;
            L::Rgb sum;
            float o[3];
            g_own.apply(x, y, z, o);
            L::light_at(o[0], o[1], o[2], g_own.brake, g_own.lit, sum);
            w = L::light_word(sum) | kFound | (sum.r >= L::kLeast ? kSome : 0);
        }
        return w;
    };
    const auto plane = [&](const Vert& a, const Vert& b, const Vert& c, const Vert& d) {
        constexpr float u = 1.0f / 65536.0f;
        const float ux = float(c.x - a.x) * u, uy = float(c.y - a.y) * u, uz = float(c.z - a.z) * u;
        const float vx = float(d.x - b.x) * u, vy = float(d.y - b.y) * u, vz = float(d.z - b.z) * u;
        const float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
        const float k = nx * float(a.x) * u + ny * float(a.y) * u + nz * float(a.z) * u;
        if (std::fabs(k) < 1e-5f) return pc = 0, void();
        const float i = 1.0f / k;
        pa = nx * i / L::g_focal[0] * L::g_side, pb = -ny * i / L::g_focal[1], pc = nz * i;
        if (pc == 0) pc = 1e-9f;
    };
    const auto tag = [&](std::uint32_t first, std::uint32_t end) {  // commands first .. end, staged
        const std::uint32_t at = 0x060c8000 - (G<uint>(0x060d918c) & 0x7ffff);
        for (std::uint32_t n = first; n != end; n = (n + 4) & 0xffff) L::plane_put(n >> 2, wh(at + n * 8), pa, pb, pc);
    };
    const auto load = [&] { cmd = G<uint>(0x060d9190), listed = G<int>(0x060d9198), index = G<ushort>(0x060d91a0); };
    std::uint8_t* const buckets = wh(0x060df000);

    for (std::uint32_t i = 0; i < npoly; ++i, poly += 12) {
        if ((reinterpret_cast<std::uintptr_t>(poly) & 63) < 12) core::line_soon(poly + 64);
        const std::uint32_t attr = be32(poly);
        const Vert &p0 = g_v[poly[4]], &p1 = g_v[poly[5]], &p2 = g_v[poly[6]], &p3 = g_v[poly[7]];
        // Beyond the near plane, all four? (A corner without a projection hides the polygon.)
        const int z0 = p0.z, z1 = p1.z, z2 = p2.z, z3 = p3.z;
        if (z0 <= lens.near_z || z1 <= lens.near_z || z2 <= lens.near_z || z3 <= lens.near_z) {
            if (z0 <= lens.near_z && z1 <= lens.near_z && z2 <= lens.near_z && z3 <= lens.near_z) continue;  // (all of it: nothing to draw)
            save();
            for (int k = 4; k < 8; ++k) {
                const Vert& v = g_v[poly[k]];
                std::uint8_t* const o = wh(kVerts + poly[k] * 16u);
                put32(o, std::uint32_t(v.x)), put32(o + 4, std::uint32_t(v.y)), put32(o + 8, std::uint32_t(v.z));
                put32(o + 12, g_vec > 0 && v.z < lens.near_z ? 0u : pack(v));
            }
            const std::uint32_t first = index;
            f_060d3e50(1, P<byte>(poly_at + i * 12));
            load();
            if (near && first != index && reached(poly)) plane(p0, p1, p2, p3), tag(first, index);
            last_colour = -1;
            continue;
        }
        if (!(attr >> 16 & 1) && !faces(p0, p1, p2, p3, (attr >> 13 & 1) != 0)) continue;
        int minx = p0.sx, maxx = p0.sx, miny = p0.sy, maxy = p0.sy;
        for (const Vert* p : {&p1, &p2, &p3}) {
            if (p->sx < minx) minx = p->sx;
            if (p->sx > maxx) maxx = p->sx;
            if (p->sy < miny) miny = p->sy;
            if (p->sy > maxy) maxy = p->sy;
        }
        if (minx == -0x8000 || miny == -0x8000 || maxx == 0x7fff || maxy == 0x7fff) continue;  // (a corner without a place)
        if (minx >= cx || miny >= cy || -cx >= maxx || -cy >= maxy) continue;
        // The sort depth: the far z, the mean of near and far, or the near z.
        int lo = z0, hi = z0;
        for (const int z : {z1, z2, z3}) {
            if (z < lo) lo = z;
            else if (z > hi) hi = z;
        }
        std::uint32_t fade = 0;  // (corners p0..p3, 5 bits each)
        if (hi > far.start) {
            if (lo >= far.end) continue;
            fade = gfx::kFadeValid | std::uint32_t(far.at(z0)) << 15 | std::uint32_t(far.at(z1)) << 10 | std::uint32_t(far.at(z2)) << 5 | std::uint32_t(far.at(z3));
        }
        const std::uint32_t how = attr >> 9 & 0x60;
        const std::int32_t depth = how == 0x40 ? hi : how ? std::int32_t(std::uint32_t(lo) + std::uint32_t(hi)) >> 1 : lo;
        const std::uint32_t tail = be32(poly + 8);
        const std::uint32_t colour = ((tail >> 16) + base) & 0xffff;
        std::uint32_t mode = (tail & 1) << 8;
        last_colour = std::int32_t(colour), last_mode = std::int32_t(mode);
        if (minx <= -lx || maxx >= lx || miny <= -ly || maxy >= ly) {  // cut at the screen's edge
            save();
            const Vert* const q[4] = {&p0, &p1, &p2, &p3};
            for (uint k = 0; k < 4; ++k) {
                put32(wh(kQuad + k * 4), pack(*q[k]));
                put32(wh(kQuad + 16 + k * 4), std::uint32_t(abs16(q[k]->sx)) << 16 | std::uint32_t(abs16(q[k]->sy)));
            }
            G<ushort>(0x060d91a2) = ushort(colour), G<ushort>(0x060d91a4) = ushort(mode);
            const std::uint32_t first = index;
            f_060d4d34(attr, P<uint>(kQuad), depth);
            load();
            if (near && first != index && reached(poly)) plane(p0, p1, p2, p3), tag(first, index);
            if (fade) {  // (its pieces: all alike, by the middle of it)
                const std::uint32_t o = std::uint32_t(far.at(std::int32_t((std::int64_t(lo) + hi) >> 1)));
                for (std::uint32_t n = first; n != index; n = (n + 4) & 0xffff)
                    gfx::fade_put(n >> 2, wh(0x060c8000 + (n * 8 - (G<uint>(0x060d918c) & 0x7ffff))), gfx::kFadeValid | o * 0x8421u);
            }
            last_colour = -1;
            continue;
        }
        // The command (0x060D5EEC).
        if (listed >= 0x5fc) continue;
        const Vert* q[4] = {&p0, &p1, &p2, &p3};
        std::uint32_t flip = 0;
        if (minx < -cx || maxx > cx || miny < -cy || maxy > cy) {
            mode |= 0x480;
            const auto reach = [](const Vert& v) { return abs16(v.sx) + abs16(v.sy); };
            int best = reach(p0), d = reach(p1);
            if (d <= best) best = d, flip = 0x10;
            if ((d = reach(p2)) <= best) best = d, flip = 0x30;
            if (reach(p3) <= best) flip = 0x20;
            if (flip == 0x10) q[0] = &p1, q[1] = &p0, q[2] = &p3, q[3] = &p2;
            else if (flip == 0x20) q[0] = &p3, q[1] = &p2, q[2] = &p1, q[3] = &p0;
            else if (flip == 0x30) q[0] = &p2, q[1] = &p3, q[2] = &p0, q[3] = &p1;
        } else {
            mode |= 0x880;
        }
        if (direct) {  // (its numbers are the command's: the renderer takes them from here)
            const std::uint32_t at = gfx::direct::place(index >> 2);
            if (at >= gfx::direct::kSet) continue;
            gfx::direct::Poly& d = gfx::direct::g_poly[gfx::direct::g_set][at];
            if (!(at & 1)) core::line_new(&d), (&d)[1].pass = 0;  // (two of them a line, filled one after the other)
            const bool flat = (attr & 0xff) == 0;
            d.tex = (attr >> 16 & 0xfffcu) | (attr & 0x1fffu) << 16;
            d.colr = std::uint16_t(colour), d.pmod = std::uint16_t(mode | (flat ? 0x40u : tex[attr >> 17 & 1]));
            d.flip = std::uint8_t(flat ? 0 : flip), d.kind = flat ? 0 : gfx::direct::kTextured, d.pass = gfx::direct::g_pass;
            const int side = mirror ? -1 : 1;
            for (int k = 0; k < 4; ++k) d.q[2 * k] = std::int16_t(q[k]->sx * side), d.q[2 * k + 1] = q[k]->sy;
            if (fade) {
                const auto of = [&](int k) { return fade >> (15 - 5 * k) & 31u; };
                static constexpr std::uint8_t kOrder[4][4] = {{0, 1, 2, 3}, {1, 0, 3, 2}, {3, 2, 1, 0}, {2, 3, 0, 1}};
                const std::uint8_t* const o = kOrder[flip >> 4];
                fade = gfx::kFadeValid | of(o[0]) << 15 | of(o[1]) << 10 | of(o[2]) << 5 | of(o[3]);
            }
            d.fade = fade;
            if (near && reached(poly)) {
                L::Plane& l = gfx::direct::g_light[gfx::direct::g_set][at];
                const int ex = (p1.sx - p0.sx) - (p2.sx - p3.sx), ey = (p1.sy - p0.sy) - (p2.sy - p3.sy);
                l.kind = 0;
                if (!fade && maxx - minx <= L::kSmallX && maxy - miny <= L::kSmallY && ex <= 6 && ex >= -6 && ey <= 6 && ey >= -6) {
                    const std::uint32_t w[4] = {light_of(q[0]), light_of(q[1]), light_of(q[2]), light_of(q[3])};
                    if ((w[0] | w[1] | w[2] | w[3]) & kSome) {
                        l.kind = L::kCorners;
                        for (int k = 0; k < 4; ++k) l.corner[k] = w[k] & 0xffffff;
                    }
                } else {
                    plane(p0, p1, p2, p3);
                    if (pc != 0) l.kind = L::kPlane, l.a = pa, l.b = pb, l.c = pc;
                }
                if (l.kind) d.kind |= gfx::direct::kLight;
            }
            ++g_batch_direct;
        } else {
        std::uint8_t* const c = wh(cmd);
        if ((attr & 0xff) == 0) {
            put16(c, 0x1004);
            mode |= 0x40;
        } else {
            put16(c, 0x1002 | flip);
            mode |= tex[attr >> 17 & 1];
            put32(c + 8, attr & 0xfffc1fff);
        }
        put32(c + 4, mode << 16 | colour);
        if (fade) {
            const auto of = [&](int k) { return fade >> (15 - 5 * k) & 31u; };
            static constexpr std::uint8_t kOrder[4][4] = {{0, 1, 2, 3}, {1, 0, 3, 2}, {3, 2, 1, 0}, {2, 3, 0, 1}};
            const std::uint8_t* const o = kOrder[flip >> 4];
            fade = gfx::kFadeValid | of(o[0]) << 15 | of(o[1]) << 10 | of(o[2]) << 5 | of(o[3]);
        }
        if (mirror) {
            for (int k = 0; k < 4; ++k) put32(c + 12 + 4 * k, std::uint32_t(std::uint16_t(-q[k]->sx)) << 16 | std::uint16_t(q[k]->sy));
        } else {
            for (int k = 0; k < 4; ++k) put32(c + 12 + 4 * k, pack(*q[k]));
        }
        if (fade) gfx::fade_put(index >> 2, c, fade);
        if (near && reached(poly)) {
            const int ex = (p1.sx - p0.sx) - (p2.sx - p3.sx), ey = (p1.sy - p0.sy) - (p2.sy - p3.sy);
            if (!fade && maxx - minx <= L::kSmallX && maxy - miny <= L::kSmallY && ex <= 6 && ex >= -6 && ey <= 6 && ey >= -6) {
                const std::uint32_t w[4] = {light_of(q[0]), light_of(q[1]), light_of(q[2]), light_of(q[3])};
                if ((w[0] | w[1] | w[2] | w[3]) & kSome) L::corners_put(index >> 2, c, w[0] & 0xffffff, w[1] & 0xffffff, w[2] & 0xffffff, w[3] & 0xffffff);
            } else plane(p0, p1, p2, p3), L::plane_put(index >> 2, c, pa, pb, pc);
        }
        }
        cmd += 0x20, ++made, ++listed;
        // Its place in the bucket of its depth, or in the next nearer one with room (0x060D4E90).
        int b = std::int32_t(std::uint32_t(depth) >> 14);
        if (b < 0x400) {
            while (b >= 0 && std::int8_t(buckets[b]) == 0x40) --b;
            if (b >= 0) {
                const int used = std::int8_t(buckets[b]);
                buckets[b] = std::uint8_t(used + 1);
                put16(wh(0x060e0000 + std::uint32_t(b) * 0x80 + std::uint32_t(used) * 2), index);
                if (lamp_car) {
                    if (b <= lamp_car->bucket) lamp_car->bucket = b, lamp_car->command = index >> 2;
                    if (b > lamp_car->top) lamp_car->top = b, lamp_car->first = index >> 2;
                }
            }
        }
        index = (index + 4) & 0xffff;
    }
    save();
    if (last_colour >= 0) G<ushort>(0x060d91a2) = ushort(last_colour), G<ushort>(0x060d91a4) = ushort(last_mode);
    return true;
}

bool block_in_reach() {
    if (g_far_limit <= 0) return false;
    const std::uint32_t m = G<uint>(0x060d939c);
    const std::int32_t x = G<int>(m + 12) >> 16, z = G<int>(m + 44) >> 16, r = 75;  // (a block's reach from its place)
    if (z - r > std::int32_t(g_far_limit) || z + r < 0) return false;
    const std::int32_t focal = std::max(1, G<int>(0x060d920c) >> 16);
    return ((x < 0 ? -x : x) - r) * focal < (z + r) * 176;
}

bool link(std::uint32_t counts, std::uint32_t entries, int buckets, int stride, bool more) {
    if ((counts & 0xDFF00003u) != 0x06000000u && counts != 0x060df400u) return false;
    auto& mem = sat::machine().mem;
    std::uint8_t* const vram = mem.vdp1_vram.data();
    const auto put = [&](std::uint32_t at, std::uint32_t v) {
        put16(vram + (at & 0x7fffe), v);
        mem.vdp1_written[(at >> 10) & 511u] = mem.vdp1_epoch;
    };
    const std::uint32_t end = G<ushort>(0x060d91a0);
    if (!more) put(end * 8, 0x8000);
    std::uint32_t cmd = G<uint>(0x060d9194) & 0x7ffff;
    const std::uint8_t* const n = wh(counts - std::uint32_t(buckets));
    const std::uint8_t* const e = wh(entries - std::uint32_t(buckets * stride * 2));
    if (gfx::direct::g_on) {
        gfx::direct::Chain& chain = gfx::direct::g_chain[gfx::direct::g_chain_at++ & 3];
        std::uint16_t *o = chain.number, *const last = o + std::size(chain.number);
        chain.start = ~0u;
        for (int b = buckets - 1; b >= 0; --b) {
            if ((b & 3) == 3) {  // (four empty ones at once)
                std::uint32_t w;
                std::memcpy(&w, __builtin_assume_aligned(n + b - 3, 4), 4);
                if (!w) { b -= 3; continue; }
            }
            const int k = std::int8_t(n[b]);
            const std::uint8_t* p = e + b * stride * 2;
            for (int i = 0; i < k && o < last; ++i, p += 2) *o++ = std::uint16_t(std::uint16_t(be16s(p)) >> 2);
        }
        chain.n = std::uint32_t(o - chain.number), chain.after = end * 8;
        chain.pass = gfx::direct::g_pass, chain.set = gfx::direct::g_set;
        put(cmd + 2, chain.n ? std::uint32_t(chain.number[0]) << 2 : end);
        if (chain.n) chain.start = std::uint32_t(chain.number[0]) << 5;
        return true;
    }
    for (int b = buckets - 1; b >= 0; --b) {
        if ((b & 3) == 3) {  // (four empty ones at once)
            std::uint32_t w;
            std::memcpy(&w, __builtin_assume_aligned(n + b - 3, 4), 4);
            if (!w) { b -= 3; continue; }
        }
        const int k = std::int8_t(n[b]);
        const std::uint8_t* p = e + b * stride * 2;
        for (int i = 0; i < k; ++i, p += 2) {
            const std::uint32_t next = std::uint16_t(be16s(p));
            put(cmd + 2, next);
            cmd = next * 8;
        }
    }
    put(cmd + 2, end);
    return true;
}

const std::uint8_t* reach(std::uint32_t a) { return host(a); }

bool outside(const std::uint8_t* p, std::int32_t x, std::int32_t z, int n) {
    // The crosses of each point with the next (their high words' signs): all alike inside.
    std::int32_t ax = (be16s(p) << 8) - x, ay = (be16s(p + 2) << 8) - z;
    const std::int32_t fx = ax, fy = ay;
    int signs = 0;
    for (int i = 1; i <= n; ++i) {
        std::int32_t bx = fx, by = fy;
        if (i < n) p += 4, bx = (be16s(p) << 8) - x, by = (be16s(p + 2) << 8) - z;
        signs |= std::int64_t(ax) * by - std::int64_t(bx) * ay >= 0 ? 1 : 2;
        if (signs == 3) return true;
        ax = bx, ay = by;
    }
    return false;
}

bool to_vdp1(std::uint32_t dst, std::uint32_t src, int bytes) {
    const std::uint32_t d = dst & 0x7ffffff;
    if ((d & 0x7f80003u) != 0x5c00000u || (src & 0x7f00003u) != 0x6000000u || bytes <= 0 || bytes & 3) return false;
    const std::uint32_t o = d & 0x7ffff;
    if (o + std::uint32_t(bytes) > 0x80000 || (src & 0xfffff) + std::uint32_t(bytes) > 0x100000) return false;
    auto& mem = sat::machine().mem;
    std::memcpy(mem.vdp1_vram.data() + o, wh(src), std::size_t(bytes));
    for (std::uint32_t b = o >> 10; b <= (o + std::uint32_t(bytes) - 1) >> 10; ++b) mem.vdp1_written[b] = mem.vdp1_epoch;
    return true;
}
#else
bool draw_record(std::uint32_t) { return false; }
void car_lamps(std::uint32_t, bool) {}
void car_done() {}
void course_lamps() {}
void lamps_place() {}
bool block_in_reach() { return false; }
bool link(std::uint32_t, std::uint32_t, int, int, bool) { return false; }
void batch_open() {}
bool batch_done(std::uint32_t, std::uint32_t, int) { return false; }
void list_begin() {}
void list_reset() {}
bool to_vdp1(std::uint32_t, std::uint32_t, int) { return false; }
const std::uint8_t* reach(std::uint32_t) { return nullptr; }
bool outside(const std::uint8_t*, std::int32_t, std::int32_t, int) { return false; }
#endif

}  // namespace spe::game::m2e
