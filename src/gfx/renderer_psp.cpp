// The picture on the PSP's graphics chip (GE), 480 x 272: the VDP1's command lists as triangle strips and the VDP2's
// scroll screens as sprites from tile atlases, mixed by the VDP2's priorities, windows, colour calculation and colour
// offsets. After Hornet's PSP renderer (Daytona USA).
//
// Touring Car's displays come in two kinds. 320 / 352 x 224 dots: every layer goes straight to the screen. 640 / 704
// dots across or 448 lines (the menus, and the race's instruments over a 352-dot 3D scene): text drawn straight would
// lose columns, so the scroll screens are put together at the display's own size in a spare part of video memory and
// come to the screen through the chip's linear filter; the polygons always go straight to the screen.
#include "gfx/renderer_psp.h"

#if defined(__PSP__) && !defined(SPE_PSP_GU)
#define SPE_PSP_GU 1  // (the test programs on a PC define it too, with a drawn-in-software GE)
#endif

#ifdef SPE_PSP_GU
#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspkernel.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "core/lines.h"
#include "gfx/lights_vec.h"
#include "gfx/direct_list.h"
#include "gfx/fade_tag.h"
#include "gfx/lights.h"
#include "gfx/menu_font.h"
#include "gfx/rotation.h"
#include "gfx/vdp1_list.h"
#include "sat/machine.h"
#include "sat/prof.h"

namespace spe::gfx {

namespace {

constexpr int kScreenWidth = 480, kScreenHeight = 272, kBufWidth = 512;
constexpr unsigned kFbSize = kBufWidth * kScreenHeight * 2;  // 16 bits a dot: every colour here is RGB555
constexpr unsigned kFb0Offset = 0, kFb1Offset = kFbSize;
// The scroll screens' own-size picture: 704 x 480 dots of 32 bits (the alpha says where something is drawn).
constexpr unsigned kWideOffset = kFbSize * 2;
constexpr int kWideStride = 704, kWideHeight = 480;
static_assert(kWideOffset + kWideStride * kWideHeight * 4 <= 0x200000);
// A race's sky (g_plate): in the part of it that a picture of 224 lines leaves free.
constexpr unsigned kPlateOffset = kWideOffset + kWideStride * 256 * 4;
constexpr int kPlateW = 1024, kPlateH = 400;
static_assert(kPlateOffset + kPlateW * kPlateH * 2 <= 0x200000);

alignas(16) unsigned g_display_list[65536];
bool g_gu_initialized = false;
bool g_gu_pending = false;  // a finished frame is owed to the screen
bool g_gu_drawing = false;  // the GE may still read this frame's list, corners and textures
std::uint32_t g_draw_fb = kFb0Offset;

inline std::uint32_t vr8(const std::uint8_t* v, std::uint32_t a) { return v[a & 0x7ffffu]; }
inline std::uint32_t vr16(const std::uint8_t* v, std::uint32_t a) {
    a &= 0x7fffeu;
    return (std::uint32_t(v[a]) << 8) | v[a + 1];
}

// ---- Colours. CRAM as 5551 (bit 15 set), and the same through each colour offset in use (0 none, 1 A, 2 B). ----
std::uint16_t g_cram[3][2048];
std::uint32_t g_colour_gen = 0;  // moves on when g_cram, the offsets or the sprite type changed
struct Offset {
    int c[3] = {};
    bool operator==(const Offset&) const = default;
    bool any() const { return c[0] | c[1] | c[2]; }
};
Offset g_offset[3];  // [0] stays 0

std::uint16_t offset555(std::uint16_t w, const Offset& o) {
    std::uint32_t r = 0x8000u;
    for (int k = 0; k < 3; ++k) {
        const int v = int((w >> (5 * k)) & 31u) * 255 / 31 + o.c[k];
        r |= std::uint32_t(std::clamp(v, 0, 255) * 31 + 127) / 255u << (5 * k);
    }
    return std::uint16_t(r);
}

// How the VDP2 reads a word of the sprite layer (SPCTL's sprite type, sprite_dot in vdp2.hlsl).
struct SpriteType {
    bool rgb = true;  // a word with bit 15 is an RGB colour
    std::uint8_t pr_shift = 14, pr_mask = 3, cc_shift = 11, cc_mask = 7;
    std::uint16_t dc_mask = 0x7ff;
    std::uint32_t base = 0;  // the sprites' CRAM offset
    int offset = 0;          // the colour offset (g_cram's first index)
    bool operator==(const SpriteType&) const = default;
} g_spr;

// The time of day: the course's and the cars' colours through a gain a channel, the sky's by their brightness along a
// run of colours (its blue is the darkest, its clouds the lightest). g_tone: the one in force, 0 none (g_psp_time in a
// race).
int g_tone = 0;
struct Tone {
    std::uint8_t gain[3];    // 64 = 1
    std::uint8_t lift[3];    // added, of 31
    std::uint8_t sky[4][3];  // the sky from its darkest colour to its lightest, 0..31
};
constexpr Tone kTone[5] = {
    {},
    {{62, 55, 62}, {2, 1, 2}, {{11, 12, 20}, {20, 16, 21}, {29, 22, 20}, {31, 28, 25}}},  // dawn: mauve to rose
    {{68, 50, 38}, {2, 0, 0}, {{12, 6, 12}, {25, 11, 8}, {31, 19, 7}, {31, 27, 16}}},     // sunset: purple to orange
    {{24, 29, 44}, {0, 0, 1}, {{0, 1, 4}, {2, 3, 8}, {5, 7, 13}, {11, 13, 19}}},          // night: navy
    {{17, 21, 33},
     {0, 0, 0},
     {{0, 1, 3}, {1, 2, 7}, {4, 6, 11}, {9, 11, 16}}},  // night with the lamps lit: darker around them
};
std::uint16_t tone_land(std::uint16_t w) {
    const Tone& t = kTone[g_tone];
    const auto ch = [&](int k) {
        return std::uint32_t(std::min(31u, ((w >> (5 * k) & 31u) * t.gain[k] >> 6) + t.lift[k]));
    };
    return std::uint16_t((w & 0x8000u) | ch(0) | ch(1) << 5 | ch(2) << 10);
}
std::uint16_t tone_sky(std::uint16_t w) {
    const Tone& t = kTone[g_tone];
    // Brightness with the blue left out: a clear sky is dark in red and green, a cloud light in all.
    const int l = std::clamp(int((w & 31u) * 5 + (w >> 5 & 31u) * 3) - 40, 0, 191);  // 0..191 in three steps of 64
    const int i = std::min(l >> 6, 2), f = l - i * 64;
    std::uint32_t o = w & 0x8000u;
    for (int k = 0; k < 3; ++k) o |= std::uint32_t((t.sky[i][k] * (64 - f) + t.sky[i + 1][k] * f + 32) >> 6) << (5 * k);
    return std::uint16_t(o);
}

// `day`: in its daylight colour whatever the hour (a polygon in the lamps' light: v1_lit).
std::uint16_t sprite555(std::uint16_t w, bool day = false) {  // a framebuffer word as the GE takes it; 0: nothing there
    if (g_spr.rgb && (w & 0x8000u)) {
        if (g_spr.offset) w = offset555(w, g_offset[g_spr.offset]);
        return g_tone && !day ? tone_land(w) : w;
    }
    const std::uint32_t dc = w & g_spr.dc_mask;
    if (!dc) return 0;
    const std::uint16_t c = g_cram[g_spr.offset][(g_spr.base + dc) & 0x7ffu];
    return g_tone && !day ? tone_land(c) : c;
}
std::uint32_t abgr(std::uint16_t c) {
    const std::uint32_t r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
    return 0xff000000u | ((b << 3 | b >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (r << 3 | r >> 2);
}

}  // namespace

std::uint64_t g_prof_ge_wait_us = 0;
volatile unsigned g_ge_us = 0, g_ge_pictures = 0;
bool g_ge_probe = false;
unsigned g_ge_part_us[3] = {};
static volatile unsigned g_ge_from = 0;  // when the list was complete; 0: not being timed
static void ge_done(int) {
    if (const unsigned t = g_ge_from)
        g_ge_us = g_ge_us + (unsigned(sceKernelGetSystemTimeWide()) - t), g_ge_pictures = g_ge_pictures + 1,
        g_ge_from = 0;
}
static std::uint64_t g_ge_part_t = 0;
static void ge_part(
    int part) {  // (while g_ge_probe is set: all that was drawn since the last one is finished and timed)
    if (!g_ge_probe) return;
    g_ge_part_t = sceKernelGetSystemTimeWide();
    sceGuFinish(), sceGuSync(0, 0);
    g_ge_part_us[part] += unsigned(sceKernelGetSystemTimeWide() - g_ge_part_t);
    sceGuStart(GU_DIRECT, g_display_list);
}
void (*g_overlay)(std::uint32_t fb) = nullptr;
MenuText g_menu_text[12];
int g_menu_texts = 0, g_psp_time = 0;
char g_psp_missing[96] = {};  // what this picture asked for and the renderer does not do (for the log)
static void missing(const char* what, unsigned v) {
    std::snprintf(g_psp_missing, sizeof g_psp_missing, "%s %x", what, v);
}

void psp_init() {
    if (g_gu_initialized) return;
    sceGuInit();
    sceGuSetCallback(GU_CALLBACK_FINISH, ge_done);
    sceGuStart(GU_DIRECT, g_display_list);
    sceGuDrawBuffer(GU_PSM_5650, reinterpret_cast<void*>(kFb0Offset), kBufWidth);
    sceGuDispBuffer(kScreenWidth, kScreenHeight, reinterpret_cast<void*>(kFb1Offset), kBufWidth);
    sceGuOffset(2048 - (kScreenWidth / 2), 2048 - (kScreenHeight / 2));
    sceGuViewport(2048, 2048, kScreenWidth, kScreenHeight);
    sceGuScissor(0, 0, kScreenWidth, kScreenHeight);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuShadeModel(GU_FLAT);
    sceGuDisable(GU_CULL_FACE);
    sceGuEnable(GU_TEXTURE_2D);
    static const ScePspIMatrix4 dither = {{-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};
    sceGuSetDither(&dither);  // (on only for what the lamps light: set_mix)
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    g_gu_initialized = true;
}

// Waits for the GE only: before the CPU rewrites anything it reads. The frame stays to be shown.
static void psp_sync() {
    if (!g_gu_drawing) return;
    prof::Mark mark(prof::kGeWait);
    const std::uint64_t t0 = sceKernelGetSystemTimeWide();
    sceGuSync(0, 0);
    g_prof_ge_wait_us += sceKernelGetSystemTimeWide() - t0;
    g_gu_drawing = false;
}

void psp_present() {
    if (!g_gu_pending) return;
    psp_sync();
    if (g_overlay) g_overlay(g_draw_fb);
    sceGuSwapBuffers();
    g_draw_fb = g_draw_fb == kFb0Offset ? kFb1Offset : kFb0Offset;
    g_gu_pending = false;
}

void psp_shutdown() {
    if (!g_gu_initialized) return;
    psp_present();
    sceGuTerm();
    g_gu_initialized = false;
}

// sceGuDrawArray's four commands without its stall-address update, a system call for each draw: the list goes to the GE
// at the next call that moves it on (sceGuFinish at the latest).
static inline void ge_draw(int prim, int vtype, int count, const void* verts) {
    const unsigned a = unsigned(reinterpret_cast<std::uintptr_t>(verts));
    sceGuSendCommandi(0x12, vtype);
    sceGuSendCommandi(0x10, int((a >> 8) & 0xf0000u));
    sceGuSendCommandi(0x01, int(a & 0xffffffu));
    sceGuSendCommandi(0x04, (prim << 16) | count);
}

// A list of the chip's own commands, made in cached memory and called from the main list: a word each instead of a call
// into pspgu and an uncached store. The pieces of a frame lie one after the other; the chip has read the last frame's
// when a new main list begins.
struct GeWords {
    static constexpr int kWords = 24u << 10;
    std::uint32_t *w = nullptr, *start = nullptr, *line = nullptr;
    alignas(64) static inline std::uint32_t memory[kWords];
    static inline int used = 0;
    void open() {
        w = start = memory + used;
        line = reinterpret_cast<std::uint32_t*>((reinterpret_cast<std::uintptr_t>(w) + 63) & ~std::uintptr_t(63));
    }
    bool room(int n) const { return w + n + 40 <= memory + kWords; }  // for `n` words and more
    void ahead(int n) {
        for (; line < w + n; line += 16) core::line_new(line);
    }
    void put(unsigned op, unsigned arg) { *w++ = op << 24 | (arg & 0xffffffu); }
    void close() {
        if (w == start) return;
        put(0x0b, 0);  // (back to the main list)
        sceKernelDcacheWritebackRange(start, unsigned(reinterpret_cast<char*>(w) - reinterpret_cast<char*>(start)));
        sceGuCallList(start);
        used = int(w - memory) + 15 & ~15;
        w = start = nullptr;
    }
};

// A rectangle of one colour (ABGR), or with a texture's part, corners in dots of the buffer drawn into.
struct RectC {
    std::uint32_t c;
    std::int16_t x, y, z, pad;
};
static void fill_rect(int x0, int y0, int x1, int y1, std::uint32_t c) {
    auto* v = static_cast<RectC*>(sceGuGetMemory(2 * sizeof(RectC)));
    v[0] = {c, std::int16_t(x0), std::int16_t(y0), 0, 0}, v[1] = {c, std::int16_t(x1), std::int16_t(y1), 0, 0};
    ge_draw(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2, v);
}
struct RectT {
    float u, v, x, y, z;
};
static void tex_rect(float u0, float v0, float u1, float v1, float x0, float y0, float x1, float y1) {
    auto* v = static_cast<RectT*>(sceGuGetMemory(2 * sizeof(RectT)));
    v[0] = {u0, v0, x0, y0, 0}, v[1] = {u1, v1, x1, y1, 0};
    ge_draw(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, v);
}

// ---- VDP1 ----------------------------------------------------------------------------------------------------------
static std::uint64_t g_v1_wait_us = 0, g_v1_build_us = 0;
static unsigned g_v1_ntex = 0;
// A command as the chip will draw it. Its corners lie in g_v1v, as many words each as it needs: texture place (2) if
// textured, colour (1) if it fades, place on the screen (3).
struct V1Cmd {
    std::uint8_t kind;   // 0 textured, 1 flat, 2 the frame's first fill, 3 a lamp's glow, 4 a rival's pool of light
    std::uint8_t lines;  // GU_LINES
    std::uint8_t fade;   // its corners have colours: kBlend by their opacity, kLit in the lamps' light
    std::uint8_t words;  // a corner's
    std::uint16_t clip;  // index into g_v1clips
    std::uint16_t count;
    std::uint32_t first;  // word of g_v1v
    std::uint16_t tex;    // index into g_v1uses (textured)
    std::uint16_t flat;   // CMDCOLR: a flat colour's raw word, or the colour bank (with the sprite type's priority)
    std::uint8_t effect;  // 0, or how it mixes with what is there: kMesh, kHalf, kShadow, kDim
};
enum : std::uint8_t { kMesh = 1, kHalf, kShadow, kDim };
enum : std::uint8_t { kBlend = 1, kLit = 2 };
struct V1Use {               // a texture with its palette, as this list uses it
    std::uint8_t fmt = 0;    // 0 T4, 1 T8, 2 5551
    bool rgb = false;        // 16-bit texels: no colour bank, so the sprite type's first priority
    std::uint16_t size = 0;  // the chip's word for tw x th
    const void* tex = nullptr;
    std::uint16_t* clut = nullptr;
    std::uint16_t tw = 0, th = 0, stride = 0;  // width (= row stride, power of two), height (power of two)
    std::uint16_t clut_n = 0;
    struct V1Slot *texture = nullptr, *palette = nullptr;  // where the two are kept (v1_still)
};
struct V1Clip {
    int c[4];
};  // dots, inclusive
struct V1Tex {
    void* ptr;
    int tw, th, stride;
};
constexpr std::size_t kV1Words = 320u << 10, kV1Arena = 2u << 20;
alignas(64) static std::uint32_t g_v1v[kV1Words];
static std::vector<V1Clip> g_v1clips;
static std::vector<V1Use> g_v1uses;
constexpr int kV1Cmds = 4096;
alignas(64) static V1Cmd g_v1cmds[kV1Cmds];
static int g_v1ncmds = 0;
// How the corners were brought to the screen when the list was built (the display's size and the lines left out, as
// last drawn).
static float g_v1_fx = 480.0f / 352.0f, g_v1_fy = 272.0f / 224.0f, g_v1_top = 0.0f;
alignas(64) static std::uint8_t g_v1arena[kV1Arena];  // converted textures, kept while their VRAM is unwritten
constexpr std::size_t kV1Frame = 512u << 10;
alignas(64) static std::uint8_t g_v1frame[kV1Frame];  // this list's CLUTs, and the textures that cannot be kept
static bool g_v1_flush = false;                       // the kept arena or table is full: start over at the next list
struct V1Region {  // words that go through CRAM (palettes, 16-bit texels): as the VDP1 has them, and as the GE takes
                   // them
    const std::uint16_t* raw;
    std::uint16_t* dst;
    int n;
    bool day;  // in daylight colours (sprite555)
};
static struct {
    std::vector<V1Region> regions;
    std::size_t nw = 0, used = 0, frame_used = 0;
    std::uint32_t colours = 0;  // the g_colour_gen the regions were last converted for (0: not yet)
    bool valid = false, recolour = false;
    bool tinted = false;  // flat colours in the corners
    std::uint32_t ready = 0,
                  colour_gen = 0;  // the list (g_cgen) whose palettes were brought up to date last, to these colours
    bool rgb = false;              // some textures have colours of their own
    std::uint32_t seen[2][8] =
        {};  // the high bytes of V1Cmd::flat among the textured commands and the others, a bit each
} g_v1;
alignas(4) static std::uint16_t g_v1raw[192u << 10];  // the regions' raw words
static std::size_t g_v1raw_n = 0;
static std::uint16_t* v1_raw(int n) {
    if (g_v1raw_n + std::size_t(n) > sizeof g_v1raw / 2) return nullptr;
    std::uint16_t* const p = g_v1raw + g_v1raw_n;
    g_v1raw_n += std::size_t(n);
    return p;
}

// Per-frame lookup tables (open addressing, emptied by bumping the generation: no clear, no node allocations).
struct V1Slot {
    std::uint64_t key;
    std::uint32_t gen;
    std::uint32_t epoch;
    V1Tex t;
    std::uint16_t* clut;  // a palette: as it is drawn, then its raw VDP1 words
    std::uint32_t pass;
    std::uint32_t colours;  // the g_colour_gen a palette was last brought through CRAM with (0: not since it was read)
    std::uint32_t at;       // a palette read from VRAM: where (0: made of its command's colour)
    std::uint16_t n;
    bool day;  // in daylight colours (sprite555)
};
constexpr std::uint32_t kV1Slots = 4096;  // a frame has a few hundred distinct textures
static V1Slot g_tslots[kV1Slots], g_cslots[kV1Slots];
static std::uint32_t g_tgen = 1, g_cgen = 1, g_tcount = 0, g_ccount = 0;  // (g_tgen: of both tables; g_cgen: the list)
static std::vector<V1Slot*> g_v1cluts;                                    // the palettes this list uses
static V1Slot* v1_slot(V1Slot* tab, std::uint32_t gen, std::uint64_t key, bool& found, std::uint32_t& count) {
    std::uint32_t i = std::uint32_t((key * 0x9E3779B97F4A7C15ull) >> 52) & (kV1Slots - 1);
    for (std::uint32_t n = 0; n < kV1Slots; ++n, i = (i + 1) & (kV1Slots - 1)) {
        V1Slot& sl = tab[i];
        if (sl.gen != gen) {
            if (count >= kV1Slots * 3 / 4) return nullptr;
            found = false, sl.gen = gen, sl.key = key, ++count;
            return &sl;
        }
        if (sl.key == key) {
            found = true;
            return &sl;
        }
    }
    return nullptr;
}

static int v1_pow2(int v, int lo) {
    int p = lo;
    while (p < v) p <<= 1;
    return p;
}
static void* v1_alloc(std::size_t bytes) {  // for this list only
    const std::size_t at = (g_v1.frame_used + 63u) & ~std::size_t(63);
    if (at + bytes > kV1Frame) return nullptr;
    g_v1.frame_used = at + bytes;
    return g_v1frame + at;
}
static void* v1_alloc_kept(std::size_t bytes) {  // (whole cache lines: each texture is written back on its own)
    const std::size_t at = (g_v1.used + 63u) & ~std::size_t(63);
    if (at + bytes > kV1Arena) return nullptr;
    g_v1.used = at + bytes;
    return g_v1arena + at;
}
// Written since the conversion in `epoch`? (sat::Memory::vdp1_written)
static bool v1_stale(std::uint32_t srca, std::uint32_t bytes, std::uint32_t epoch) {
    const auto& w = sat::g_mem_instance->vdp1_written;
    if (!bytes) return false;
    for (std::uint32_t b = srca >> 10; b <= (srca + bytes - 1) >> 10; ++b)
        if (w[b & 511u] >= epoch) return true;
    return false;
}
// 16-bit texels: words that need CRAM (not RGB) change with the palette, so such a texture is not kept.
static bool v1_all_rgb(const std::uint16_t* w, int n) {
    for (int i = 0; i < n; ++i)
        if (w[i] && !(w[i] & 0x8000u)) return false;
    return true;
}

// The words just written at `w` go through CRAM when the picture is drawn.
static void v1_region(std::uint16_t* w, int n, bool day = false) {
    std::uint16_t* const raw = v1_raw(n);
    if (raw) std::memcpy(raw, w, std::size_t(n) * 2u), g_v1.regions.push_back({raw, w, n, day});
}
static bool v1_texture_impl(const Vdp1Prim& p, const std::uint8_t* vram, V1Use& c, bool day) {
    const std::uint32_t mode = (p.pmod >> 3) & 7u;
    const bool spd = (p.pmod >> 6) & 1u, ecd = (p.pmod >> 7) & 1u;
    const int tw = int(p.tex_w), th = int(p.tex_h);
    const int fmt = mode <= 1u ? 0 : mode <= 4u ? 1 : 2;
    const std::uint64_t tkey = (std::uint64_t(p.srca) << 32) | (std::uint64_t(tw) << 20) | (std::uint64_t(th) << 8) |
                               std::uint64_t(fmt) |
                               (fmt == 2 ? (std::uint64_t(spd) << 4 | std::uint64_t(ecd) << 5) : 0u);
    bool tfound = false;
    V1Slot* const tsl = v1_slot(g_tslots, g_tgen, tkey, tfound, g_tcount);
    if (!tsl) return g_v1_flush = true, false;
    const std::uint32_t now = sat::g_mem_instance->vdp1_epoch;
    const std::uint32_t src_n = std::uint32_t(tw * th) * (fmt == 2 ? 2u : 1u) / (fmt == 0 ? 2u : 1u);
    if (!tfound) tsl->t = V1Tex{}, tsl->epoch = 0;
    if (!(tfound && tsl->pass == now) && (tsl->epoch == 0 || v1_stale(p.srca, src_n, tsl->epoch))) {
        V1Tex t{};
        const int hp = v1_pow2(th, 8);
        t.th = hp, t.tw = t.stride = v1_pow2(tw, fmt == 0 ? 32 : fmt == 1 ? 16 : 8);
        const std::size_t bytes = fmt == 0   ? std::size_t(t.stride / 2) * hp
                                  : fmt == 1 ? std::size_t(t.stride) * hp
                                             : std::size_t(t.stride) * hp * 2u;
        // The slot's own kept block again when it has one (one key, one size), else a new one, else this list's arena.
        const auto kept = [](const void* q) {
            return q >= static_cast<const void*>(g_v1arena) && q < static_cast<const void*>(g_v1arena + kV1Arena);
        };
        t.ptr = kept(tsl->t.ptr) ? tsl->t.ptr : v1_alloc_kept(bytes);
        if (!t.ptr) g_v1_flush = true, t.ptr = v1_alloc(bytes);
        bool keep = kept(t.ptr);
        if (t.ptr) {
            auto* d = static_cast<std::uint8_t*>(t.ptr);
            const std::size_t src_bytes = fmt == 0   ? std::size_t(tw / 2) * std::size_t(th)
                                          : fmt == 1 ? std::size_t(tw) * std::size_t(th)
                                                     : std::size_t(tw) * std::size_t(th) * 2u;
            const std::uint32_t sa = p.srca & 0x7ffffu;
            const bool fast =
                sa + src_bytes <= 0x80000u && (fmt != 2 || !(sa & 1u));  // no wrap of the 512 KB VRAM: plain pointers
            const std::uint8_t* const sp = vram + sa;
            if (fast && fmt == 0) {  // four bytes at a time
                const int nb = tw / 2;
                for (int r = 0; r < th; ++r) {
                    const std::uint8_t* sr = sp + r * nb;
                    std::uint8_t* dr = d + r * (t.stride / 2);
                    int j = 0;
                    for (; j + 4 <= nb; j += 4) {
                        std::uint32_t x;
                        std::memcpy(&x, sr + j, 4);
                        x = ((x >> 4) & 0x0f0f0f0fu) | ((x << 4) & 0xf0f0f0f0u);
                        std::memcpy(dr + j, &x, 4);
                    }
                    for (; j < nb; ++j) dr[j] = std::uint8_t((sr[j] >> 4) | (sr[j] << 4));
                }
            } else if (fast && fmt == 1) {
                for (int r = 0; r < th; ++r) std::memcpy(d + r * t.stride, sp + r * tw, std::size_t(tw));
            } else if (fast) {  // 16-bit: big endian words
                auto* w = static_cast<std::uint16_t*>(t.ptr);
                std::memset(w, 0, bytes);
                for (int r = 0; r < th; ++r) {
                    const std::uint8_t* sr = sp + r * tw * 2;
                    std::uint16_t* dr = w + r * t.stride;
                    for (int j = 0; j < tw; ++j) {
                        const std::uint32_t v = (std::uint32_t(sr[2 * j]) << 8) | sr[2 * j + 1];
                        const bool ok = !((v == 0x7fffu && !ecd) || ((v & 0x8000u) == 0u && !spd));
                        dr[j] = ok ? std::uint16_t(v) : std::uint16_t(0);
                    }
                }
                if (g_psp_time || !v1_all_rgb(w, th * t.stride)) keep = false, v1_region(w, th * t.stride);
            } else if (fmt == 0) {  // Saturn: high nibble first; the GE: low nibble first
                for (int r = 0; r < th; ++r)
                    for (int j = 0; j < tw / 2; ++j) {
                        const std::uint32_t b = vr8(vram, p.srca + std::uint32_t(r * (tw / 2) + j));
                        d[r * (t.stride / 2) + j] = std::uint8_t((b >> 4) | (b << 4));
                    }
            } else if (fmt == 1) {
                for (int r = 0; r < th; ++r)
                    for (int j = 0; j < tw; ++j)
                        d[r * t.stride + j] = std::uint8_t(vr8(vram, p.srca + std::uint32_t(r * tw + j)));
            } else {
                auto* w = static_cast<std::uint16_t*>(t.ptr);
                std::memset(w, 0, bytes);
                for (int r = 0; r < th; ++r)
                    for (int j = 0; j < tw; ++j) {
                        const std::uint32_t v = vr16(vram, p.srca + std::uint32_t(r * tw + j) * 2u);
                        const bool ok = !((v == 0x7fffu && !ecd) || ((v & 0x8000u) == 0u && !spd));
                        w[r * t.stride + j] = ok ? std::uint16_t(v) : std::uint16_t(0);
                    }
                if (g_psp_time || !v1_all_rgb(w, th * t.stride)) keep = false, v1_region(w, th * t.stride);
            }
        }
        if (t.ptr && kept(t.ptr) && keep) sceKernelDcacheWritebackRange(t.ptr, unsigned(bytes));  // (the rest: v1_draw)
        tsl->t = t, tsl->epoch = keep ? now : 0;  // (0: converted again at the next list)
        tsl->pass = now;
    }
    if (!tsl->t.ptr) return false;
    c.tex = tsl->t.ptr, c.tw = tsl->t.tw, c.th = tsl->t.th, c.stride = tsl->t.stride,
    c.size = std::uint16_t(__builtin_ctz(unsigned(c.th)) << 8 | __builtin_ctz(unsigned(c.tw))),
    c.fmt = std::uint8_t(fmt);
    c.rgb = fmt == 2;
    c.texture = tsl, c.palette = nullptr;
    if (fmt == 2) return true;
    const int n = fmt == 0 ? 16 : 256;
    const std::uint64_t ckey = (std::uint64_t(p.colr) << 8) | (mode << 2) | (std::uint64_t(spd) << 1) |
                               std::uint64_t(ecd) | std::uint64_t(day) << 40;
    bool cfound = false;
    V1Slot* const csl = v1_slot(g_cslots, g_tgen, ckey, cfound, g_ccount);
    if (!csl) return g_v1_flush = true, false;
    const std::uint32_t lut = fmt == 0 && mode == 1u ? p.colr * 8u & 0x7ffffu : 0u;
    if (!cfound)
        csl->clut = static_cast<std::uint16_t*>(v1_alloc_kept(std::size_t(n) * 4u)), csl->epoch = 0, csl->pass = 0;
    if (!csl->clut) return g_v1_flush = true, false;
    if (csl->epoch == 0 || (lut && v1_stale(lut, 32, csl->epoch))) {
        std::uint16_t* const e = csl->clut + n;
        const std::uint32_t mask = mode == 2u ? 0x3fu : mode == 3u ? 0x7fu : 0xffu;
        for (int d = 0; d < n; ++d) {
            std::uint32_t w;
            if (fmt == 0)
                w = mode == 0u ? ((p.colr & 0xfff0u) | std::uint32_t(d))
                               : vr16(vram, p.colr * 8u + std::uint32_t(d) * 2u);
            else
                w = (p.colr & ~mask & 0xffffu) | (std::uint32_t(d) & mask);
            const bool hide = (d == 0 && !spd) || (d == n - 1 && !ecd);
            e[d] = hide ? std::uint16_t(0) : std::uint16_t(w);
        }
        csl->epoch = now, csl->colours = 0, csl->at = lut, csl->n = std::uint16_t(n), csl->day = day;
    }
    if (csl->pass != g_cgen) csl->pass = g_cgen, g_v1cluts.push_back(csl);
    c.palette = csl;
    c.clut = csl->clut, c.clut_n = std::uint16_t(n);
    return true;
}

// The texture and palette of a command. Neighbours in the list mostly share them: the last ones by their words, before
// the tables.
struct V1Memo {
    std::uint32_t a, b, pass;
    int use;
};
static V1Memo g_v1memo[256];
static inline void v1_note(const V1Cmd& c) {  // a command is whole
    if (c.kind == 0 && g_v1uses[c.tex].rgb)
        g_v1.rgb = true;
    else
        g_v1.seen[c.kind != 0][c.flat >> 13] |= 1u << (c.flat >> 8 & 31u);
}
static int v1_texture(std::uint32_t pmod, std::uint32_t colr, std::uint32_t srca, std::uint32_t size,
                      const std::uint8_t* vram, bool day = false) {  // -1: none
    const std::uint32_t a = srca | size << 16, b = colr | (pmod & 0xf8u) << 16 | std::uint32_t(day) << 24;
    V1Memo& m = g_v1memo[(srca ^ srca >> 7 ^ colr >> 4 ^ size) & 255u];
    if (m.pass == g_cgen && m.a == a && m.b == b) return m.use;
    ++g_v1_ntex;
    Vdp1Prim p{};
    p.pmod = pmod, p.colr = colr, p.srca = srca * 8u, p.tex_w = ((size >> 8) & 0x3fu) * 8u, p.tex_h = size & 0xffu;
    V1Use t;
    const bool ok = p.tex_w && p.tex_h && v1_texture_impl(p, vram, t, day);
    m.a = a, m.b = b, m.pass = g_cgen, m.use = ok ? int(g_v1uses.size()) : -1;
    if (ok) g_v1uses.push_back(t);
    return m.use;
}

// Two big-endian words of a command at once: the lower half is the first.
static inline std::uint32_t v1_pair(const std::uint8_t* p) {
    std::uint32_t w;
    std::memcpy(&w, __builtin_assume_aligned(p, 4), 4);
#ifdef __mips__
    __asm__("wsbh %0, %0" : "+r"(w));
    return w;
#else
    return ((w & 0x00ff00ffu) << 8) | ((w >> 8) & 0x00ff00ffu);
#endif
}
static inline int v1_abs(int v) { return v < 0 ? -v : v; }

// A quad A B C D of the list: the VDP1 draws lines from its left edge A-D to its right edge B-C. As a strip of slices
// between the two: as many as keep every dot of the texture within a dot or so of its place (a parallelogram needs
// one).
struct V1Pen {              // what every command needs, close together
    std::uint32_t* w;       // the next corner's words
    float fx, fy, oy;       // dots to the screen's
    int clip[2][4], at[2];  // the clips now, by "inside the user's", and their places in g_v1clips (-1: to be made)
};
static void v1_quad(V1Pen& pen, V1Cmd& c, const int (&q)[8], unsigned flip, int tex_w, int tex_h, std::uint32_t fade) {
    const int ex = (q[2] - q[0]) - (q[4] - q[6]), ey = (q[3] - q[1]) - (q[5] - q[7]);
    const int dev = std::max(v1_abs(ex), v1_abs(ey));
    const int steps = std::max(std::max(v1_abs(q[6] - q[0]), v1_abs(q[7] - q[1])),
                               std::max(v1_abs(q[4] - q[2]), v1_abs(q[5] - q[3])));
    int S = steps == 0 ? 0 : dev <= 3 ? 1 : std::min((dev + 2) / 3, steps <= 2 ? steps : std::clamp(steps / 4, 2, 9));
    static constexpr float kInv[13] = {0,        1,        1.0f / 2, 1.0f / 3,  1.0f / 4,  1.0f / 5, 1.0f / 6,
                                       1.0f / 7, 1.0f / 8, 1.0f / 9, 1.0f / 10, 1.0f / 11, 1.0f / 12};
    const float inv = kInv[S], fx = pen.fx, fy = pen.fy, oy = pen.oy;
    float lx = (float(q[0]) + 0.5f) * fx, ly = (float(q[1]) + oy) * fy, rx = (float(q[2]) + 0.5f) * fx,
          ry = (float(q[3]) + oy) * fy;
    const float ix = fx * inv, iy = fy * inv;
    const float dlx = float(q[6] - q[0]) * ix, dly = float(q[7] - q[1]) * iy, drx = float(q[4] - q[2]) * ix,
                dry = float(q[5] - q[3]) * iy;
    float ul = 0, ur = 0, v = 0, dul = 0, dur = 0, dv = 0;
    if (c.kind == 0) {  // half a texel's share of a dot in from the edges, at the first and the last line
        const float n0 = float(std::max(v1_abs(q[2] - q[0]), v1_abs(q[3] - q[1])) + 1),
                    n1 = float(std::max(v1_abs(q[4] - q[6]), v1_abs(q[5] - q[7])) + 1), ns = float(steps + 1);
        const float n01 = n0 * n1, r = 1.0f / (n01 * ns), tw = float(tex_w),
                    th = float(tex_h);  // (one division for the three)
        const float h = 0.5f * tw * r * ns, h0 = h * n1, h1 = h * n0, hv = 0.5f * th * r * n01;
        ul = h0, ur = tw - h0, dul = (h1 - h0) * inv, dur = -dul;
        if (flip & 1u) std::swap(ul, ur), std::swap(dul, dur);
        v = hv, dv = (th - hv - hv) * inv;
        if (flip & 2u) v = th - v, dv = -dv;
    }
    std::uint32_t* w = pen.w;
    const auto put = [&w](float f) { std::memcpy(w++, &f, 4); };
    c.first = std::uint32_t(w - g_v1v), c.fade = fade ? kBlend : 0, c.count = std::uint16_t(S == 0 ? 2 : 2 * S + 2),
    c.lines = S == 0, c.words = std::uint8_t((c.kind == 0 ? 2 : 0) + (fade ? 1 : 0) + 3);
    if (!fade) {
        if (c.kind == 0)
            for (int k = S; k >= 0; --k) {
                put(ul), put(v), put(lx), put(ly), put(0.0f), put(ur), put(v), put(rx), put(ry), put(0.0f);
                ul += dul, ur += dur, v += dv, lx += dlx, ly += dly, rx += drx, ry += dry;
            }
        else
            for (int k = S; k >= 0; --k) {
                put(lx), put(ly), put(0.0f), put(rx), put(ry), put(0.0f);
                lx += dlx, ly += dly, rx += drx, ry += dry;
            }
    } else {
        const std::uint32_t col = c.kind == 0 ? 0xffffffu : 0;  // (a flat one's colour: when it is drawn)
        const float fa = float((fade >> 15) & 31u) * (255.0f / 31.0f),
                    fb = float((fade >> 10) & 31u) * (255.0f / 31.0f);
        const float da = (float((fade >> 0) & 31u) * (255.0f / 31.0f) - fa) * inv,
                    db = (float((fade >> 5) & 31u) * (255.0f / 31.0f) - fb) * inv;
        for (int k = 0; k <= S; ++k) {
            const std::uint32_t cl = std::uint32_t(fa + da * float(k) + 0.01f) << 24 | col,
                                cr = std::uint32_t(fb + db * float(k) + 0.01f) << 24 | col;
            if (c.kind == 0) put(ul), put(v);
            *w++ = cl, put(lx), put(ly), put(0.0f);
            if (c.kind == 0) put(ur), put(v);
            *w++ = cr, put(rx), put(ry), put(0.0f);
            ul += dul, ur += dur, v += dv, lx += dlx, ly += dly, rx += drx, ry += dry;
        }
    }
    pen.w = w;
}

// ---- The cars' lights (lights.h) ----
static std::vector<std::uint32_t>
    g_v1lit;  // the lit flat polygons' corner colours before their own colour (V1Cmd::tex: the first)
static int tone_now() { return g_psp_time == 3 && lights::g_on && lights::g_own_lit ? 4 : g_psp_time; }
static struct {
    lights::Inverse car;  // the player's: its lamps light what they reach
    bool on = false;
#if SUPRA_GLOW
    lights::Glow glow;  // `car` for the vector unit
#endif
} g_lit;
static void lit_begin() {
    namespace L = lights;
    g_v1lit.clear();
    g_lit.on = L::g_on && g_psp_time && L::g_cars;
    if (!g_lit.on) return;
    for (int k = 0; k < 3; ++k) L::g_hour[k] = std::min(1.0f, float(kTone[tone_now()].gain[k]) * (1.0f / 64.0f));
    g_lit.on = false;  // (some instrument or a menu's car: no lamps)
    for (int i = 0; i < L::g_cars; ++i)
        if (L::g_car[i].own && !L::g_car[i].mirror) g_lit.car.of(L::g_car[i]), g_lit.on = true;
#if SUPRA_GLOW
    if (g_lit.on && L::glow_vec()) g_lit.glow.of(g_lit.car);
#endif
}

// A small polygon with the light at its four corners.
static void v1_lit_small(V1Pen& pen, V1Cmd& c, const int (&q)[8], unsigned flip, int tex_w, int tex_h,
                         const std::uint32_t (&light)[4]) {
    std::uint32_t* w = pen.w;
    c.first = std::uint32_t(w - g_v1v), c.fade = kLit, c.lines = false, c.count = 4;
    float u[4] = {}, v[4] = {};
    if (c.kind == 0) {
        c.words = 6;
        const float n0 = float(std::max(v1_abs(q[2] - q[0]), v1_abs(q[3] - q[1])) + 1),
                    n1 = float(std::max(v1_abs(q[4] - q[6]), v1_abs(q[5] - q[7])) + 1);
        const float ns = float(std::max(std::max(v1_abs(q[6] - q[0]), v1_abs(q[7] - q[1])),
                                        std::max(v1_abs(q[4] - q[2]), v1_abs(q[5] - q[3]))) +
                               1);
        const float n01 = n0 * n1, r = 0.5f / (n01 * ns), tw = float(tex_w),
                    th = float(tex_h);  // (one division for the three)
        const float h0 = tw * r * ns * n1, h1 = tw * r * ns * n0, hv = th * r * n01;
        u[0] = h0, u[1] = tw - h0, u[2] = tw - h1, u[3] = h1, v[0] = v[1] = hv, v[2] = v[3] = th - hv;
        if (flip & 1u) std::swap(u[0], u[1]), std::swap(u[2], u[3]);
        if (flip & 2u) std::swap(v[0], v[2]), std::swap(v[1], v[3]);
    } else
        c.words = 4, c.tex = std::uint16_t(g_v1lit.size());
    const auto put = [&w](float f) { std::memcpy(w++, &f, 4); };
    for (const int k : {0, 1, 3, 2}) {
        const std::uint32_t col = light[k] | 0xff000000u;
        if (c.kind == 0)
            put(u[k]), put(v[k]);
        else
            g_v1lit.push_back(col);
        *w++ = col, put((float(q[2 * k]) + 0.5f) * pen.fx), put((float(q[2 * k + 1]) + pen.oy) * pen.fy), put(0.0f);
    }
    pen.w = w;
}

// A polygon in reach of a lamp as a grid whose corners carry the light that falls there. False, with nothing made: none
// does.
static bool v1_lit(V1Pen& pen, V1Cmd& c, const int (&q)[8], unsigned flip, int tex_w, int tex_h, std::uint32_t fade,
                   const lights::Plane& pl, int ox, int oy) {
    namespace L = lights;
    const float qx[4] = {float(q[0] - ox), float(q[2] - ox), float(q[4] - ox), float(q[6] - ox)};
    const float qy[4] = {float(q[1] - oy), float(q[3] - oy), float(q[5] - oy), float(q[7] - oy)};
    // A dot's place for the camera is (x rx, y ry, 1) z with 1/z = a x + b y + c; a car's place of it is linear in x
    // and y too but for that z, so along a row it only takes sums.
    const float rx = L::g_side / L::g_focal[0], ry = -1.0f / L::g_focal[1];
    const L::Inverse& car = g_lit.car;
    float at[3], turn[3];
    const auto len = [&](int a, int b) { return std::max(std::fabs(qx[a] - qx[b]), std::fabs(qy[a] - qy[b])); };
    const int dev = std::max(v1_abs((q[2] - q[0]) - (q[4] - q[6])), v1_abs((q[3] - q[1]) - (q[5] - q[7])));
    static constexpr float kInv[8] = {0, 1, 1.0f / 2, 1.0f / 3, 1.0f / 4, 1.0f / 5, 1.0f / 6, 1.0f / 7};
    const int nx = std::clamp(1 + int(std::max(len(0, 1), len(3, 2)) * (1.0f / 34.0f)), 1, 7);
    const int ny = std::clamp(std::max(1 + int(std::max(len(0, 3), len(1, 2)) * (1.0f / 22.0f)), (dev + 1) / 7), 1, 7);
    struct Corner {
        std::uint32_t uv[2], colour, xy[2];
    };
    static Corner grid[8][8];
    const float sx = kInv[nx], sy = kInv[ny];
    float ul = 0, ur = 0, v = 0, dul = 0, dur = 0, dv = 0;  // the texture's places, as v1_quad has them
    if (c.kind == 0) {
        const float n0 = float(std::max(v1_abs(q[2] - q[0]), v1_abs(q[3] - q[1])) + 1),
                    n1 = float(std::max(v1_abs(q[4] - q[6]), v1_abs(q[5] - q[7])) + 1);
        const float ns = float(std::max(std::max(v1_abs(q[6] - q[0]), v1_abs(q[7] - q[1])),
                                        std::max(v1_abs(q[4] - q[2]), v1_abs(q[5] - q[3]))) +
                               1);
        const float n01 = n0 * n1, r = 0.5f / (n01 * ns), tw = float(tex_w), th = float(tex_h);
        const float h0 = tw * r * ns * n1, h1 = tw * r * ns * n0, hv = th * r * n01;
        ul = h0, ur = tw - h0, dul = (h1 - h0) * sy, dur = -dul;
        if (flip & 1u) std::swap(ul, ur), std::swap(dul, dur);
        v = hv, dv = (th - hv - hv) * sy;
        if (flip & 2u) v = th - v, dv = -dv;
    }
    const auto op = [fade](int k) { return fade ? float(fade >> (15 - 5 * k) & 31u) * (255.0f / 31.0f) : 255.0f; };
    const float o0 = op(0), o1 = op(1), o2 = op(2), o3 = op(3);
    const auto word = [](float f) {
        std::uint32_t w;
        std::memcpy(&w, &f, 4);
        return w;
    };
    float most = 0;
#if SUPRA_GLOW
    alignas(16) static float rows[8 * 2][8];  // what mv_glow_rows takes, a row's four or eight points at a time
    alignas(16) static std::uint32_t shine[8 * 8];
    const bool vec = L::g_glow > 0;
    const int fours = nx >> 2;  // more than one a row?
    float (*row)[8] = rows;
#else
    constexpr bool vec = false;
#endif
    for (int j = 0; j <= ny; ++j, ul += dul, ur += dur, v += dv) {
        const float t = float(j) * sy;
        float x = qx[0] + (qx[3] - qx[0]) * t, y = qy[0] + (qy[3] - qy[0]) * t;
        const float dx = (qx[1] + (qx[2] - qx[1]) * t - x) * sx, dy = (qy[1] + (qy[2] - qy[1]) * t - y) * sx;
        float iz = pl.a * x + pl.b * y + pl.c;
        const float diz = pl.a * dx + pl.b * dy;
        for (int e = 0; e < 3; ++e)
            at[e] = car.r[3 * e] * rx * x + car.r[3 * e + 1] * ry * y + car.r[3 * e + 2],
            turn[e] = car.r[3 * e] * rx * dx + car.r[3 * e + 1] * ry * dy;
        float X = (x + float(ox) + 0.5f) * pen.fx, Y = (y + float(oy) + pen.oy) * pen.fy, u = ul, o = 255.0f, dop = 0;
        const float dX = dx * pen.fx, dY = dy * pen.fy, du = (ur - ul) * sx;
        if (fade) o = o0 + (o3 - o0) * t, dop = (o1 + (o2 - o1) * t - o) * sx;
#if SUPRA_GLOW
        if (vec) {
            for (int f = 0; f <= fours; ++f, ++row) {
                float* const r = *row;
                r[0] = at[0], r[1] = at[1], r[2] = at[2], r[3] = iz, r[4] = turn[0], r[5] = turn[1], r[6] = turn[2],
                r[7] = diz;
                if (fours) at[0] += 4 * turn[0], at[1] += 4 * turn[1], at[2] += 4 * turn[2], iz += 4 * diz;
            }
            for (int i = 0; i <= nx; ++i) {
                grid[j][i] = {{word(u), word(v)}, std::uint32_t(o + 0.01f) << 24, {word(X), word(Y)}};
                X += dX, Y += dY, u += du, o += dop;
            }
            continue;
        }
#endif
        for (int i = 0; i <= nx; ++i) {
            const float z = iz > 1.0f / 160.0f ? 1.0f / iz : 160.0f;
            L::Rgb light;
            L::light_at(at[0] * z + car.t[0], at[1] * z + car.t[1], at[2] * z + car.t[2], car.brake, car.lit, light);
            at[0] += turn[0], at[1] += turn[1], at[2] += turn[2];
            most = std::max(most, light.r);
            grid[j][i] = {
                {word(u), word(v)}, L::light_word(light) | std::uint32_t(o + 0.01f) << 24, {word(X), word(Y)}};
            iz += diz, X += dX, Y += dY, u += du, o += dop;
        }
    }
#if SUPRA_GLOW
    if (vec) {
        mv_glow_rows(rows[0], shine, int(row - rows), g_lit.glow.k);
        std::uint32_t any = 0;
        for (int j = 0; j <= ny; ++j)
            for (int i = 0; i <= nx; ++i) {
                const std::uint32_t w = shine[(j << (fours ? 3 : 2)) + i];
                any |= w ^ g_lit.glow.dark, grid[j][i].colour |= w;
            }
        if (!any) return false;
    }
#endif
    if (!vec && most < L::kLeast) return false;
    std::uint32_t* w = pen.w;
    c.first = std::uint32_t(w - g_v1v), c.fade = std::uint8_t(kLit | (fade ? kBlend : 0)), c.lines = false;
    c.words = std::uint8_t(c.kind == 0 ? 6 : 4), c.count = std::uint16_t(nx * 2 * (ny + 1) + 2 * (nx - 1));
    if (c.kind) c.tex = std::uint16_t(g_v1lit.size());
    const bool flat = c.kind != 0;
    const auto corner = [&w, flat](const Corner& k) {
        if (flat)
            g_v1lit.push_back(k.colour);
        else
            *w++ = k.uv[0], *w++ = k.uv[1];
        *w++ = k.colour, *w++ = k.xy[0], *w++ = k.xy[1], *w++ = 0;
    };
    for (int i = 0; i < nx; ++i) {  // column by column, joined by corners that enclose nothing
        if (i) corner(grid[ny][i]), corner(grid[0][i]);
        for (int j = 0; j <= ny; ++j) corner(grid[j][i]), corner(grid[j][i + 1]);
    }
    pen.w = w;
    return true;
}

// The glows of a car's lamps, after its last polygon: added to what is there.
static void v1_glows(V1Pen& pen, int& ncmds, const lights::Car& car, const V1Cmd& last, int ox, int oy) {
    namespace L = lights;
    const float* const m = car.m;
    const auto glow = [&](float x, float y, float z, float size, float r, float g, float b) {
        const float X = m[0] * x + m[1] * y + m[2] * z + m[3], Y = m[4] * x + m[5] * y + m[6] * z + m[7],
                    Z = m[8] * x + m[9] * y + m[10] * z + m[11];
        if (Z < 0.7f || ncmds + 1 >= kV1Cmds) return;
        const float i = 1.0f / Z, sx = X * i * car.focal[0] * car.side + float(ox),
                    sy = -Y * i * car.focal[1] + float(oy);
        const float rx = std::max(1.3f, size * i * car.focal[0]), ry = std::max(1.3f, size * i * car.focal[1]);
        if (sx < -60 || sx > 412 || sy < -60 || sy > 284) return;
        const auto ch = [](float v) { return std::uint32_t(std::clamp(v, 0.0f, 255.0f)); };
        V1Cmd& c = g_v1cmds[ncmds++];
        c = last;  // (its clip and its level)
        c.kind = 3, c.lines = 0, c.fade = kBlend, c.words = 6, c.count = 2, c.effect = 0, c.tex = 0,
        c.first = std::uint32_t(pen.w - g_v1v), v1_note(c);
        for (int k = 0; k < 2; ++k) {
            const float e = k ? 1.0f : -1.0f, v[2] = {k ? 32.0f : 0.0f, k ? 32.0f : 0.0f},
                        p[3] = {(sx + rx * e) * pen.fx, (sy + ry * e + pen.oy - 0.5f) * pen.fy, 0};
            std::memcpy(pen.w, v, 8), pen.w[2] = 0xff000000u | ch(r) | ch(g) << 8 | ch(b) << 16,
                                      std::memcpy(pen.w + 3, p, 12), pen.w += 6;
        }
    };
    // How far the car's back, or its front, looks towards the camera.
    const float d = std::sqrt(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]),
                s = std::sqrt(m[2] * m[2] + m[6] * m[6] + m[10] * m[10]);
    if (d < 0.5f || s <= 0) return;
    const float back =
        (m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / (d * s);  // 1: right behind it, -1: right before it
    if (back > 0.05f) {
        const float k = std::min(1.0f, back * 1.5f), b = car.brake, base = car.lit ? 0.62f : 0.0f;
        if (base + b < 0.05f) return;
        for (const float x : {-L::kTailX, L::kTailX}) {
            glow(x, L::kTailY, L::kTail - 0.04f, 0.42f + 0.22f * b, 118 * k * (base + b), 12 * k * (base + b),
                 6 * k * std::min(1.0f, base + b));
            glow(x, L::kTailY, L::kTail - 0.04f, 0.15f + 0.05f * b, 190 * k * std::min(1.1f, base + b),
                 60 * k * (0.55f * base + 0.9f * b), 34 * k * (0.55f * base + 0.9f * b));
        }
    } else if (back < -0.05f && car.lit) {
        const float k = std::min(1.0f, -back * 1.5f), dazzle = std::max(0.0f, -back - 0.8f) * 5.0f;
        for (const float x : {-L::kHeadX, L::kHeadX}) {
            glow(x, L::kHeadY, L::kNose + 0.04f, 0.9f + 0.9f * dazzle, 96 * k, 88 * k, 66 * k);
            glow(x, L::kHeadY, L::kNose + 0.04f, 0.2f, 235 * k, 228 * k, 200 * k);
        }
    }
}

// The light of a rival's headlamps on the road before it, from its first polygon on under all that comes: the beams as
// light_at has them, as a picture on the ground (pool_texture). To find each polygon's light for each rival would cost
// more than a PSP has when the cars are close together.
constexpr float kPoolTo[] = {0.1f, 2.0f, 5.0f, 9.5f, 16.0f, 26.0f};  // metres from the nose
static float pool_wide(float d) { return 1.7f + 0.33f * d; }
static void v1_pool(V1Pen& pen, int& ncmds, const lights::Car& car, std::uint16_t clip, std::uint32_t colr, int ox,
                    int oy) {
    namespace L = lights;
    if (!car.lit || car.own || car.mirror || car.m[11] > 70.0f) return;
    constexpr int kRows = int(sizeof kPoolTo / sizeof kPoolTo[0]);
    const float* const m = car.m;
    struct P {
        float u, v, x, y;
    } p[kRows][3];
    int n = 0;
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (int j = 0; j < kRows; ++j) {
        const float d = kPoolTo[j], z = L::kNose + d, w = pool_wide(d);
        bool ok = true;
        for (int i = 0; i < 3 && ok; ++i) {
            const float x = w * float(i - 1), y = L::kGround;
            const float X = m[0] * x + m[1] * y + m[2] * z + m[3], Y = m[4] * x + m[5] * y + m[6] * z + m[7],
                        Z = m[8] * x + m[9] * y + m[10] * z + m[11];
            if (!(ok = Z > 1.5f)) break;
            const float k = 1.0f / Z, sx = X * k * car.focal[0] * car.side + float(ox),
                        sy = -Y * k * car.focal[1] + float(oy);
            p[n][i] = {float(i) * 16.0f, std::sqrt(d * (1.0f / kPoolTo[kRows - 1])) * 32.0f, (sx + 0.5f) * pen.fx,
                       (sy + pen.oy) * pen.fy};
            x0 = std::min(x0, sx), x1 = std::max(x1, sx), y0 = std::min(y0, sy), y1 = std::max(y1, sy);
        }
        if (ok)
            ++n;
        else if (n)
            break;
    }
    if (n < 2 || x1 < 0 || x0 > 352 || y1 < 0 || y0 > 224 || x0 < -900 || x1 > 1300 || y1 > 900) return;
    V1Cmd& c = g_v1cmds[ncmds++];
    c = {};
    c.kind = 4, c.fade = kBlend, c.words = 5, c.count = std::uint16_t(4 * n + 2), c.clip = clip,
    c.flat = std::uint16_t(colr), c.first = std::uint32_t(pen.w - g_v1v), v1_note(c);
    const auto put = [&pen](const P& q) { std::memcpy(pen.w, &q, 16), pen.w[4] = 0, pen.w += 5; };
    for (int i = 0; i < 2; ++i) {
        if (i) put(p[n - 1][1]), put(p[0][1]);  // (joined by corners that enclose nothing)
        for (int j = 0; j < n; ++j) put(p[j][i]), put(p[j][i + 1]);
    }
}
static const void* pool_texture() {  // 32 x 32: across the beams' width, and along by the root of the way
    alignas(16) static std::uint32_t t[32 * 32];
    static bool made = false;
    if (!made) {
        made = true;
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                const float s = (float(y) + 0.5f) / 32.0f, d = s * s * kPoolTo[sizeof kPoolTo / sizeof kPoolTo[0] - 1];
                lights::Rgb o;
                lights::light_at((float(x) - 15.5f) / 16.0f * pool_wide(d), lights::kGround, lights::kNose + d, 0, true,
                                 o);
                const float edge = std::min(1.0f, (1.0f - s) * 4.0f);  // (nothing left at its far end)
                const auto ch = [&](float v) { return std::uint32_t(std::min(1.0f, v * edge * 0.8f) * 255.0f); };
                t[y * 32 + x] = 0xff000000u | ch(o.r) | ch(o.g) << 8 | ch(o.b) << 16;
            }
        sceKernelDcacheWritebackRange(t, sizeof t);
    }
    return t;
}

// The distance fade of a command (fade_tag.h), 0 none.
static inline std::uint32_t fade_of(std::uint32_t command, const std::uint8_t* cmd) { return fade_get(command, cmd); }

// The quads that need one slice, nearly all of the race's: v1_quad's corners without its loop. False: it needs more (or
// none).
struct V1Fast {
    float cx, cy, fx, fy;       // dots to the screen's: x fx + cx, y fy + cy
    float half[1024];           // 0.5 / (n + 1)
    std::uint32_t opacity[32];  // a fade's 5 bits as a corner's colour
};
static V1Fast g_v1fast;
static inline int v1_max(int a, int b) { return a > b ? a : b; }
static inline bool v1_quad_fast(V1Pen& pen, V1Cmd& c, const std::int16_t (&q)[8], unsigned flip, int tex_w, int tex_h,
                                std::uint32_t fade) {
    const int ax = q[0], ay = q[1], bx = q[2], by = q[3], cx = q[4], cy = q[5], dx = q[6], dy = q[7];
    const int tx = bx - ax, ty = by - ay, ux = cx - dx, uy = cy - dy;  // the first line and the last
    if (v1_max(v1_abs(tx - ux), v1_abs(ty - uy)) > 3) return false;
    const unsigned steps =
        unsigned(v1_max(v1_max(v1_abs(dx - ax), v1_abs(dy - ay)), v1_max(v1_abs(cx - bx), v1_abs(cy - by))));
    if (steps == 0) return false;
    const V1Fast& k = g_v1fast;
    const float fx = k.fx, fy = k.fy, ox = k.cx, oy = k.cy;
    const float x0 = float(ax) * fx + ox, y0 = float(ay) * fy + oy, x1 = float(bx) * fx + ox, y1 = float(by) * fy + oy;
    const float x2 = float(dx) * fx + ox, y2 = float(dy) * fy + oy, x3 = float(cx) * fx + ox, y3 = float(cy) * fy + oy;
    std::uint32_t* const w = pen.w;
    float* const f = reinterpret_cast<float*>(w);
    c.first = std::uint32_t(w - g_v1v), c.count = 4, c.lines = 0, c.fade = fade ? kBlend : 0;
    if (c.kind == 0) {
        const unsigned n0 = unsigned(v1_max(v1_abs(tx), v1_abs(ty))), n1 = unsigned(v1_max(v1_abs(ux), v1_abs(uy)));
        const float tw = float(tex_w), th = float(tex_h);
        float a = tw * k.half[n0 & 1023u], b = tw * k.half[n1 & 1023u], v0 = th * k.half[steps & 1023u], v1 = th - v0;
        float a1 = tw - a, b1 = tw - b;
        if (flip & 1u) std::swap(a, a1), std::swap(b, b1);
        if (flip & 2u) std::swap(v0, v1);
        if (!fade) {
            c.words = 5, pen.w = w + 20;
            f[0] = a, f[1] = v0, f[2] = x0, f[3] = y0, w[4] = 0;
            f[5] = a1, f[6] = v0, f[7] = x1, f[8] = y1, w[9] = 0;
            f[10] = b, f[11] = v1, f[12] = x2, f[13] = y2, w[14] = 0;
            f[15] = b1, f[16] = v1, f[17] = x3, f[18] = y3, w[19] = 0;
            return true;
        }
        c.words = 6, pen.w = w + 24;
        f[0] = a, f[1] = v0, w[2] = k.opacity[fade >> 15 & 31u], f[3] = x0, f[4] = y0, w[5] = 0;
        f[6] = a1, f[7] = v0, w[8] = k.opacity[fade >> 10 & 31u], f[9] = x1, f[10] = y1, w[11] = 0;
        f[12] = b, f[13] = v1, w[14] = k.opacity[fade & 31u], f[15] = x2, f[16] = y2, w[17] = 0;
        f[18] = b1, f[19] = v1, w[20] = k.opacity[fade >> 5 & 31u], f[21] = x3, f[22] = y3, w[23] = 0;
        return true;
    }
    if (fade) return false;
    c.words = 3, pen.w = w + 12;
    f[0] = x0, f[1] = y0, w[2] = 0, f[3] = x1, f[4] = y1, w[5] = 0;
    f[6] = x2, f[7] = y2, w[8] = 0, f[9] = x3, f[10] = y3, w[11] = 0;
    return true;
}
static void v1_fast_begin(const V1Pen& pen, int local_x, int local_y) {
    V1Fast& k = g_v1fast;
    if (!k.half[0]) {
        for (int i = 0; i < 1024; ++i) k.half[i] = 0.5f / float(i + 1);
        for (int i = 0; i < 32; ++i)
            k.opacity[i] = std::uint32_t(float(i) * (255.0f / 31.0f) + 0.01f) << 24 | 0xffffffu;
    }
    k.fx = pen.fx, k.fy = pen.fy;
    k.cx = (float(local_x) + 0.5f) * pen.fx, k.cy = (float(local_y) + pen.oy) * pen.fy;
}

// A texture and palette of an earlier list, still good for this one?
static inline bool v1_still(const V1Use& u, std::uint32_t srca, std::uint32_t size) {
    V1Slot *const x = u.texture, *const c = u.palette;
    const std::uint32_t now = sat::g_mem_instance->vdp1_epoch;
    if (!x || x->epoch == 0 || x->t.ptr != u.tex) return false;
    if (x->pass != now) {
        const std::uint32_t dots = (size >> 8 & 0x3fu) * 8u * (size & 0xffu);
        if (v1_stale(srca * 8u, dots * (u.fmt == 2 ? 2u : 1u) / (u.fmt == 0 ? 2u : 1u), x->epoch)) return false;
        x->pass = now;
    }
    if (!c) return u.fmt == 2;
    if (c->pass != g_cgen) {
        if (c->at && v1_stale(c->at, 32, c->epoch)) return false;
        c->pass = g_cgen, g_v1cluts.push_back(c);
    }
    return true;
}
// The same by a polygon's words, with what the last list had for them: its index in g_v1uses, or -1.
struct alignas(64) V1Kept {
    std::uint32_t pass, tex, colr, gen;
    std::int32_t use;
    V1Use kept;
};
static V1Kept g_v1kept[1024];
static_assert(sizeof(V1Kept) == 64 || sizeof(void*) != 4);  // a line of the cache
// Where in the VDP1's memory (blocks of 1 KB) the textures and palettes of g_v1kept lie. When none of them was written
// since the last list, what that list used is good as it is.
static std::uint32_t g_v1blocks[16];
static bool g_v1quiet = false;
static void v1_quiet_begin(std::uint32_t last) {  // `last`: the last list's epoch
    g_v1quiet = false;
    if (g_v1.ready != g_cgen) return;  // (its palettes were never brought up to date)
    const std::uint32_t* const written = sat::g_mem_instance->vdp1_written.data();
    for (int w = 0; w < 16; ++w)
        for (std::uint32_t m = g_v1blocks[w]; m; m &= m - 1)
            if (written[w * 32 + __builtin_ctz(m)] >= last) return;
    g_v1quiet = true;
}
static void v1_block(std::uint32_t from, std::uint32_t bytes) {
    for (std::uint32_t b = from >> 10; b <= (from + bytes - 1) >> 10; ++b) g_v1blocks[b >> 5 & 15u] |= 1u << (b & 31u);
}
static inline int v1_use(std::uint32_t tex, std::uint32_t colr, std::uint32_t pmod, bool day,
                         const std::uint8_t* vram) {
    const std::uint32_t b = colr | (pmod & 0xf8u) << 16 | std::uint32_t(day) << 24;
    V1Kept& m = g_v1kept[(tex >> 2 ^ tex >> 13 ^ colr >> 4 ^ colr << 5) & 1023u];
    const bool same = m.tex == tex && m.colr == b;
    if (same && m.pass == g_cgen) return m.use;
    if (same && g_v1quiet && m.pass == g_cgen - 1 && m.use >= 0) {
        m.pass = g_cgen, m.use = std::int32_t(g_v1uses.size()), g_v1uses.push_back(m.kept);
        return m.use;
    }
    if (same && m.gen == g_tgen && m.use >= 0 && v1_still(m.kept, tex & 0xffffu, tex >> 16)) {
        m.use = std::int32_t(g_v1uses.size()), g_v1uses.push_back(m.kept);
    } else {
        m.tex = tex, m.colr = b, m.gen = g_tgen;
        m.use = v1_texture(pmod, colr, tex & 0xffffu, tex >> 16, vram, day);
        if (m.use >= 0) {
            m.kept = g_v1uses[std::size_t(m.use)];
            const std::uint32_t dots = (tex >> 24 & 0x3fu) * 8u * (tex >> 16 & 0xffu);
            v1_block((tex & 0xffffu) * 8u,
                     std::max<std::uint32_t>(1, dots * (m.kept.fmt == 2 ? 2u : 1u) / (m.kept.fmt == 0 ? 2u : 1u)));
            if (m.kept.palette && m.kept.palette->at) v1_block(m.kept.palette->at, 32);
        }
    }
    m.pass = g_cgen;
    return m.use;
}

// The command list, walked as gfx/vdp1_list.cpp walks it, straight into what the chip draws.
static void v1_list(const std::uint8_t* vram, std::uint16_t erase_word) {
    const std::uint64_t tb0 = sceKernelGetSystemTimeWide();
    psp_sync();  // the GE may still read last frame's vertices and arena
    g_v1_wait_us += sceKernelGetSystemTimeWide() - tb0;
    struct BuildTimer {
        std::uint64_t t0;
        ~BuildTimer() { g_v1_build_us += sceKernelGetSystemTimeWide() - t0; }
    } build_timer{tb0};
    if (g_v1_flush) std::memset(g_v1blocks, 0, sizeof g_v1blocks);
    v1_quiet_begin(sat::g_mem_instance->vdp1_epoch);
    g_v1ncmds = 0, g_v1.regions.clear(), ++g_cgen, g_v1clips.clear(), g_v1uses.clear(), g_v1cluts.clear();
    ++sat::g_mem_instance->vdp1_epoch;  // VRAM writes from here on are newer than this list's conversions
    if (g_v1_flush) g_v1_flush = false, ++g_tgen, g_tcount = 0, g_ccount = 0, g_v1.used = 0;
    g_v1.nw = 0, g_v1.frame_used = 0, g_v1.colours = 0, g_v1.recolour = true, g_v1.valid = true, g_v1raw_n = 0,
    g_v1.rgb = false;
    std::memset(g_v1.seen, 0, sizeof g_v1.seen);
    V1Pen pen{g_v1v, g_v1_fx, g_v1_fy, 0.5f - g_v1_top, {}, {-1, -1}};
    int ncmds = 0;
    bool tinted = false;  // some flat colours are in their corners (v1_ready)
    lit_begin();
    if (erase_word) {
        V1Cmd& c = g_v1cmds[ncmds++];
        c.kind = 2, c.flat = erase_word, c.clip = 0, c.tex = 0, c.effect = 0,
        g_v1clips.push_back({{0, 0, kVdp1FbWidth - 1, kVdp1FbHeight - 1}});
        v1_note(c);
        v1_quad(pen, c, {-1, -1, kVdp1FbWidth, -1, kVdp1FbWidth, kVdp1FbHeight, -1, kVdp1FbHeight}, 0, 0, 0, 0);
    }
    int sys[2] = {kVdp1FbWidth - 1, kVdp1FbHeight - 1}, user[4] = {0, 0, kVdp1FbWidth - 1, kVdp1FbHeight - 1};
    int local_x = 0, local_y = 0;            // (every list sets its own)
    const auto clip_of = [&](bool inside) {  // the clip's place in g_v1clips
        if (pen.at[inside] < 0) {
            V1Clip k{{0, 0, std::min(sys[0], kVdp1FbWidth - 1), std::min(sys[1], kVdp1FbHeight - 1)}};
            if (inside)
                k = {
                    {std::max(0, user[0]), std::max(0, user[1]), std::min(k.c[2], user[2]), std::min(k.c[3], user[3])}};
            pen.at[inside] = int(g_v1clips.size()), std::copy(k.c, k.c + 4, pen.clip[inside]), g_v1clips.push_back(k);
        }
        return std::uint16_t(pen.at[inside]);
    };
    static constexpr std::uint8_t kEffect[8] = {0, kShadow, kDim, kHalf, 0, 0, 0, kHalf};
    // Before the first and after the last polygon of a car, by the command's number: its light on the road, its lamps.
    const auto lamps_before = [&](std::uint32_t n, std::uint32_t colr) {
        const int car = lights::g_lamp_before[n] - 1;
        lights::g_lamp_before[n] = 0;
        if (g_lit.on && car < lights::g_cars && pen.w + 256 < g_v1v + kV1Words && ncmds + 2 < kV1Cmds)
            v1_pool(pen, ncmds, lights::g_car[car], clip_of(false), colr, local_x, local_y);
    };
    const auto lamps_after = [&](std::uint32_t n, const V1Cmd& c, bool drawn) {
        const int car = lights::g_lamp_after[n] - 1;
        lights::g_lamp_after[n] = 0;
        if (!g_lit.on || car >= lights::g_cars || pen.w + 64 >= g_v1v + kV1Words) return;
        V1Cmd last = c;
        if (!drawn) last.clip = clip_of(false);  // (in the mirror: its window)
        v1_glows(pen, ncmds, lights::g_car[car], last, local_x, local_y);
    };
    // One command, its bytes at `p`; false: no room for more.
    const auto command = [&](const std::uint8_t* const p, std::uint32_t number, std::uint32_t ctrl) {
        const unsigned cmd = ctrl & 0xfu;
        if ((ctrl & 0x4000u) || cmd > 10u) return true;
        const std::uint32_t wa = v1_pair(p + 12), wc = v1_pair(p + 20);
        const auto X = [](std::uint32_t w) { return int(w << 19) >> 19; };  // signed 13-bit values
        const auto Y = [](std::uint32_t w) { return int(w << 3) >> 19; };
        if (cmd < 7u && cmd != 3u) {
            int bx0 = 0, bx1 = 0, by0 = 0, by1 = 0;
            const std::uint32_t wb = v1_pair(p + 16), wd = v1_pair(p + 24), w4 = v1_pair(p + 4), pmod = w4 & 0xffffu,
                                colr = w4 >> 16;
            int q[8] = {X(wa) + local_x, Y(wa) + local_y, X(wb) + local_x, Y(wb) + local_y,
                        X(wc) + local_x, Y(wc) + local_y, X(wd) + local_x, Y(wd) + local_y};
            if (number < kFadeCommands && lights::g_lamp_before[number]) lamps_before(number, colr);
            V1Cmd& c = g_v1cmds[ncmds];
            c.kind = cmd < 4u ? 0 : 1, c.flat = std::uint16_t(colr);
            c.effect = (pmod & 0x100u) ? std::uint8_t(kMesh) : kEffect[pmod & 7u];
            std::uint32_t w8 = 0;
            bool draw = true;
            int tex_w = 0, tex_h = 0;
            if (cmd < 4u) {
                w8 = v1_pair(p + 8), tex_w = int((w8 >> 24) & 0x3fu) * 8, tex_h = int((w8 >> 16) & 0xffu);
                draw = tex_w && tex_h;
                if (cmd == 0u)
                    q[2] = q[4] = q[0] + tex_w - 1, q[3] = q[1], q[6] = q[0],
                    q[5] = q[7] = q[1] + tex_h - 1;  // the texture's own size
                else if (cmd == 1u) {                // scaled
                    int x0 = q[0], y0 = q[1], x1 = q[4], y1 = q[5];
                    if (const int zp = int(ctrl >> 8) & 0xf) {
                        const int hz = zp & 3, vz = zp >> 2 & 3, xb = X(wb), yb = Y(wb);
                        x0 -= hz == 2   ? xb / 2
                              : hz == 3 ? xb
                                        : 0,
                            y0 -= vz == 2   ? yb / 2
                                  : vz == 3 ? yb
                                            : 0,
                            x1 = x0 + xb, y1 = y0 + yb;
                    }
                    q[0] = q[6] = x0, q[1] = q[3] = y0, q[2] = q[4] = x1, q[5] = q[7] = y1;
                }
            } else
                draw = colr != 0;
            if (draw) {
                const bool inside = (pmod >> 10 & 1u) && !(pmod >> 9 & 1u);
                c.clip = clip_of(inside);
                const int* const k = pen.clip[inside];
                bx0 = std::min(std::min(q[0], q[2]), std::min(q[4], q[6])),
                bx1 = std::max(std::max(q[0], q[2]), std::max(q[4], q[6]));
                by0 = std::min(std::min(q[1], q[3]), std::min(q[5], q[7])),
                by1 = std::max(std::max(q[1], q[3]), std::max(q[5], q[7]));
                draw = !(k[0] > k[2] || k[1] > k[3] || bx1 < k[0] || bx0 > k[2] || by1 < k[1] ||
                         by0 > k[3]);  // (else wholly outside)
            }
            if (pen.w + 1400 > g_v1v + kV1Words || ncmds + 1 >= kV1Cmds) return false;
            bool lit = false;
            if (draw && g_lit.on && !c.effect && (cmd == 2u || cmd == 4u))
                if (const lights::Plane* const pl = lights::plane_get(number, p)) {
                    if (pl->kind == lights::kCorners)
                        lit = true, v1_lit_small(pen, c, q, ctrl >> 4 & 3u, tex_w, tex_h, pl->corner);
                    else
                        lit =
                            v1_lit(pen, c, q, ctrl >> 4 & 3u, tex_w, tex_h, fade_of(number, p), *pl, local_x, local_y);
                }
            if (number < kFadeCommands)
                lights::g_plane[number].kind = 0;  // (for this list only: a later one may repeat the command)
            if (draw && cmd < 4u) {
                const int use = v1_texture(pmod, colr, w8 & 0xffffu, w8 >> 16, vram, lit);
                if (use < 0 && lit) pen.w = g_v1v + c.first;
                draw = use >= 0, c.tex = std::uint16_t(use);
            }
            if (draw && cmd < 5u) {
                if (!lit) v1_quad(pen, c, q, ctrl >> 4 & 3u, tex_w, tex_h, fade_of(number, p));
                if (bx0 < -700 || by0 < -700 || bx1 > 2100 ||
                    by1 > 2100) {  // (far off: kept within what the chip takes)
                    const int n = c.words;
                    for (std::uint32_t *w = g_v1v + c.first + n - 3, i = 0; i < c.count; ++i, w += n) {
                        float f[2];
                        std::memcpy(f, w, 8), f[0] = std::clamp(f[0], -1024.0f, 3071.0f),
                                              f[1] = std::clamp(f[1], -1024.0f, 3071.0f), std::memcpy(w, f, 8);
                    }
                }
                tinted |= c.kind && c.fade, v1_note(c);
                ++ncmds;
            } else if (draw) {  // polyline (four sides) or line: two corners a line
                std::uint32_t*& w = pen.w;
                const int cnt = cmd == 5u ? 4 : 1;
                c.first = std::uint32_t(w - g_v1v), c.count = std::uint16_t(2 * cnt), c.lines = true, c.fade = false,
                c.words = 3;
                for (int j = 0; j < 2 * cnt; ++j) {
                    const int n = ((j + 1) / 2) & 3;
                    const float f[3] = {(float(q[2 * n]) + 0.5f) * pen.fx, (float(q[2 * n + 1]) + pen.oy) * pen.fy,
                                        0.0f};
                    std::memcpy(w, f, 12), w += 3;
                }
                v1_note(c);
                ++ncmds;
            }
            if (number < kFadeCommands && lights::g_lamp_after[number]) lamps_after(number, c, draw);
        } else if (cmd == 8u)
            user[0] = X(wa), user[1] = Y(wa), user[2] = X(wc), user[3] = Y(wc), pen.at[1] = -1;
        else if (cmd == 9u)
            sys[0] = X(wc), sys[1] = Y(wc), pen.at[0] = pen.at[1] = -1;
        else if (cmd == 10u)
            local_x = X(wa), local_y = Y(wa);
        return true;
    };
    // What is written next, from `at` on for so many bytes, gets its lines without a read of memory (core/lines.h).
    char *corner_line = nullptr, *command_line = nullptr;
    const auto ahead = [](char*& line, void* at, int bytes) {
        char* const p = static_cast<char*>(at);
        if (line < p) line = reinterpret_cast<char*>((reinterpret_cast<std::uintptr_t>(p) + 63) & ~std::uintptr_t(63));
        for (; line < p + bytes; line += 64) core::line_new(line);
    };
    // The race's polygons (direct_list.h), far to near; false: no room for more.
    const auto chain_of = [&](const direct::Chain& chain) {
        v1_fast_begin(pen, local_x, local_y);
        const bool lamps = g_lit.on;
        const direct::Poly* const set = direct::g_poly[chain.set];
        for (const std::uint16_t *at = chain.number, *const end = at + chain.n; at != end; ++at) {
            const std::uint32_t n = *at;
            if (at + 2 < end) core::line_soon(&set[direct::place(at[2]) % direct::kSet]);
            if (n >= kFadeCommands) continue;
            const direct::Poly& d = set[direct::place(n) % direct::kSet];
            if (d.pass != chain.pass) continue;
            if (d.kind & direct::kCommand) {
                const auto* const p = reinterpret_cast<const std::uint8_t*>(&d);
                if (!command(p, n, v1_pair(p) & 0xffffu)) return false;
                v1_fast_begin(pen, local_x, local_y);
                continue;
            }
            if (lamps && lights::g_lamp_before[n]) lamps_before(n, d.colr);
            if (pen.w + 1400 > g_v1v + kV1Words || ncmds + 1 >= kV1Cmds) return false;
            V1Cmd& c = g_v1cmds[ncmds];
            ahead(command_line, &c, int(sizeof c)), ahead(corner_line, pen.w, 24 * 4);
            const bool textured = d.kind & direct::kTextured;
            const int tex_w = int(d.tex >> 24 & 0x3fu) * 8, tex_h = int(d.tex >> 16 & 0xffu);
            c.kind = textured ? 0 : 1, c.flat = d.colr, c.clip = clip_of((d.pmod >> 10 & 1u) && !(d.pmod >> 9 & 1u));
            c.effect = (d.pmod & 0x100u) ? std::uint8_t(kMesh) : kEffect[d.pmod & 7u];
            bool draw = textured ? tex_w && tex_h : d.colr != 0, lit = false;
            const auto corners = [&](int (&q)[8]) {
                for (int i = 0; i < 8; i += 2) q[i] = d.q[i] + local_x, q[i + 1] = d.q[i + 1] + local_y;
            };
            if (draw && lamps && !c.effect && d.kind & direct::kLight) {
                const lights::Plane& pl = direct::g_light[chain.set][direct::place(n)];
                int q[8];
                corners(q);
                if (pl.kind == lights::kCorners)
                    lit = true, v1_lit_small(pen, c, q, d.flip >> 4, tex_w, tex_h, pl.corner);
                else
                    lit = v1_lit(pen, c, q, d.flip >> 4, tex_w, tex_h, d.fade, pl, local_x, local_y);
            }
            if (draw && textured) {
                const int use = v1_use(d.tex, d.colr, d.pmod, lit, vram);
                if (use < 0 && lit) pen.w = g_v1v + c.first;
                draw = use >= 0, c.tex = std::uint16_t(use);
            }
            if (draw) {
                if (!lit && !v1_quad_fast(pen, c, d.q, d.flip >> 4, tex_w, tex_h, d.fade)) {
                    int q[8];
                    corners(q);
                    v1_quad(pen, c, q, d.flip >> 4, tex_w, tex_h, d.fade);
                }
                tinted |= c.kind && c.fade, v1_note(c);
                ++ncmds;
            }
            if (lamps && lights::g_lamp_after[n]) lamps_after(n, c, draw);
        }
        return true;
    };
    std::uint32_t addr = 0, return_addr = 0;
    bool have_return = false;
    for (int commands = 0; commands < 20000; ++commands) {
        if (const direct::Chain* const chain = direct::g_on && addr ? direct::chain_at(addr) : nullptr) {
            if (!chain_of(*chain)) break;
            addr = chain->after & 0x7ffe0u;
        }
        const std::uint32_t w0 = v1_pair(vram + addr), ctrl = w0 & 0xffffu;
        if (ctrl & 0x8000u) break;
        if (!command(vram + addr, addr >> 5, ctrl)) break;
        switch (ctrl >> 12 & 3u) {
        case 0: addr += 0x20; break;
        case 1: addr = (w0 >> 16) * 8u; break;
        case 2: return_addr = addr + 0x20, have_return = true, addr = (w0 >> 16) * 8u; break;
        case 3: addr = have_return ? return_addr : addr + 0x20, have_return = false; break;
        }
        addr &= 0x7ffe0u;
    }
    g_v1ncmds = ncmds, g_v1.nw = std::size_t(pen.w - g_v1v), g_v1.tinted = tinted;
}

// The sprite layer's words by priority: which of the eight levels a command is on (all the dots of a command share it:
// the priority bits come from its colour bank).
static inline int v1_level(const V1Cmd& c);
// The levels of all the commands, a bit each.
static unsigned v1_levels() {
    unsigned levels = 0;
    if (g_spr.pr_shift < 8) {
        for (int k = 0; k < g_v1ncmds; ++k) levels |= 1u << v1_level(g_v1cmds[k]);
        return levels;
    }
    if (g_v1.rgb) levels |= 1u;
    V1Cmd c{};
    for (int kind = 0; kind < 2; ++kind)
        for (unsigned w = 0; w < 8; ++w)
            for (std::uint32_t m = g_v1.seen[kind][w]; m; m &= m - 1) {
                c.flat = std::uint16_t((w << 5 | unsigned(__builtin_ctz(m))) << 8);
                levels |= 1u << (kind && g_spr.rgb && c.flat & 0x8000u ? 0 : c.flat >> g_spr.pr_shift & g_spr.pr_mask);
            }
    return levels;
}
static inline int v1_level(const V1Cmd& c) {
    if (c.kind == 0 && g_v1uses[c.tex].rgb) return 0;
    if (g_spr.rgb && (c.flat & 0x8000u) && c.kind) return 0;
    return (c.flat >> g_spr.pr_shift) & g_spr.pr_mask;
}

// Brings the list to the display's size (as built, unless the display changed since) and its colours up to date.
static void v1_ready(float fx, float fy, float top) {
    const bool moved = fx != g_v1_fx || fy != g_v1_fy || top != g_v1_top;
    if (g_v1.colours != g_colour_gen) {
        g_v1.colours = g_colour_gen;
        for (const V1Region& r : g_v1.regions) {
            for (int i = 0; i < r.n; ++i) r.dst[i] = r.raw[i] ? sprite555(r.raw[i], r.day) : std::uint16_t(0);
            sceKernelDcacheWritebackRange(r.dst, unsigned(r.n) * 2u);  // (it may sit in the kept arena)
        }
        // The palettes, kept from list to list: only what CRAM or the hour changed. Those that v1_quiet_begin let pass
        // were up to date in the last list.
        const auto recolour = [](V1Slot* c) {
            if (!c || c->colours == g_colour_gen) return;
            c->colours = g_colour_gen;
            const std::uint16_t* const raw = c->clut + c->n;
            for (int i = 0; i < c->n; ++i) c->clut[i] = raw[i] ? sprite555(raw[i], c->day) : std::uint16_t(0);
            sceKernelDcacheWritebackRange(c->clut, unsigned(c->n) * 2u);
        };
        if (g_v1.colour_gen != g_colour_gen)
            for (const V1Use& u : g_v1uses) recolour(u.palette);
        else
            for (V1Slot* const c : g_v1cluts) recolour(c);
        g_v1.ready = g_cgen, g_v1.colour_gen = g_colour_gen;
        if (g_v1.frame_used) sceKernelDcacheWritebackRange(g_v1frame, unsigned(g_v1.frame_used));
        g_v1.recolour = true;
    }
    if (!moved && !g_v1.recolour) return;
    for (int k = 0; (moved || g_v1.tinted) && k < g_v1ncmds; ++k) {
        const V1Cmd& c = g_v1cmds[k];
        const bool tint = c.fade && (c.kind == 1 || c.kind == 2);  // (a flat colour that fades is in its corners)
        const bool shine = tint && c.fade & kLit;                  // (and one in the lamps' light, times that)
        if (!moved && !tint) continue;
        const int n = c.words;
        std::uint32_t* v = g_v1v + c.first + n - 3;
        const std::uint32_t col = tint ? abgr(sprite555(c.flat, shine)) & 0xffffffu : 0;
        for (int i = 0; i < c.count; ++i, v += n) {
            if (moved) {
                float x, y;
                std::memcpy(&x, v, 4), std::memcpy(&y, v + 1, 4);
                x = x / g_v1_fx * fx, y = (y / g_v1_fy + g_v1_top - top) * fy;
                std::memcpy(v, &x, 4), std::memcpy(v + 1, &y, 4);
            }
            if (shine) {
                const std::uint32_t f = g_v1lit[std::size_t(c.tex) + std::size_t(i)];
                const auto mul = [&](int k) {
                    return std::min<std::uint32_t>(255u, ((f >> k & 255u) * (col >> k & 255u) + 63u) / 127u) << k;
                };
                v[-1] = (f & 0xff000000u) | mul(0) | mul(8) | mul(16);
            } else if (tint)
                v[-1] = (v[-1] & 0xff000000u) | col;
        }
    }
    g_v1_fx = fx, g_v1_fy = fy, g_v1_top = top;
    sceKernelDcacheWritebackRange(g_v1v, unsigned(g_v1.nw * 4));
    g_v1.recolour = false;
}

struct Rect {
    int x0, y0, x1, y1;
};  // half open

// Draws the commands whose level is in `levels` (a bit each), within `area` of the screen.
static const void* glow_texture() {
    alignas(16) static std::uint32_t t[32 * 32];
    static bool made = false;
    if (!made) {
        made = true;
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                const float dx = (float(x) - 15.5f) / 16.0f, dy = (float(y) - 15.5f) / 16.0f,
                            d = 1.0f - std::sqrt(dx * dx + dy * dy);
                const std::uint32_t v = d > 0 ? std::uint32_t(255.0f * d * d * (0.55f + 0.45f * d)) : 0;
                t[y * 32 + x] = 0xff000000u | v * 0x010101u;
            }
        sceKernelDcacheWritebackRange(t, sizeof t);
    }
    return t;
}

static void v1_draw(unsigned levels, const Rect& area, bool all) {
    if (!g_v1.valid || !g_v1ncmds) return;
    const float fx = g_v1_fx, fy = g_v1_fy, top = g_v1_top;
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuClutMode(GU_PSM_5551, 0, 0xff, 0);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xff);
    GeWords ge;
    ge.open();
    int clip = -1, tex_on = -1, fmt = -1, flat = -1, use = -1, mix = 0;
    bool hidden = false, flat_shown = true;
    // How a command mixes: 0 not at all, 1 by its corners' opacity, else 1 + the effect; in the lamps' light: kMixLit,
    // with opacity one more; a glow: kMixGlow.
    constexpr int kMixLit = 8, kMixGlow = 10, kMixPool = 11, kMixPoolAdd = 12;
    const auto set_mix = [&mix, &flat, &ge](int m) {
        if (m == mix) return;
        mix = m, flat = -1;
        const auto func = [&ge](unsigned tfx, unsigned more = 0) { ge.put(0xc9, more | GU_TCC_RGBA << 8 | tfx); };
        const auto blend = [&ge](unsigned src, unsigned dst, unsigned a, unsigned b) {
            ge.put(0xdf, src | dst << 4 | GU_ADD << 8), ge.put(0xe0, a), ge.put(0xe1, b);
        };
        const auto smooth = [&ge](bool on) { ge.put(0x50, on ? GU_SMOOTH : GU_FLAT); };
        ge.put(0x20, m >= kMixLit);  // (dithering: smooth light in 16 bits a dot)
        ge.put(0x21, m != 0 && m != kMixLit);
        if (m == 0) return smooth(false), func(GU_TFX_REPLACE);
        if (m == kMixLit) return smooth(true), func(GU_TFX_MODULATE, 0x10000);  // (texture x colour x 2)
        if (m == kMixPool || m == kMixPoolAdd) {  // what is there once more by the light; and a little light of its own
            blend(m == kMixPool ? GU_DST_COLOR : GU_FIX, GU_FIX, 0x343434, 0xffffff), smooth(false),
                func(GU_TFX_REPLACE);
        } else if (m == kMixGlow) {
            blend(GU_FIX, GU_FIX, 0xffffff, 0xffffff), smooth(false), func(GU_TFX_MODULATE);
        } else if (m == 1 || m == kMixLit + 1) {
            blend(GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0), smooth(true),
                func(GU_TFX_MODULATE, m == 1 ? 0 : 0x10000);
        } else {
            const int e = m - 1;
            // (a shadow: half of what is there; a dimmed one: half of itself; the mesh and half-transparency: both
            // halves)
            blend(GU_FIX, GU_FIX, e == kShadow ? 0 : 0x808080, e == kDim ? 0 : 0x7f7f7f), smooth(false),
                func(GU_TFX_REPLACE);
        }
    };
    // Textures, corners. (The top bits of an address go with another word, sent only when they change.)
    const auto image = [&ge](const void* t, unsigned stride, unsigned size) {
        const unsigned at = unsigned(reinterpret_cast<std::uintptr_t>(t));
        ge.put(0xa0, at), ge.put(0xa8, (at >> 8 & 0x0f0000u) | stride), ge.put(0xb8, size), ge.put(0xcb, 0);
    };
    unsigned base = ~0u;
    const auto draw = [&ge, &base](unsigned prim, unsigned vtype, unsigned count, const void* v) {
        const unsigned at = unsigned(reinterpret_cast<std::uintptr_t>(v)), top = at >> 8 & 0xf0000u;
        ge.put(0x12, vtype);
        if (top != base) ge.put(0x10, base = top);
        ge.put(0x01, at), ge.put(0x04, prim << 16 | count);
    };
    const void* tex = nullptr;
    const std::uint16_t* clut = nullptr;
    int vtype = 0;
    const std::uint32_t* next =
        nullptr;  // where the chip's own corner pointer stands: after a draw it goes on from there
    const V1Cmd* const end = g_v1cmds + g_v1ncmds;
    for (const V1Cmd* cp = g_v1cmds; cp != end; ++cp) {
        const V1Cmd& c = *cp;
        ge.ahead(48);
        if (!ge.room(48)) break;
        if (!all && !(levels >> v1_level(c) & 1u)) continue;
        // Only what changes: a list is hundreds of commands and most share the clip, the palette or the texture.
        if (c.clip != clip) {
            const int* k = g_v1clips[clip = c.clip].c;
            const int x0 = std::clamp(int(float(k[0]) * fx), area.x0, area.x1),
                      y0 = std::clamp(int((float(k[1]) - top) * fy), area.y0, area.y1);
            const int x1 = std::clamp(int(float(k[2] + 1) * fx + 0.999f), area.x0, area.x1),
                      y1 = std::clamp(int((float(k[3] + 1) - top) * fy + 0.999f), area.y0, area.y1);
            hidden = x1 <= x0 || y1 <= y0;
            if (!hidden)
                ge.put(0xd4, unsigned(y0) << 10 | unsigned(x0)),
                    ge.put(0xd5, unsigned(y1 - 1) << 10 | unsigned(x1 - 1));
        }
        if (hidden) continue;
        if (c.kind == 4) {
            if (tex_on != 1) ge.put(0x1e, tex_on = 1);
            ge.put(0xc2, 0), ge.put(0xc3, GU_PSM_8888);
            image(tex = pool_texture(), 32, 0x505);
            ge.put(0xc6, GU_LINEAR << 8 | GU_LINEAR);
            for (const int m : {kMixPool, kMixPoolAdd})
                set_mix(m), draw(GU_TRIANGLE_STRIP, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, c.count,
                                 g_v1v + c.first);
            ge.put(0xc6, GU_NEAREST << 8 | GU_NEAREST);
            fmt = -1, use = -1, vtype = 0, next = nullptr;
            continue;
        }
        set_mix(c.kind == 3     ? kMixGlow
                : c.fade & kLit ? kMixLit + (c.fade & kBlend)
                : c.fade        ? 1
                : c.effect      ? 1 + c.effect
                                : 0);
        if (c.kind == 3) {  // a lamp's glow: a soft round spot, white in its texture
            if (tex_on != 1) ge.put(0x1e, tex_on = 1);
            if (tex != glow_texture()) {
                ge.put(0xc2, 0), ge.put(0xc3, GU_PSM_8888);
                image(tex = glow_texture(), 32, 0x505);
                fmt = -1, use = -1;
            }
            draw(GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, c.count,
                 g_v1v + c.first);
            vtype = 0, next = nullptr;
            continue;
        }
        const int textured = c.kind == 0;
        if (textured != tex_on) ge.put(0x1e, unsigned(tex_on = textured));
        if (textured) {
            if (int(c.tex) != use) {
                const V1Use& t = g_v1uses[use = c.tex];
                if (t.fmt != 2 && t.clut != clut) {
                    const unsigned at = unsigned(reinterpret_cast<std::uintptr_t>(clut = t.clut));
                    ge.put(0xb0, at), ge.put(0xb1, at >> 8 & 0xf0000u), ge.put(0xc4, t.clut_n / 8u);
                }
                if (t.tex != tex || int(t.fmt) != fmt) {
                    if (int(t.fmt) != fmt)
                        ge.put(0xc2, 0), ge.put(0xc3, t.fmt == 0 ? GU_PSM_T4 : t.fmt == 1 ? GU_PSM_T8 : GU_PSM_5551);
                    image(t.tex, t.stride, t.size);
                    tex = t.tex, fmt = int(t.fmt);
                }
            }
        } else if (int(c.flat) != flat) {  // one colour for all its corners (one that fades has it in them)
            flat = int(c.flat);
            const std::uint16_t w = sprite555(c.flat);
            flat_shown = w != 0;
            ge.put(0x55, abgr(w)), ge.put(0x58, 0xff);
        }
        if (!textured && !flat_shown) continue;
        const int vt = (textured ? GU_TEXTURE_32BITF : 0) | (c.fade ? GU_COLOR_8888 : 0) | GU_VERTEX_32BITF |
                       GU_TRANSFORM_2D,
                  prim = c.lines ? GU_LINES : GU_TRIANGLE_STRIP;
        const std::uint32_t* const v = g_v1v + c.first;
        if (vt == vtype && v == next)
            ge.put(0x04, unsigned(prim) << 16 | c.count);
        else
            draw(prim, vt, c.count, v);
        vtype = vt, next = v + c.count * c.words;
    }
    set_mix(0);
    ge.close();
    sceGuDisable(GU_ALPHA_TEST);
    sceGuScissor(0, 0, kScreenWidth, kScreenHeight);
    sceGuEnable(GU_TEXTURE_2D);
}

// ---- VDP2 scroll screens ------------------------------------------------------------------------------------------
// The atlases mirror the characters in VRAM as the GE's textures, 512 x 512 dots a page: 4-bit cells at their own
// number (16384 cells of 32 bytes, 4 pages), 8-bit cells in the order they are first used (8192 of 64 bytes, 2 pages:
// they may start at any multiple of 32 bytes). A cell is converted when it is first used and again only when its 4 KB
// page of VRAM changed (Machine::display_page) and its own bytes did.
constexpr int kCells4 = 16384, kCells8 = 8192;
alignas(64) static std::uint32_t g_atlas4[4][512 * 64];   // T4: 256 bytes a row
alignas(64) static std::uint32_t g_atlas8[2][512 * 128];  // T8: 512 bytes a row
enum : std::uint8_t {
    kUsed = 1,
    kEmpty = 2,
    kSolid = 4,
    kHalved = 8,
    kMeshLayer = 16
};  // (solid: every dot alike; 8-bit cells only)
// On the double-density screens a cell drawn as a mesh (every second dot of each row: how these menus darken what lies
// under a panel) is filled up here and drawn half transparent: shrunk to the PSP's screen its dots would beat into
// stripes. (pattern_dot in vdp2.hlsl has the same rule.) Such a run's key lies kMeshKey above.
static bool g_mesh_cells = false;
// In a race (704 x 224) only the pause menu's panel is treated so, NBG2's 4-bit cells (kMeshLayer): the rev counter on
// NBG0 is made of such bars too, which light up cell by cell.
constexpr int kKeys = 12 * 128, kMeshKey = 6 * 128;
static std::uint8_t g_cell4[kCells4];   // kUsed, kEmpty
static std::uint8_t g_cell8[kCells8];   // by slot
static std::uint16_t g_slot8[kCells4];  // the slot + 1 of the 8-bit cell at 32 x this
static std::uint16_t g_at8[kCells8];    // and back
static int g_nslot8 = 0;
static std::uint32_t g_in_plate[kCells8 / 32];  // the slots the sky is made of (g_plate), a bit each
static bool g_plate_ok = false;
static bool g_sort8 = false;  // give the 8-bit cells their slots anew, in the order the screens on show read them
static std::uint32_t g_cells_gen = 0;     // moves on when a cell in use became empty or stopped being so
static std::uint32_t g_atlas_seen = 0;    // the display_gen the atlases are up to date with
static int g_dirty_lo[6], g_dirty_hi[6];  // cell rows of each page to write back (4-bit pages 0-3, 8-bit 4-5)

static inline std::uint32_t swap_nib(std::uint32_t w) { return ((w >> 4) & 0x0f0f0f0fu) | ((w << 4) & 0xf0f0f0f0u); }
static inline void dirty_row(int page, int row) {
    if (row < g_dirty_lo[page]) g_dirty_lo[page] = row;
    if (row > g_dirty_hi[page]) g_dirty_hi[page] = row;
}
static void convert4(const std::uint8_t* vram, int idx, bool panel = false) {
    std::uint32_t w[8], any = 0, diff = 0;
    std::memcpy(w, vram + idx * 32, 32);
    bool mesh = false;
    panel |= (g_cell4[idx] & kMeshLayer) != 0;
    if (g_mesh_cells || panel) {
        int even = 0, odd = 0;
        for (const std::uint32_t v : w) {
            const std::uint32_t hi = v & 0xf0f0f0f0u, lo = v & 0x0f0f0f0fu;
            const auto full = [](std::uint32_t q) {
                return (q & 0xffu) && (q & 0xff00u) && (q & 0xff0000u) && (q & 0xff000000u);
            };
            const auto plain = [](std::uint32_t q) { return q == (q << 8 | q >> 24) && (q >> 4 & 15u) == (q & 15u); };
            if (!lo && full(hi))
                ++even;
            else if (!hi && full(lo))
                ++odd;
            else if (!(full(hi) && full(lo)) || (panel && !plain(v))) {
                even = odd = -9;
                break;
            }  // (a word's cell: as it is)
        }
        mesh = (even >= 2 && odd == 0) || (odd >= 2 && even == 0);
        if (mesh)
            for (std::uint32_t& v : w) v |= (v & 0xf0f0f0f0u) >> 4 | (v & 0x0f0f0f0fu) << 4;
    }
    const int c = idx & 4095, page = idx >> 12;
    std::uint32_t* d = &g_atlas4[page][(c >> 6) * 8 * 64 + (c & 63)];
    for (int r = 0; r < 8; ++r) {
        any |= w[r];
        const std::uint32_t v = swap_nib(w[r]);
        diff |= d[r * 64] ^ v, d[r * 64] = v;
    }
    const std::uint8_t now = std::uint8_t(kUsed | (any ? 0 : kEmpty) | (mesh ? kHalved : 0) | (panel ? kMeshLayer : 0));
    if ((g_cell4[idx] & kUsed) && now != g_cell4[idx]) ++g_cells_gen;
    g_cell4[idx] = now;
    if (diff) dirty_row(page, c >> 6);
}
static void convert8(const std::uint8_t* vram, int slot) {
    std::uint32_t w[16], any = 0, diff = 0, uneven = 0;
    const std::uint32_t at = std::uint32_t(g_at8[slot]) * 32u;
    for (int k = 0; k < 2; ++k) std::memcpy(w + 8 * k, vram + ((at + 32u * std::uint32_t(k)) & 0x7ffffu), 32);
    bool mesh = false;
    if (g_mesh_cells) {
        int even = 0, odd = 0;
        for (int k = 0; k < 16; k += 2) {
            const auto dots = [](std::uint32_t q) {
                return int(!!(q & 0xffu)) | !!(q & 0xff00u) << 1 | !!(q & 0xff0000u) << 2 | !!(q & 0xff000000u) << 3;
            };
            const int m = dots(w[k]) | dots(w[k + 1]) << 4;
            if (m == 0x55)
                ++even;
            else if (m == 0xaa)
                ++odd;
            else if (m != 0xff) {
                even = odd = -9;
                break;
            }
        }
        mesh = (even >= 2 && odd == 0) || (odd >= 2 && even == 0);
        if (mesh)
            for (std::uint32_t& v : w) v |= even ? (v & 0x00ff00ffu) << 8 : (v & 0xff00ff00u) >> 8;
    }
    const int c = slot & 4095, page = slot >> 12;
    std::uint32_t* d = &g_atlas8[page][(c >> 6) * 8 * 128 + (c & 63) * 2];
    for (int r = 0; r < 8; ++r)
        for (int k = 0; k < 2; ++k) {
            const std::uint32_t v = w[2 * r + k];
            any |= v, diff |= d[r * 128 + k] ^ v, d[r * 128 + k] = v, uneven |= v ^ w[0];
        }
    uneven |= w[0] ^ (w[0] << 8 | w[0] >> 24);
    const std::uint8_t now = std::uint8_t(kUsed | (any ? 0 : kEmpty) | (uneven ? 0 : kSolid) | (mesh ? kHalved : 0));
    if ((g_cell8[slot] & kUsed) && now != g_cell8[slot]) ++g_cells_gen;
    g_cell8[slot] = now;
    if (diff) dirty_row(4 + page, c >> 6);
    if (diff && g_in_plate[slot >> 5] >> (slot & 31) & 1u) g_plate_ok = false;
}
static inline int slot8(const std::uint8_t* vram, std::uint32_t at32) {  // -1: no room
    if (const int s = g_slot8[at32]) return s - 1;
    if (g_nslot8 >= kCells8) return -1;
    const int s = g_nslot8++;
    g_slot8[at32] = std::uint16_t(s + 1), g_at8[s] = std::uint16_t(at32);
    convert8(vram, s);
    return s;
}
// Cells in use whose page of VRAM changed since the last picture.
static void atlas_update(const std::uint8_t* vram) {
    for (int p = 0; p < 6; ++p) g_dirty_lo[p] = 64, g_dirty_hi[p] = -1;
    const auto& m = *sat::g_machine_ptr;
    if (const bool mesh = (m.display.regs[1] >> 6 & 3u) == 3u; mesh != g_mesh_cells) {  // the rule changed: all anew
        g_mesh_cells = mesh, g_sort8 = true, ++g_cells_gen;
        std::memset(g_cell4, 0, sizeof g_cell4);
    }
    if (g_atlas_seen == m.display_gen && !g_sort8) return;
    if (g_nslot8 >= kCells8 || g_sort8) {  // full: every 8-bit cell anew
        g_sort8 = false;
        std::memset(g_slot8, 0, sizeof g_slot8), std::memset(g_cell8, 0, sizeof g_cell8), g_nslot8 = 0, ++g_cells_gen;
    }
    for (int p = 0; p < 128; ++p) {
        if (m.display_page[std::size_t(p)] <= g_atlas_seen) continue;
        for (int i = p * 128; i < (p + 1) * 128; ++i) {
            if (g_cell4[i] & kUsed) convert4(vram, i);
            if (g_slot8[i]) convert8(vram, g_slot8[i] - 1);
        }
        if (const int last = p * 128 - 1; last >= 0 && g_slot8[last])
            convert8(vram, g_slot8[last] - 1);  // (half in it)
    }
    g_atlas_seen = m.display_gen;
}
static void atlas_write_back() {
    for (int p = 0; p < 6; ++p) {
        if (g_dirty_hi[p] < g_dirty_lo[p]) continue;
        const int rows = (g_dirty_hi[p] - g_dirty_lo[p] + 1) * 8, first = g_dirty_lo[p] * 8;
        if (p < 4)
            sceKernelDcacheWritebackRange(&g_atlas4[p][first * 64], unsigned(rows) * 256u);
        else
            sceKernelDcacheWritebackRange(&g_atlas8[p - 4][first * 128], unsigned(rows) * 512u);
    }
}

struct Layer {  // a scroll screen's registers, decoded
    bool on = false, bitmap = false, one_word = false, transparent = true, cc = false;
    std::uint8_t prio = 0, colours = 0, char_size = 0, craof = 0, plsz = 0, map_hi = 0, offset = 0, ratio = 0;
    std::uint16_t pncn = 0, mp[2] = {}, wctl = 0;
    std::uint16_t bmp_w = 512, bmp_h = 256;
    std::uint32_t bmp_base = 0, bmp_pal = 0;
    std::uint32_t sx = 0, sy = 0, zx = 256, zy = 256;  // plane place and step a dot, 8 fraction bits
    std::uint8_t line_scroll = 0, line_step = 0;       // SCRCTL: bit 1 X, bit 2 Y, bit 3 zoom X; lines an entry (log 2)
    std::uint32_t line_table = 0;
    bool operator==(const Layer&) const = default;
};
struct NbgVtx {
    std::uint16_t u, v;
    std::int16_t x, y, z;
};
struct Batch {
    std::uint16_t key;  // atlas page * 128 + palette (the 8-bit pages from 4 on)
    std::uint16_t count;
    std::uint32_t first;
};
struct Strip {  // the lines y0..y1 of the display and their batches (one for the whole layer, or one a line scroll
                // entry)
    std::int16_t y0, y1;
    std::uint16_t first, count;
};
constexpr int kLayerVtx = 2 * 6000;
struct Built {  // what a layer is drawn from, kept while its registers, its maps and its cells stay
    Layer from;
    bool ok = false;
    int w = 0, h = 0;      // the display
    float kx = 0, ky = 0;  // display dots to the buffer's
    std::uint32_t gen = 0, cells = 0, page_lo = 0;
    std::uint32_t pages[4] = {};  // the VRAM pages its maps lie in (a bit each)
    bool pal_used[128] = {};
    std::uint32_t colours = 0;  // the g_colour_gen its palettes were made for
    std::vector<Batch> batches;
    std::vector<Strip> strips;
    int ncells = 0;
    std::uint32_t made = 0;  // times its corners were made
};
static Built g_built[4];
alignas(64) static NbgVtx g_nv[4][kLayerVtx];
alignas(64) static std::uint16_t g_nclut[4][2048 + 256];  // 128 palettes of 16, or 8 of 256
static Layer g_layer[4];                                  // this picture's

struct Cell {
    std::uint16_t key, c;
    std::int16_t x0, y0, x1, y1;
    std::uint8_t flip;
};
static Cell g_cells[kLayerVtx / 2];

// The visible part of a layer within `w` x `h` dots, as rectangles (window_hides in vdp2.hlsl: an enabled window covers
// its inside, or its outside when its area bit is set; the covered parts joined by OR, or by AND with bit 7).
static int window_rects(const std::uint8_t* regs, std::uint32_t wctl, int w, int h, Rect* out, int max) {
    if (!(wctl & 0x0au)) return out[0] = {0, 0, w, h}, 1;
    const auto reg = [regs](std::uint32_t o) { return int(regs[o] << 8 | regs[o + 1]); };
    const bool hires = (regs[1] >> 1) & 1u;
    Rect win[2];
    int xs[6] = {0, w}, ys[6] = {0, h}, nx = 2, ny = 2;
    for (int k = 0; k < 2; ++k) {
        if (!(wctl >> (2 * k + 1) & 1u)) continue;
        const std::uint32_t b = 0xc0u + 8u * std::uint32_t(k);
        const int sh = hires ? 0 : 1;  // (positions count half dots in the low resolutions)
        win[k] = {(reg(b) & 0x3ff) >> sh, reg(b + 2) & 0x3ff, ((reg(b + 4) & 0x3ff) >> sh) + 1,
                  (reg(b + 6) & 0x3ff) + 1};
        if (reg(0xd8 + 4 * std::uint32_t(k)) & 0x8000) missing("line window", unsigned(k));
        for (const int v : {win[k].x0, win[k].x1}) xs[nx++] = std::clamp(v, 0, w);
        for (const int v : {win[k].y0, win[k].y1}) ys[ny++] = std::clamp(v, 0, h);
    }
    std::sort(xs, xs + nx), std::sort(ys, ys + ny);
    int n = 0;
    for (int j = 0; j + 1 < ny; ++j) {
        if (ys[j] == ys[j + 1]) continue;
        int run = -1;
        for (int i = 0; i + 1 < nx; ++i) {
            if (xs[i] == xs[i + 1]) continue;
            bool any = false, all = true;
            for (int k = 0; k < 2; ++k) {
                if (!(wctl >> (2 * k + 1) & 1u)) continue;
                const Rect& r = win[k];
                const bool inside = xs[i] >= r.x0 && xs[i] < r.x1 && ys[j] >= r.y0 && ys[j] < r.y1;
                const bool covered = inside != bool(wctl >> (2 * k) & 1u);
                any |= covered, all &= covered;
            }
            if ((wctl & 0x80u) ? all : any)
                run = -1;
            else if (run >= 0)
                out[run].x1 = xs[i + 1];
            else if (n < max)
                run = n, out[n++] = {xs[i], ys[j], xs[i + 1], ys[j + 1]};
        }
    }
    return n;
}

static Layer decode_layer(const std::uint8_t* regs, int i) {
    const auto reg = [regs](std::uint32_t o) { return std::uint32_t(regs[o] << 8 | regs[o + 1]); };
    Layer L;
    const std::uint32_t bgon = reg(0x20), sh = std::uint32_t(i & 1) * 8u;
    L.prio = std::uint8_t(reg(i < 2 ? 0xf8 : 0xfa) >> sh & 7u);
    if (!(bgon >> i & 1u) || !L.prio) return L;
    L.on = true;
    L.transparent = !(bgon >> (8 + i) & 1u);
    const std::uint32_t ch = reg(i < 2 ? 0x28 : 0x2a);
    std::uint32_t bmp_size = 0;
    if (i == 0)
        L.char_size = ch & 1u, L.bitmap = ch >> 1 & 1u, bmp_size = ch >> 2 & 3u, L.colours = ch >> 4 & 7u;
    else if (i == 1)
        L.char_size = ch >> 8 & 1u, L.bitmap = ch >> 9 & 1u, bmp_size = ch >> 10 & 3u, L.colours = ch >> 12 & 3u;
    else if (i == 2)
        L.char_size = ch & 1u, L.colours = ch >> 1 & 1u;
    else
        L.char_size = ch >> 4 & 1u, L.colours = ch >> 5 & 1u;
    L.craof = std::uint8_t(reg(0xe4) >> (4 * i) & 7u);
    L.map_hi = std::uint8_t(reg(0x3c) >> (4 * i) & 7u);
    if (L.bitmap) {
        L.bmp_w = (bmp_size & 2u) ? 1024 : 512, L.bmp_h = (bmp_size & 1u) ? 512 : 256;
        L.bmp_base = std::uint32_t(L.map_hi) * 0x20000u;
        L.bmp_pal = (reg(0x2c) >> sh & 7u) << 4;
    } else {
        L.pncn = std::uint16_t(reg(0x30u + 2u * std::uint32_t(i))), L.one_word = L.pncn >> 15 & 1u;
        L.plsz = std::uint8_t(reg(0x3a) >> (2 * i) & 3u);
        L.mp[0] = std::uint16_t(reg(0x40u + 4u * std::uint32_t(i))),
        L.mp[1] = std::uint16_t(reg(0x42u + 4u * std::uint32_t(i)));
    }
    if (i < 2) {
        const std::uint32_t b = 0x70u + 0x10u * std::uint32_t(i);
        L.sx = (reg(b) & 0x7ffu) << 8 | reg(b + 2) >> 8, L.sy = (reg(b + 4) & 0x7ffu) << 8 | reg(b + 6) >> 8;
        L.zx = (reg(b + 8) & 7u) << 8 | reg(b + 10) >> 8, L.zy = (reg(b + 12) & 7u) << 8 | reg(b + 14) >> 8;
        if (!L.zx) L.zx = 256;
        if (!L.zy) L.zy = 256;
        const std::uint32_t sc = reg(0x9a) >> sh & 0xffu;
        L.line_scroll = sc & 0xeu, L.line_step = std::uint8_t(sc >> 4 & 3u);
        if (L.line_scroll)
            L.line_table = ((reg(0xa0u + 4u * std::uint32_t(i)) & 7u) << 16 | reg(0xa2u + 4u * std::uint32_t(i))) * 2u;
        if (sc & 1u) missing("cell scroll", sc);
    } else {
        const std::uint32_t b = 0x90u + 4u * std::uint32_t(i - 2);
        L.sx = (reg(b) & 0x7ffu) << 8, L.sy = (reg(b + 2) & 0x7ffu) << 8;
    }
    L.wctl = std::uint16_t(reg(i < 2 ? 0xd0 : 0xd2) >> sh & 0xffu);
    L.cc = reg(0xec) >> i & 1u, L.ratio = std::uint8_t(reg(i < 2 ? 0x108 : 0x10a) >> sh & 31u);
    if (reg(0x110) >> i & 1u) L.offset = std::uint8_t(1 + (reg(0x112) >> i & 1u));
    return L;
}

// The cells of the display's lines y0..y1 (from plane place sx, sy): appended to g_cells. Places in the buffer drawn
// into: (dot - first) * k, one rounding shared by neighbours.
static bool scan_cells(const Layer& L, Built& B, const std::uint8_t* vram, int y0, int y1, std::uint32_t sx,
                       std::uint32_t sy, std::uint32_t zx, float top, int& n) {
    const std::uint32_t cs = L.char_size ? 4u : 3u, cpr = L.char_size ? 32u : 64u, wb = L.one_word ? 2u : 4u;
    const std::uint32_t page_bytes = cpr * cpr * wb;
    const std::uint32_t pws = (L.plsz & 1u) ? 10u : 9u, phs = L.plsz >= 2u ? 10u : 9u, pwp = 1u << (pws - 9u);
    const bool four = L.colours == 0u;
    const float gx = B.kx * 256.0f / float(zx), gy = B.ky * 256.0f / float(L.zy);  // a plane dot in the buffer's
    const std::uint32_t px0 = sx >> 8, py0 = sy >> 8;
    const float ox = float(sx & 0x7ffu) / 256.0f, oy = float(sy & 0x7ffu) / 256.0f;  // within the first cell
    const int cols = int((std::uint32_t(B.w) * zx + (sx & 0x7ffu) + 0x7ffu) >> 11);
    const int rows = int((std::uint32_t(y1 - y0) * L.zy + (sy & 0x7ffu) + 0x7ffu) >> 11);
    if (cols > 200 || rows > 130) return missing("zoom", zx), false;
    static std::int16_t xs[202];
    for (int i = 0; i <= cols; ++i) xs[i] = std::int16_t(std::floor((float(8 * i) - ox) * gx + 0.5f));
    const float ty = (float(y0) - top) * B.ky;
    int ya = int(std::floor(ty - oy * gy + 0.5f));
    for (int j = 0; j < rows; ++j) {
        const int yb = int(std::floor(ty + (float(8 * j + 8) - oy) * gy + 0.5f));
        const std::uint32_t py = ((py0 & ~7u) + std::uint32_t(j) * 8u) & ((2u << phs) - 1u),
                            ly = py & ((1u << phs) - 1u);
        const std::uint32_t mp = L.mp[py >> phs & 1u], row = ((ly & 511u) >> cs) * cpr, prow = (ly >> 9) * pwp;
        for (int i = 0; i < cols; ++i) {
            const std::uint32_t px = ((px0 & ~7u) + std::uint32_t(i) * 8u) & ((2u << pws) - 1u),
                                lx = px & ((1u << pws) - 1u);
            std::uint32_t map = std::uint32_t(L.map_hi) << 6 | (mp >> ((px >> pws & 1u) * 8u) & 63u);
            if (L.plsz & 1u) map &= ~1u;
            if (L.plsz >= 2u) map &= ~2u;
            const std::uint32_t pn =
                ((map + prow + (lx >> 9)) * page_bytes + (row + ((lx & 511u) >> cs)) * wb) & 0x7ffffu;
            B.pages[pn >> 17] |= 1u << (pn >> 12 & 31u);
            const std::uint32_t w0 = std::uint32_t(vram[pn] << 8 | vram[pn + 1]);
            std::uint32_t pal, ch, flip;
            if (!L.one_word) {
                flip = w0 >> 14 & 3u, pal = w0 & 0x7fu, ch = std::uint32_t(vram[pn + 2] << 8 | vram[pn + 3]) & 0x7fffu;
            } else {
                const std::uint32_t s = L.pncn & 31u;
                pal = four ? (w0 >> 12 & 15u) | (L.pncn >> 5 & 7u) << 4 : (w0 >> 12 & 7u) << 4;
                if (!(L.pncn >> 14 & 1u)) {
                    flip = w0 >> 10 & 3u;
                    const std::uint32_t cn = w0 & 0x3ffu;
                    ch = L.char_size ? (s >> 2) << 12 | cn << 2 | (s & 3u) : s << 10 | cn;
                } else {
                    flip = 0;
                    const std::uint32_t cn = w0 & 0xfffu;
                    ch = L.char_size ? (s >> 4) << 14 | cn << 2 | (s & 3u) : (s >> 2) << 12 | cn;
                }
            }
            if (L.char_size) {  // the quarter of a 16 x 16 character, before its flips
                const std::uint32_t qx = (lx >> 3 & 1u) ^ (flip & 1u), qy = (ly >> 3 & 1u) ^ (flip >> 1);
                ch += (qy * 2u + qx) * (four ? 1u : 2u);
            }
            ch &= 0x3fffu;
            std::uint32_t key, c;
            if (four) {
                if (!(g_cell4[ch] & kUsed)) convert4(vram, int(ch));
                if (L.transparent && (g_cell4[ch] & kEmpty)) continue;
                key = (ch >> 12) * 128u + (pal & 127u) + (g_cell4[ch] & kHalved ? unsigned(kMeshKey) : 0u),
                c = ch & 4095u;
            } else {
                const int s = slot8(vram, ch);
                if (s < 0) {
                    missing("8-bit cells", ch);
                    continue;
                }
                if (L.transparent && (g_cell8[s] & kEmpty)) continue;
                pal = pal >> 4 & 7u,
                key = (4u + (std::uint32_t(s) >> 12)) * 128u + pal + (g_cell8[s] & kHalved ? unsigned(kMeshKey) : 0u),
                c = std::uint32_t(s) & 4095u;
            }
            if (n >= kLayerVtx / 2) return missing("cells", unsigned(n)), true;
            B.pal_used[key & 127u] = true;
            g_cells[n++] = {std::uint16_t(key), std::uint16_t(c),  xs[i], std::int16_t(ya), xs[i + 1],
                            std::int16_t(yb),   std::uint8_t(flip)};
        }
        ya = yb;
    }
    return true;
}

static void build_layer(int k, const Layer& L, const std::uint8_t* vram, int w, int h, float kx, float ky, float top) {
    Built& B = g_built[k];
    const auto& m = *sat::g_machine_ptr;
    if (B.ok && B.from == L && B.w == w && B.h == h && B.kx == kx && B.ky == ky && B.cells == g_cells_gen) {
        bool same = true;  // (its maps and its line table unwritten)
        for (int p = 0; p < 128 && same; ++p)
            if (B.pages[p >> 5] >> (p & 31) & 1u) same = m.display_page[std::size_t(p)] <= B.gen;
        if (same) return;
    }
    B.from = L, B.ok = true, B.w = w, B.h = h, B.kx = kx, B.ky = ky;
    B.batches.clear(), B.strips.clear(), B.ncells = 0, B.colours = 0;
    std::fill(B.pages, B.pages + 4, 0u), std::fill(B.pal_used, B.pal_used + 128, false);
    B.gen = m.display_gen;
    if (L.colours > 1u) return missing("cell colours", L.colours);
    NbgVtx* const vtx = g_nv[k];
    int nv = 0;
    const int step = L.line_scroll ? 1 << L.line_step : h;
    std::uint32_t entry = L.line_table;
    std::uint32_t lx = 0, ly = 0, lz = L.zx;
    int y = 0;
    static std::uint16_t count[kKeys];
    static std::uint32_t pos[kKeys];
    while (y < h) {
        int y1 = std::min(h, y + step);
        if (L.line_scroll) {
            const auto next = [&] {
                std::uint32_t x = 0, yy = 0, z = L.zx;
                const auto take = [&](std::uint32_t mask) {
                    const std::uint32_t a = entry & 0x7ffffu;
                    B.pages[a >> 17] |= 1u << (a >> 12 & 31u);
                    entry += 4;
                    return (vr16(vram, a) << 16 | vr16(vram, a + 2)) >> 8 & mask;
                };
                if (L.line_scroll & 2u) x = take(0x7ffffu);
                if (L.line_scroll & 4u) yy = take(0x7ffffu);
                if (L.line_scroll & 8u) z = take(0x7ffu);
                return std::array<std::uint32_t, 3>{x, yy, z ? z : 256u};
            };
            const auto e = next();
            lx = e[0], ly = e[1], lz = e[2];
            while (y1 < h) {  // (entries alike: one strip)
                const std::uint32_t was = entry;
                if (next() != e || (L.line_scroll & 4u)) {
                    entry = was;
                    break;
                }
                y1 = std::min(h, y1 + step);
            }
        }
        const std::uint32_t sy = L.sy + ly + std::uint32_t(y) * L.zy;
        int n = 0;
        if (!scan_cells(L, B, vram, y, y1, (L.sx + lx) & 0x7ffffu, sy & 0x7ffffu, lz, top, n)) break;
        if (nv + 2 * n > kLayerVtx) {
            missing("corners", unsigned(nv));
            break;
        }
        std::memset(count, 0, sizeof count);
        for (int i = 0; i < n; ++i) ++count[g_cells[i].key];
        Strip s{std::int16_t(y), std::int16_t(y1), std::uint16_t(B.batches.size()), 0};
        for (int key = 0; key < kKeys; ++key) {
            if (!count[key]) continue;
            pos[key] = std::uint32_t(nv);
            B.batches.push_back({std::uint16_t(key), std::uint16_t(count[key] * 2), std::uint32_t(nv)});
            nv += count[key] * 2, ++s.count;
        }
        for (int i = 0; i < n; ++i) {
            const Cell& c = g_cells[i];
            NbgVtx* const a = &vtx[pos[c.key]];
            pos[c.key] += 2;
            std::uint16_t u0 = std::uint16_t((c.c & 63) * 8), v0 = std::uint16_t((c.c >> 6) * 8),
                          u1 = std::uint16_t(u0 + 8), v1 = std::uint16_t(v0 + 8);
            if (c.flip & 1) std::swap(u0, u1);
            if (c.flip & 2) std::swap(v0, v1);
            a[0] = {u0, v0, c.x0, c.y0, 0}, a[1] = {u1, v1, c.x1, c.y1, 0};
        }
        B.ncells += n;
        B.strips.push_back(s);
        y = y1;
    }
    B.cells = g_cells_gen;
    if (nv) sceKernelDcacheWritebackRange(vtx, unsigned(nv) * unsigned(sizeof(NbgVtx)));
}

// ---- A layer without line scroll, by its map's rows ----
// A row of the whole map (both planes across) as runs of cells that lie side by side in the atlas too: kept while the
// VRAM its map words lie in is unwritten, or written with the same words. A picture (a sky) becomes a few long runs,
// and scrolling it only moves them; a screen of text is read again only where a word changed.
struct Run {
    std::uint16_t x, n, key, c;  // first column and cells; atlas page * 128 + palette; the first cell's place there
    std::uint8_t flip, solid;    // solid: one cell of one colour, over all of the run
};
struct MapRow {
    std::uint32_t gen = 0, hash = 0;
    std::uint16_t first = 0, count = 0;
    bool ok = false;
};
struct MapRows {
    Layer from;  // what the runs depend on (the rest at its default)
    std::uint32_t cells = ~0u;
    MapRow rows[256];
    std::vector<Run> pool;
    int read = 0;                 // rows read since the last tidying
    int tidied = 0;               // times the 8-bit cells were put in order for this map
    bool changed = true;          // a row was read again since the corners were made
    std::uint32_t pages[4] = {};  // the pages of VRAM the rows last looked at lie in, a bit each
    std::uint32_t gen = 0;        // the display_gen they were looked at with
    int y0 = -1, seen = 0;        // those rows
};
static MapRows g_maps[4];
constexpr std::size_t kPool = 14000;

// Row `r` of the map (8 dots each). False: the pool is full.
static bool map_row(MapRows& M, const Layer& L, const std::uint8_t* vram, int r) {
    const bool panel = &M == &g_maps[2];
    MapRow& R = M.rows[r];
    const auto& m = *sat::g_machine_ptr;
    const std::uint32_t cs = L.char_size ? 4u : 3u, cpr = L.char_size ? 32u : 64u, wb = L.one_word ? 2u : 4u;
    const std::uint32_t page_bytes = cpr * cpr * wb, pws = (L.plsz & 1u) ? 10u : 9u, phs = L.plsz >= 2u ? 10u : 9u;
    const std::uint32_t py = std::uint32_t(r) * 8u, ly = py & ((1u << phs) - 1u), mp = L.mp[py >> phs & 1u];
    const std::uint32_t prow = (ly >> 9) << (pws - 9u), row = ((ly & 511u) >> cs) * cpr, pages = 2u << (pws - 9u);
    std::uint32_t at[4], gen = 0;
    for (std::uint32_t q = 0; q < pages; ++q) {
        const std::uint32_t lx = (q << 9) & ((1u << pws) - 1u), plane = (q << 9) >> pws;
        std::uint32_t map = std::uint32_t(L.map_hi) << 6 | (mp >> (plane * 8u) & 63u);
        if (L.plsz & 1u) map &= ~1u;
        if (L.plsz >= 2u) map &= ~2u;
        at[q] = ((map + prow + (lx >> 9)) * page_bytes + row * wb) & 0x7ffffu;
        gen = std::max(gen, m.display_page[at[q] >> 12]);
        M.pages[at[q] >> 17] |= 1u << (at[q] >> 12 & 31u);
    }
    if (R.ok && gen <= R.gen) return true;
    std::uint32_t hash = 2166136261u;
    for (std::uint32_t q = 0; q < pages; ++q) {
        const auto* const w = reinterpret_cast<const std::uint32_t*>(vram + at[q]);
        for (std::uint32_t i = 0; i < cpr * wb / 4u; ++i) hash = (hash ^ w[i]) * 16777619u, hash ^= hash >> 15;
    }
    if (R.ok && hash == R.hash) return R.gen = m.display_gen, true;
    M.changed = true, ++M.read;
    R.first = std::uint16_t(M.pool.size()), R.count = 0, R.hash = hash, R.gen = m.display_gen, R.ok = true;
    const bool four = L.colours == 0u;
    const std::uint32_t s = L.pncn & 31u;
    Run run{0, 0, 0, 0, 0, 0};
    const auto close = [&] {
        if (run.n) M.pool.push_back(run), ++R.count, run.n = 0;
    };
    for (std::uint32_t q = 0; q < pages; ++q) {
        for (std::uint32_t i = 0; i < 64u; ++i) {
            const std::uint32_t pn = at[q] + (i >> (cs - 3u)) * wb, w0 = std::uint32_t(vram[pn] << 8 | vram[pn + 1]);
            std::uint32_t pal, ch, flip;
            if (!L.one_word) {
                flip = w0 >> 14 & 3u, pal = w0 & 0x7fu, ch = std::uint32_t(vram[pn + 2] << 8 | vram[pn + 3]) & 0x7fffu;
            } else {
                pal = four ? (w0 >> 12 & 15u) | (L.pncn >> 5 & 7u) << 4 : (w0 >> 12 & 7u) << 4;
                if (!(L.pncn >> 14 & 1u)) {
                    flip = w0 >> 10 & 3u;
                    const std::uint32_t cn = w0 & 0x3ffu;
                    ch = L.char_size ? (s >> 2) << 12 | cn << 2 | (s & 3u) : s << 10 | cn;
                } else {
                    flip = 0;
                    const std::uint32_t cn = w0 & 0xfffu;
                    ch = L.char_size ? (s >> 4) << 14 | cn << 2 | (s & 3u) : (s >> 2) << 12 | cn;
                }
            }
            if (L.char_size) {  // the quarter of a 16 x 16 character, before its flips
                const std::uint32_t qx = (i & 1u) ^ (flip & 1u), qy = (ly >> 3 & 1u) ^ (flip >> 1);
                ch += (qy * 2u + qx) * (four ? 1u : 2u);
            }
            ch &= 0x3fffu;
            std::uint32_t key, c;
            bool solid = false;
            if (four) {
                if (!(g_cell4[ch] & kUsed) || (panel && !(g_cell4[ch] & kMeshLayer))) convert4(vram, int(ch), panel);
                if (L.transparent && (g_cell4[ch] & kEmpty)) {
                    close();
                    continue;
                }
                key = (ch >> 12) * 128u + (pal & 127u) + (g_cell4[ch] & kHalved ? unsigned(kMeshKey) : 0u),
                c = ch & 4095u;
            } else {
                const int slot = slot8(vram, ch);
                if (slot < 0) {
                    missing("8-bit cells", ch), close();
                    continue;
                }
                if (L.transparent && (g_cell8[slot] & kEmpty)) {
                    close();
                    continue;
                }
                key = (4u + (std::uint32_t(slot) >> 12)) * 128u + (pal >> 4 & 7u) +
                      (g_cell8[slot] & kHalved ? unsigned(kMeshKey) : 0u),
                c = std::uint32_t(slot) & 4095u;
                solid = g_cell8[slot] & kSolid;
            }
            const std::uint32_t x = q * 64u + i;
            if (run.n && run.key == key &&
                (run.solid
                     ? solid && c == run.c
                     : !solid && run.flip == flip && !(flip & 1u) && c == std::uint32_t(run.c) + run.n && (c & 63u))) {
                ++run.n;
                continue;
            }
            close();
            run = {std::uint16_t(x), 1, std::uint16_t(key), std::uint16_t(c), std::uint8_t(flip), std::uint8_t(solid)};
        }
    }
    close();
    return M.pool.size() < kPool;
}

static void build_map_layer(int k, const Layer& L, const std::uint8_t* vram, int w, int h, float kx, float ky,
                            float top) {
    Built& B = g_built[k];
    MapRows& M = g_maps[k];
    Layer key = L;
    key.sx = key.sy = 0, key.zx = key.zy = 256, key.offset = 0, key.craof = 0;
    const auto anew = [&] {
        M.from = key, M.pool.clear(), M.changed = true;
        for (MapRow& r : M.rows) r.ok = false;
    };
    if (!(key == M.from)) M.tidied = 0;
    if (!(key == M.from) || M.cells != g_cells_gen) anew();
    const std::uint32_t pws = (L.plsz & 1u) ? 10u : 9u, phs = L.plsz >= 2u ? 10u : 9u;
    const int plane_w = 2 << pws, map_rows = (2 << phs) / 8;
    const int y0 = int(L.sy >> 11), rows = int((std::uint32_t(h) * L.zy + (L.sy & 0x7ffu) + 0x7ffu) >> 11);
    if (rows > 200) return missing("zoom", L.zy);
    const auto& m = *sat::g_machine_ptr;
    bool still = !M.changed && key == M.from && M.cells == g_cells_gen && M.y0 == y0 &&
                 M.seen == rows;  // (no page of theirs written since)
    for (int i = 0; i < 4 && still; ++i)
        for (std::uint32_t b = M.pages[i]; b && still; b &= b - 1)
            still = m.display_page[std::size_t(i * 32 + __builtin_ctz(b))] <= M.gen;
    if (!still) std::fill(M.pages, M.pages + 4, 0), M.gen = m.display_gen, M.y0 = y0, M.seen = rows;
    for (int j = still ? rows : 0, again = 0; j < rows; ++j) {
        if (map_row(M, L, vram, (y0 + j) & (map_rows - 1))) continue;
        if (again++) return missing("runs", unsigned(M.pool.size()));
        anew(), j = -1;  // (the rows read again and again have filled it: only those in sight, from the start)
    }
    M.cells = g_cells_gen;  // (cells read for the first time do not move the others)
    const bool same = B.ok && B.from == L && B.w == w && B.h == h && B.kx == kx && B.ky == ky && !M.changed;
    if (same) return;
    M.changed = false, ++B.made;
    B.from = L, B.ok = true, B.w = w, B.h = h, B.kx = kx, B.ky = ky;
    B.batches.clear(), B.strips.clear(), B.ncells = 0, B.colours = 0;
    std::fill(B.pal_used, B.pal_used + 128, false);
    if (L.colours > 1u) return missing("cell colours", L.colours);

    // The runs in sight, counted by texture page and palette, then their corners put down in that order.
    struct Piece {
        std::int16_t x0, x1;
        std::uint16_t key, c;
        std::uint8_t flip, row, len;
    };
    static Piece pieces[kLayerVtx / 2];
    static std::int16_t ys[202], xs[260];
    static std::uint16_t count[kKeys];
    static std::uint32_t pos[kKeys];
    std::uint16_t keys[64];
    int nkeys = 0, n = 0;
    const float gx = kx * 256.0f / float(L.zx), gy = ky * 256.0f / float(L.zy);
    const float oy = float(L.sy & 0x7ffu) / 256.0f, sx = float(L.sx) / 256.0f;
    for (int j = 0; j <= rows; ++j) ys[j] = std::int16_t(std::floor((float(8 * j) - oy) * gy - top * ky + 0.5f));
    const int c0 = int(L.sx >> 11),
              c1 = int((std::uint32_t(w) * L.zx + L.sx + 0x7ffu) >> 11);  // columns in sight, unwrapped
    const int cols = plane_w / 8;
    if (c1 - c0 > 256) return missing("zoom", L.zx);
    for (int i = c0; i <= c1; ++i) xs[i - c0] = std::int16_t(int((float(8 * i) - sx) * gx + 1024.5f) - 1024);
    for (int j = 0; j < rows; ++j) {
        const MapRow& R = M.rows[(y0 + j) & (map_rows - 1)];
        for (const Run *q = &M.pool[0] + R.first, *e = q + R.count; q < e; ++q) {
            for (int at = int(q->x) + (c0 / cols) * cols; at < c1; at += cols) {
                const int a = std::max(at, c0), b = std::min(at + int(q->n), c1);
                if (a >= b) continue;
                if (n >= kLayerVtx / 2) {
                    missing("cells", unsigned(n));
                    break;
                }
                if (!count[q->key]) {
                    if (nkeys == 64) {
                        missing("palettes", unsigned(nkeys));
                        break;
                    }
                    keys[nkeys++] = q->key;
                }
                count[q->key] = std::uint16_t(count[q->key] + 2);
                pieces[n++] = {xs[a - c0],
                               xs[b - c0],
                               q->key,
                               std::uint16_t(q->solid ? q->c : q->c + (a - at)),
                               q->flip,
                               std::uint8_t(j),
                               std::uint8_t(q->solid ? 1 : b - a)};
                B.ncells += b - a;
            }
        }
    }
    // A picture whose cells lie about in the atlas (its slots given to an earlier screen): in order from the next frame
    // on.
    if (M.read > 200 && M.tidied > 2) M.tidied = 0;
    if (L.colours == 1u && n > 400 && n * 4 > B.ncells && M.tidied < 2) g_sort8 = true, ++M.tidied, M.read = 0;
    std::sort(keys, keys + nkeys);
    std::uint32_t nv = 0;
    for (int i = 0; i < nkeys; ++i) {
        const std::uint16_t q = keys[i];
        B.pal_used[q & 127u] = true;
        B.batches.push_back({q, count[q], nv});
        pos[q] = nv, nv += count[q], count[q] = 0;
    }
    B.strips.push_back({0, std::int16_t(h), 0, std::uint16_t(nkeys)});
    NbgVtx* const vtx = g_nv[k];
    for (int i = 0; i < n; ++i) {
        const Piece& c = pieces[i];
        NbgVtx* const a = &vtx[pos[c.key]];
        pos[c.key] += 2;
        std::uint16_t u0 = std::uint16_t((c.c & 63) * 8), v0 = std::uint16_t((c.c >> 6) * 8),
                      u1 = std::uint16_t(u0 + 8 * c.len), v1 = std::uint16_t(v0 + 8);
        if (c.flip & 1) std::swap(u0, u1);
        if (c.flip & 2) std::swap(v0, v1);
        a[0] = {u0, v0, c.x0, ys[c.row], 0}, a[1] = {u1, v1, c.x1, ys[c.row + 1], 0};
    }
    if (nv) sceKernelDcacheWritebackRange(vtx, nv * unsigned(sizeof(NbgVtx)));
}

static void layer_palettes(int k) {
    Built& B = g_built[k];
    if (B.colours == g_colour_gen) return;
    B.colours = g_colour_gen;
    const Layer& L = B.from;
    const int size = L.colours == 0u ? 16 : 256, n = L.colours == 0u ? 128 : 8;
    const std::uint16_t* const cram = g_cram[L.offset];
    for (int p = 0; p < n; ++p) {
        if (!B.pal_used[p]) continue;
        std::uint16_t* const d = &g_nclut[k][p * size];
        const std::uint32_t base = (std::uint32_t(L.craof) << 8) + std::uint32_t(p * size);
        for (int i = 0; i < size; ++i) d[i] = cram[(base + std::uint32_t(i)) & 0x7ffu];
        if (g_tone && k == 1)
            for (int i = 0; i < size; ++i) d[i] = tone_sky(d[i]);  // (NBG1: the sky)
        if (L.transparent) d[0] = 0;
    }
    sceKernelDcacheWritebackRange(g_nclut[k], sizeof g_nclut[k]);
}

// A bitmap screen as textures: 512 dots across each, converted when its VRAM or the colours changed.
struct Bitmap {
    std::vector<std::uint8_t> store;
    std::uint8_t* tex = nullptr;  // aligned
    Layer from;
    std::uint32_t gen = 0, colours = 0;
    bool ok = false;
};
static Bitmap g_bmp[2];
static bool build_bitmap(int k, const Layer& L, const std::uint8_t* vram) {
    if (k > 1) return false;
    Bitmap& b = g_bmp[k];
    if (L.colours > 4u || L.colours == 2u) return missing("bitmap colours", L.colours), false;
    const int bpp = L.colours == 0u ? 4 : L.colours == 1u ? 8 : 16;
    const int src_bytes = L.bmp_w * L.bmp_h * (L.colours == 4u ? 32 : bpp) / 8, out_bytes = L.bmp_w * L.bmp_h * bpp / 8;
    const auto& m = *sat::g_machine_ptr;
    bool same = b.ok && b.from.bmp_base == L.bmp_base && b.from.bmp_w == L.bmp_w && b.from.bmp_h == L.bmp_h &&
                b.from.colours == L.colours && b.from.transparent == L.transparent && b.from.offset == L.offset;
    if (same && L.colours >= 3u) same = b.colours == g_colour_gen;
    if (same)
        for (std::uint32_t p = L.bmp_base >> 12; p <= (L.bmp_base + std::uint32_t(src_bytes) - 1) >> 12 && same; ++p)
            same = m.display_page[p & 127u] <= b.gen;
    if (same) return b.from = L, true;
    if (b.store.size() < std::size_t(out_bytes) + 64) {
        b.store.assign(std::size_t(out_bytes) + 64, 0);
        b.tex = reinterpret_cast<std::uint8_t*>((reinterpret_cast<std::uintptr_t>(b.store.data()) + 63) &
                                                ~std::uintptr_t(63));
    }
    const Offset& o = g_offset[L.offset];
    // Rows of 512 dots; a 1024-dot bitmap as its left half, then its right half.
    const int halves = L.bmp_w / 512, src_row = src_bytes / L.bmp_h, row = 512 * bpp / 8;
    for (int half = 0; half < halves; ++half)
        for (int y = 0; y < L.bmp_h; ++y) {
            const std::uint32_t at = L.bmp_base + std::uint32_t(y * src_row + half * (src_row / halves));
            std::uint8_t* const d = b.tex + (half * L.bmp_h + y) * row;
            if (L.colours <= 1u) {
                std::uint32_t x;
                for (int i = 0; i < row; i += 4)
                    std::memcpy(&x, vram + ((at + std::uint32_t(i)) & 0x7ffffu), 4), x = L.colours ? x : swap_nib(x),
                                                                                     std::memcpy(d + i, &x, 4);
            } else {
                auto* w = reinterpret_cast<std::uint16_t*>(d);
                for (int i = 0; i < 512; ++i) {
                    std::uint32_t v;
                    bool shown;
                    if (L.colours == 3u)
                        v = vr16(vram, at + std::uint32_t(i) * 2u), shown = (v & 0x8000u) != 0, v |= 0x8000u;
                    else {
                        const std::uint32_t hi = vr16(vram, at + std::uint32_t(i) * 4u),
                                            lo = vr16(vram, at + std::uint32_t(i) * 4u + 2u);
                        shown = (hi & 0x8000u) != 0;
                        v = 0x8000u | (lo & 0xffu) >> 3 | (lo >> 11) << 5 | ((hi & 0xffu) >> 3) << 10;
                    }
                    w[i] = shown || !L.transparent ? (L.offset ? offset555(std::uint16_t(v), o) : std::uint16_t(v))
                                                   : std::uint16_t(0);
                }
            }
        }
    sceKernelDcacheWritebackRange(b.tex, unsigned(out_bytes));
    b.from = L, b.gen = m.display_gen, b.colours = g_colour_gen, b.ok = true;
    return true;
}

static void nbg_state() {
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xff);
}
static void set_scissor(const Rect& r) { sceGuScissor(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0); }
static Rect scaled(const Rect& r, float kx, float ky, float top, const Rect& bound) {
    const auto X = [&](int v) { return std::clamp(int(std::floor(float(v) * kx + 0.5f)), bound.x0, bound.x1); };
    const auto Y = [&](int v) { return std::clamp(int(std::floor((float(v) - top) * ky + 0.5f)), bound.y0, bound.y1); };
    return {X(r.x0), Y(r.y0), X(r.x1), Y(r.y1)};
}

// Draws layer k into the current buffer (display dots times kx, ky; `bound`: the buffer).
namespace {
void set_blend(bool cc, std::uint32_t ratio, bool additive);
}
static void draw_layer(int k, const std::uint8_t* regs, int w, int h, float kx, float ky, float top, const Rect& bound,
                       bool additive) {
    Built& B = g_built[k];
    const Layer& L = g_layer[k];
    Rect rects[16];
    const int nr = window_rects(regs, L.wctl, w, h, rects, 16);
    if (!nr) return;
    nbg_state();
    if (L.bitmap) {
        const Bitmap& b = g_bmp[k];
        const int bpp = L.colours == 0u ? 4 : L.colours == 1u ? 8 : 16;
        sceGuTexMode(bpp == 4 ? GU_PSM_T4 : bpp == 8 ? GU_PSM_T8 : GU_PSM_5551, 0, 0, GU_FALSE);
        if (bpp < 16) {
            sceGuClutMode(GU_PSM_5551, 0, 0xff, 0);
            const int size = bpp == 4 ? 16 : 256;
            // (the list's memory is only word-aligned; the GE reads a palette from a multiple of 16 bytes)
            auto* clut = reinterpret_cast<std::uint16_t*>(
                (reinterpret_cast<std::uintptr_t>(sceGuGetMemory(size * 2 + 16)) + 15) & ~std::uintptr_t(15));
            const std::uint32_t base =
                (std::uint32_t(L.craof) << 8) + (bpp == 4 ? L.bmp_pal << 4 : (L.bmp_pal & 0x70u) << 4);
            for (int i = 0; i < size; ++i) clut[i] = g_cram[L.offset][(base + std::uint32_t(i)) & 0x7ffu];
            if (L.transparent) clut[0] = 0;
            sceGuClutLoad(size / 8, clut);
        }
        const float dx = float(L.zx) / 256.0f, dy = float(L.zy) / 256.0f;  // plane dots a display dot
        const float sx = std::fmod(float(L.sx) / 256.0f, float(L.bmp_w)),
                    sy = std::fmod(float(L.sy) / 256.0f, float(L.bmp_h));
        for (int r = 0; r < nr; ++r) {
            const Rect a = scaled(rects[r], kx, ky, top, bound);
            if (a.x1 <= a.x0 || a.y1 <= a.y0) continue;
            set_scissor(a);
            for (float py = -sy; py < float(h) * dy; py += float(L.bmp_h))
                for (float px = -sx; px < float(w) * dx; px += 512.0f) {
                    const int half = L.bmp_w == 1024 ? int((px + sx) / 512.0f) & 1 : 0;
                    sceGuTexImage(0, 512, L.bmp_h, 512, b.tex + half * L.bmp_h * (512 * bpp / 8));
                    sceGuTexFlush();
                    tex_rect(0, 0, 512, float(L.bmp_h), px / dx * kx, (py / dy - top) * ky, (px + 512.0f) / dx * kx,
                             ((py + float(L.bmp_h)) / dy - top) * ky);
                }
        }
        return;
    }
    if (B.batches.empty()) return;
    layer_palettes(k);
    const bool four = L.colours == 0u;
    sceGuTexMode(four ? GU_PSM_T4 : GU_PSM_T8, 0, 0, GU_FALSE);
    sceGuClutMode(GU_PSM_5551, 0, 0xff, 0);
    int page = -1, pal = -1;
    bool halved = false;
    for (int r = 0; r < nr; ++r) {
        const Rect a = scaled(rects[r], kx, ky, top, bound);
        for (const Strip& s : B.strips) {
            Rect c = a;
            if (B.strips.size() > 1) {
                const Rect t = scaled({0, s.y0, w, s.y1}, kx, ky, top, bound);
                c.y0 = std::max(c.y0, t.y0), c.y1 = std::min(c.y1, t.y1);
            }
            if (c.x1 <= c.x0 || c.y1 <= c.y0) continue;
            set_scissor(c);
            for (int i = s.first; i < s.first + s.count; ++i) {
                const Batch& b = B.batches[std::size_t(i)];
                if (const int q = b.key & 127; q != pal) {
                    pal = q;
                    if (four)
                        sceGuClutLoad(2, &g_nclut[k][q * 16]);
                    else
                        sceGuClutLoad(32, &g_nclut[k][q * 256]);
                }
                if (const bool half = b.key >= kMeshKey; half != halved) {
                    halved = half;
                    if (half)
                        set_blend(true, L.cc && !additive ? 31u - (31u - L.ratio) / 2u : 15u, false);
                    else
                        set_blend(L.cc, L.ratio, additive);
                }
                if (const int q = (b.key >> 7) % 6; q != page) {
                    page = q;
                    sceGuTexImage(0, 512, 512, 512, q < 4 ? static_cast<const void*>(g_atlas4[q]) : g_atlas8[q - 4]);
                }
                sceGuTexFlush();
                ge_draw(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D, b.count, &g_nv[k][b.first]);
            }
        }
    }
}

// ---- RBG0, the rotation screen: computed dot by dot on the CPU (slow; kept while nothing of it changes) -------------
struct Rbg0 {
    const std::uint8_t* regs = nullptr;
    const std::uint8_t* vram = nullptr;
    const std::uint8_t* cram = nullptr;
    bool on = false, transparent_code = true, bitmap = false, one_word = false;
    std::uint32_t colors = 0, char_size = 0, craof = 0, raplsz = 0, raovr = 0, plane_w = 512, plane_h = 512;
    std::uint32_t field_w = 2048, field_h = 2048, bmp_h = 256, bmp_base = 0, bmp_pal = 0, pncn = 0, map_hi = 0;
    std::uint32_t param = 0;
    int prio = 0, offset = 0;
    std::uint32_t mp[8] = {};
    std::array<RotationLine, kRotationLines> rot{};

    std::uint32_t reg(std::uint32_t off) const { return (std::uint32_t(regs[off]) << 8) | regs[off + 1]; }
    std::uint32_t v16(std::uint32_t a) const {
        a &= 0x7fffeu;
        return (std::uint32_t(vram[a]) << 8) | vram[a + 1];
    }
    std::uint32_t v8(std::uint32_t a) const { return vram[a & 0x7ffffu]; }
    std::uint32_t c16(std::uint32_t a) const {
        a &= 0xffeu;
        return (std::uint32_t(cram[a]) << 8) | cram[a + 1];
    }

    void setup(const Vdp2View& v) {
        regs = v.regs, vram = v.vram, cram = v.cram;
        on = false;
        if (!regs || !vram || !cram) return;
        if (!((reg(0x20) >> 4) & 1u) || (reg(0xfc) & 7u) == 0) return;  // RBG0 off / priority 0
        on = true;
        transparent_code = !((reg(0x20) >> 12) & 1u);
        const std::uint32_t chctlb = reg(0x2a);
        colors = (chctlb >> 12) & 7u, char_size = (chctlb >> 8) & 1u, bitmap = (chctlb >> 9) & 1u;
        bmp_h = ((chctlb >> 10) & 1u) ? 512u : 256u;
        craof = reg(0xe6) & 7u;
        prio = int(reg(0xfc) & 7u);
        offset = reg(0x110) >> 4 & 1u ? 1 + int(reg(0x112) >> 4 & 1u) : 0;
        const std::uint32_t rpmd = reg(0xb0) & 3u;
        param = rpmd == 1u ? 1u : 0u;
        const std::uint32_t plsz = reg(0x3a);
        raplsz = (plsz >> (8u + param * 4u)) & 3u, raovr = (plsz >> (10u + param * 4u)) & 3u;
        plane_w = (raplsz & 1u) ? 1024u : 512u, plane_h = raplsz >= 2u ? 1024u : 512u;
        field_w = plane_w * 4u, field_h = plane_h * 4u;
        map_hi = (reg(0x3e) >> (param * 4u)) & 7u;
        bmp_base = map_hi * 0x20000u;
        bmp_pal = (reg(0x2e) & 7u) << 4;
        pncn = reg(0x38), one_word = (pncn >> 15) & 1u;
        for (int i = 0; i < 8; ++i) mp[i] = reg(0x50u + param * 0x10u + std::uint32_t(i) * 2u);
        rotation_lines(regs, vram, rot, int(param));
    }

    std::uint16_t cram555(std::uint32_t index) const { return std::uint16_t(g_cram[offset][index & 0x7ffu] & 0x7fffu); }

    bool fetch(std::uint32_t base, std::uint32_t i, std::uint32_t palette, std::uint16_t& out) const {
        if (colors <= 2u) {
            std::uint32_t dot, index;
            if (colors == 0u) {
                const std::uint32_t b = v8(base + i / 2u);
                dot = (i & 1u) ? (b & 15u) : (b >> 4);
                index = (palette << 4) | dot;
            } else if (colors == 1u) {
                dot = v8(base + i);
                index = ((palette & 0x70u) << 4) | dot;
            } else {
                dot = v16(base + i * 2u) & 0x7ffu;
                index = dot;
            }
            if (dot == 0u && transparent_code) return false;
            out = cram555((craof << 8) + index);
            return true;
        }
        if (colors == 3u) {
            const std::uint32_t c = v16(base + i * 2u);
            if (!(c & 0x8000u) && transparent_code) return false;
            out = std::uint16_t(c & 0x7fffu);
            return true;
        }
        const std::uint32_t hi = v16(base + i * 4u), lo = v16(base + i * 4u + 2u);
        if (!(hi & 0x8000u) && transparent_code) return false;
        out = std::uint16_t(((lo & 0xffu) >> 3) | (((lo >> 8) >> 3) << 5) | (((hi & 0xffu) >> 3) << 10));
        return true;
    }

    // One dot at plane field point (fx, fy): false where nothing is shown. out: RGB555.
    bool dot(int fx, int fy, std::uint16_t& out) const {
        bool outside = fx < 0 || fy < 0 || std::uint32_t(fx) >= field_w || std::uint32_t(fy) >= field_h;
        if (raovr == 3u) outside = fx < 0 || fy < 0 || fx >= 512 || fy >= 512;
        if (outside && raovr >= 2u) return false;
        const std::uint32_t px = std::uint32_t(fx) & (field_w - 1u), py = std::uint32_t(fy) & (field_h - 1u);
        if (bitmap) return fetch(bmp_base, (py % bmp_h) * 512u + (px % 512u), bmp_pal, out);

        const std::uint32_t cells_per_row = char_size ? 32u : 64u;
        const std::uint32_t word_bytes = one_word ? 2u : 4u;
        const std::uint32_t page_bytes = cells_per_row * cells_per_row * word_bytes;
        const std::uint32_t plane = (py / plane_h) * 4u + (px / plane_w);
        std::uint32_t map = (map_hi << 6) | ((mp[plane / 2u] >> ((plane & 1u) * 8u)) & 63u);
        if (raplsz & 1u) map &= ~1u;
        if (raplsz >= 2u) map &= ~2u;
        const std::uint32_t lx = px % plane_w, ly = py % plane_h;
        const std::uint32_t page = (ly / 512u) * (plane_w / 512u) + (lx / 512u);
        const std::uint32_t cell_px = char_size ? 16u : 8u;
        const std::uint32_t cx = (lx % 512u) / cell_px, cy = (ly % 512u) / cell_px;
        const std::uint32_t pn = map * page_bytes + page * page_bytes + (cy * cells_per_row + cx) * word_bytes;

        const std::uint32_t w0 = v16(pn);
        std::uint32_t palette, charnum;
        bool hf, vf;
        if (!one_word) {
            const std::uint32_t w1 = v16(pn + 2u);
            vf = (w0 >> 15) & 1u, hf = (w0 >> 14) & 1u;
            palette = w0 & 0x7fu, charnum = w1 & 0x7fffu;
        } else {
            const std::uint32_t scn = pncn & 31u;
            palette = colors == 0u ? (((w0 >> 12) & 15u) | (((pncn >> 5) & 7u) << 4)) : (((w0 >> 12) & 7u) << 4);
            if (!((pncn >> 14) & 1u)) {
                vf = (w0 >> 11) & 1u, hf = (w0 >> 10) & 1u;
                const std::uint32_t cn = w0 & 0x3ffu;
                charnum = char_size == 0u ? ((scn << 10) | cn) : (((scn >> 2) << 12) | (cn << 2) | (scn & 3u));
            } else {
                vf = hf = false;
                const std::uint32_t cn = w0 & 0xfffu;
                charnum = char_size == 0u ? (((scn >> 2) << 12) | cn) : (((scn >> 4) << 14) | (cn << 2) | (scn & 3u));
            }
        }
        std::uint32_t ix = lx % cell_px, iy = ly % cell_px;
        if (hf) ix = cell_px - 1u - ix;
        if (vf) iy = cell_px - 1u - iy;
        const std::uint32_t cell = (iy / 8u) * 2u + (ix / 8u);
        const std::uint32_t units = colors == 0u ? 1u : colors == 1u ? 2u : colors <= 3u ? 4u : 8u;
        const std::uint32_t base = ((charnum + cell * units) * 0x20u) & 0x7ffffu;
        return fetch(base, (iy % 8u) * 8u + (ix % 8u), palette, out);
    }

    // The screen as a 512 x 256 texture (a display dot in two across and down in the high resolutions), over the
    // screen.
    void draw(const Vdp2View& v, int w, int h) {
        alignas(64) static std::uint16_t tex[512 * 256];
        static std::array<RotationLine, kRotationLines> last{};
        static std::uint32_t gen = 0, colours = 0;
        const int dx = w > 512 ? 2 : 1, dy = h > 256 ? 2 : 1, tw = w / dx, th = h / dy;
        if (gen != sat::g_machine_ptr->display_gen || colours != g_colour_gen ||
            std::memcmp(last.data(), rot.data(), sizeof last)) {
            gen = sat::g_machine_ptr->display_gen, colours = g_colour_gen, last = rot;
            for (int y = 0; y < th; ++y) {
                const RotationLine& l = rot[std::size_t(std::min(y * dy, kRotationLines - 1))];
                for (int x = 0; x < tw; ++x) {
                    std::uint16_t d = 0;
                    const std::uint32_t at = std::uint32_t(x * dx);
                    const bool shown = dot(std::int32_t(std::uint32_t(l.x0) + at * std::uint32_t(l.dx)) >> 16,
                                           std::int32_t(std::uint32_t(l.y0) + at * std::uint32_t(l.dy)) >> 16, d);
                    tex[y * 512 + x] = shown ? std::uint16_t(d | 0x8000u) : std::uint16_t(0);
                }
            }
            sceKernelDcacheWritebackRange(tex, sizeof tex);
        }
        (void)v;
        nbg_state();
        sceGuTexMode(GU_PSM_5551, 0, 0, GU_FALSE);
        sceGuTexImage(0, 512, 256, 512, tex);
        sceGuTexFlush();
        tex_rect(0, 0, float(tw), float(th), 0, 0, float(kScreenWidth), float(kScreenHeight));
    }
};
static Rbg0 g_rbg;

// ---- The picture --------------------------------------------------------------------------------------------------
PspStats g_psp_stats;

void psp_vdp1_list(const std::uint8_t* vram, std::uint16_t erase_word) {
    if (vram) v1_list(vram, erase_word);
}

namespace {
struct Frame {                   // what the picture is made for
    int w = 320, h = 224;        // the display
    int sw = 320, sh = 224;      // the sprite layer's dots over it
    float top = 0, lines = 224;  // the display lines that fill the screen
} g_frame;

void update_colours(const Vdp2View& v) {
    const auto reg = [&v](std::uint32_t o) { return std::uint32_t(v.regs[o] << 8 | v.regs[o + 1]); };
    static std::uint32_t seen_cram = ~0u;
    static std::uint32_t seen_mode = ~0u;
    const std::uint32_t mode = reg(0x0e) >> 12 & 3u, gen = sat::g_machine_ptr->display_cram_gen;
    bool changed = false;
    static bool made[3] = {true, false, false};
    if (gen != seen_cram || mode != seen_mode) {
        const std::uint8_t* const c = v.cram;
        const std::uint32_t mask = mode == 1u ? 0x7ffu : 0x3ffu;
        static std::uint32_t was[1024];
        const bool all = mode != seen_mode;
        seen_cram = gen, seen_mode = mode;
        const auto put = [&](std::uint32_t i, std::uint16_t now) {  // (and through the offsets that are up to date)
            if (g_cram[0][i] == now) return;
            g_cram[0][i] = now, changed = true;
            for (int s = 1; s < 3; ++s)
                if (made[s]) g_cram[s][i] = offset555(now, g_offset[s]);
        };
        for (std::uint32_t k = 0; k < 1024u; ++k) {  // four bytes at a time
            std::uint32_t w;
            std::memcpy(&w, __builtin_assume_aligned(c + 4 * k, 4), 4);
            if (w == was[k] && !all) continue;
            was[k] = w;
            const std::uint8_t* const b = c + 4 * k;
            if (mode >= 2u) {
                const std::uint16_t now = std::uint16_t(0x8000u | b[3] >> 3 | (b[2] >> 3) << 5 | (b[1] >> 3) << 10);
                put(k, now), put(k + 1024u, now);
            } else {
                for (std::uint32_t j = 0; j < 2; ++j) {
                    const std::uint16_t now = std::uint16_t(0x8000u | std::uint32_t(b[2 * j]) << 8 | b[2 * j + 1]);
                    const std::uint32_t i = 2 * k + j;
                    if (i <= mask) put(i, now);
                    if (mode == 0u && i <= mask) put(i + 1024u, now);
                }
            }
        }
    }
    for (int s = 0; s < 2; ++s) {
        Offset o;
        const std::uint32_t b = s ? 0x11au : 0x114u;
        for (int k = 0; k < 3; ++k) o.c[k] = int(reg(b + 2u * std::uint32_t(k)) << 23) >> 23;  // 9 bits, signed
        if (!(o == g_offset[1 + s])) g_offset[1 + s] = o, made[1 + s] = false;
    }
    const std::uint32_t spctl = reg(0xe0);
    SpriteType t;
    t.rgb = spctl >> 5 & 1u;
    struct Kind {
        std::uint8_t ps, pm, cs, cm;
        std::uint16_t dc;
    };
    static constexpr Kind kKind[8] = {{14, 3, 11, 7, 0x7ff}, {13, 7, 11, 3, 0x7ff}, {14, 1, 11, 7, 0x7ff},
                                      {13, 3, 11, 3, 0x7ff}, {13, 3, 10, 7, 0x3ff}, {12, 7, 11, 1, 0x7ff},
                                      {12, 7, 10, 3, 0x3ff}, {12, 7, 9, 7, 0x1ff}};
    const Kind& q = kKind[spctl & 7u];
    if (spctl & 8u) missing("sprite type", spctl & 15u);
    t.pr_shift = q.ps, t.pr_mask = q.pm, t.cc_shift = q.cs, t.cc_mask = q.cm, t.dc_mask = q.dc;
    t.base = (reg(0xe6) >> 4 & 7u) << 8;
    if (reg(0x110) >> 6 & 1u) t.offset = 1 + int(reg(0x112) >> 6 & 1u);
    // Every layer through the same colour offset (a fade of the whole picture): done once over the finished picture.
    if (!(t == g_spr)) g_spr = t, changed = true;
    for (int s = 1; s < 3; ++s) {
        const bool used = g_spr.offset == s || g_layer[0].offset == s || g_layer[1].offset == s ||
                          g_layer[2].offset == s || g_layer[3].offset == s;
        if (!used || made[s]) continue;
        for (int i = 0; i < 2048; ++i) g_cram[s][i] = offset555(g_cram[0][i], g_offset[s]);
        made[s] = changed = true;
    }
    if (changed) ++g_colour_gen;
}

// The offset all of the picture goes through, or null: then each layer's own is in its colours.
const Offset* whole_offset(const Vdp2View& v) {
    const std::uint32_t on = std::uint32_t(v.regs[0x110] << 8 | v.regs[0x111]),
                        which = std::uint32_t(v.regs[0x112] << 8 | v.regs[0x113]);
    std::uint32_t shown = 0x20u;  // the back screen, the sprites, the layers
    if (g_v1.valid && g_v1ncmds) shown |= 0x40u;
    for (int k = 0; k < 4; ++k)
        if (g_layer[k].on) shown |= 1u << k;
    if (g_rbg.on) shown |= 0x10u;
    if ((on & shown) != shown) return nullptr;
    if ((which & shown) == 0) return &g_offset[1];
    if ((which & shown) == shown) return &g_offset[2];
    return nullptr;
}
void draw_offset(const Offset& o) {
    std::uint32_t add = 0, take = 0;
    for (int k = 0; k < 3; ++k) {
        if (o.c[k] > 0) add |= std::uint32_t(std::min(o.c[k], 255)) << (8 * k);
        if (o.c[k] < 0) take |= std::uint32_t(std::min(-o.c[k], 255)) << (8 * k);
    }
    sceGuDisable(GU_TEXTURE_2D);
    sceGuEnable(GU_BLEND);
    if (add)
        sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, 0xffffff, 0xffffff),
            fill_rect(0, 0, kScreenWidth, kScreenHeight, 0xff000000u | add);
    if (take)
        sceGuBlendFunc(GU_REVERSE_SUBTRACT, GU_FIX, GU_FIX, 0xffffff, 0xffffff),
            fill_rect(0, 0, kScreenWidth, kScreenHeight, 0xff000000u | take);
    sceGuDisable(GU_BLEND);
    sceGuEnable(GU_TEXTURE_2D);
}

// The back screen's colour at an address of its table.
std::uint32_t back_colour(const Vdp2View& v, std::uint32_t a) {
    const auto reg = [&v](std::uint32_t o) { return std::uint32_t(v.regs[o] << 8 | v.regs[o + 1]); };
    const int set = reg(0x110) >> 5 & 1u ? 1 + int(reg(0x112) >> 5 & 1u) : 0;
    std::uint16_t w = std::uint16_t(vr16(v.vram, a) | 0x8000u);
    if (set && g_offset[set].any()) w = offset555(w, g_offset[set]);
    if (g_tone) w = tone_sky(w);
    return abgr(w);
}

// ---- A race's sky ----
// It is a map of a thousand cells and more that only moves about: laid out once in video memory, a piece of the plane
// as high as the picture ever looks at, and brought from there to the screen in strips (as wide_close does). It is made
// anew when its cells, its map or its colours change, or when the picture looks further up or down than it reaches.
struct Plate {
    Layer layer;  // as it was built: the whole width, from line `y0` of the plane on
    std::uint32_t made = 0, colours = 0, hash = 0, back = 0;
    int y0 = 0;
} g_plate;

// Whether NBG1 can be shown so.
bool plate_fits(const Vdp2View& v, const Layer& L) {
    return L.on && !L.bitmap && !L.cc && !L.wctl && !L.line_scroll && L.colours == 1u && L.plsz == 0 && L.zx >= 128u &&
           L.zx <= 256u && L.zy == 256u && !(v.regs[0xac] & 0x80);
}
void to_screen() {  // draws go to the screen's buffer again
    sceGuDrawBufferList(GU_PSM_5650, reinterpret_cast<void*>(std::uintptr_t(g_draw_fb)), kBufWidth);
    sceGuSendCommandi(0x16, (kScreenHeight - 1) << 10 | (kScreenWidth - 1));
    sceGuScissor(0, 0, kScreenWidth, kScreenHeight);
}
// The plate for this picture; before atlas_write_back. True: plate_make has to follow it.
bool plate_update(const Vdp2View& v, const Layer& L) {
    Layer P = L;
    P.sx = 0, P.sy = g_plate.layer.sy, P.prio = 0, P.ratio = 0;
    const int y = int(L.sy >> 8);
    bool fresh = g_plate_ok && P == g_plate.layer && ((y - g_plate.y0) & 1023) + g_frame.h + 2 <= kPlateH;
    if (!fresh)
        g_plate.y0 = (y - (kPlateH - g_frame.h) / 2) & 1023 & ~7, P.sy = std::uint32_t(g_plate.y0) << 8,
        g_plate.layer = P;
    build_map_layer(1, P, v.vram, kPlateW, kPlateH, 1.0f, 1.0f, 0.0f);
    const Built& B = g_built[1];
    if (B.made != g_plate.made) {
        fresh = false, g_plate.made = B.made;
        std::memset(g_in_plate, 0, sizeof g_in_plate);
        for (const Batch& b : B.batches)
            for (const NbgVtx *a = &g_nv[1][b.first], *e = a + b.count; a < e; a += 2) {
                const int page = ((b.key >> 7) % 6 - 4) * 4096, row = std::min(a[0].v, a[1].v) / 8 * 64;
                for (int c = std::min(a[0].u, a[1].u) / 8, d = std::max(a[0].u, a[1].u) / 8; c < d; ++c) {
                    const int s = page + row + c;
                    g_in_plate[s >> 5] |= 1u << (s & 31);
                }
            }
    }
    if (g_plate.colours != g_colour_gen || !fresh) {
        layer_palettes(1);
        g_plate.colours = g_colour_gen;
        std::uint32_t h = 2166136261u;
        for (int p = 0; p < 8; ++p)
            if (B.pal_used[p])
                for (int i = 0; i < 256; i += 2)
                    h = (h ^
                         (std::uint32_t(g_nclut[1][p * 256 + i]) | std::uint32_t(g_nclut[1][p * 256 + i + 1]) << 16)) *
                        16777619u,
                    h ^= h >> 15;
        if (h != g_plate.hash) g_plate.hash = h, fresh = false;
    }
    const std::uint32_t back = back_colour(
        v, ((std::uint32_t(v.regs[0xad] & 7u)) << 16 | std::uint32_t(v.regs[0xae] << 8 | v.regs[0xaf])) * 2u);
    if (back != g_plate.back) g_plate.back = back, fresh = false;
    g_plate_ok = true;
    return !fresh;
}
void plate_make(const Vdp2View& v) {
    ++g_psp_stats.plates;
    sceGuDrawBufferList(GU_PSM_5650, reinterpret_cast<void*>(std::uintptr_t(kPlateOffset)), kPlateW);
    sceGuSendCommandi(0x16, (kPlateH - 1) << 10 | (kPlateW - 1));
    sceGuScissor(0, 0, kPlateW, kPlateH);
    sceGuDisable(GU_TEXTURE_2D);
    fill_rect(0, 0, kPlateW, kPlateH, g_plate.back);
    sceGuEnable(GU_TEXTURE_2D);
    const Layer keep = g_layer[1];
    g_layer[1] = g_plate.layer;
    draw_layer(1, v.regs, kPlateW, kPlateH, 1.0f, 1.0f, 0.0f, {0, 0, kPlateW, kPlateH}, false);
    g_layer[1] = keep;
    to_screen();
}
void plate_show(const Layer& L) {
    constexpr int kStrip = 40;  // some 60 dots of the plate: 120 bytes a line
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_BLEND);
    sceGuTexMode(GU_PSM_5650, 0, 0, GU_FALSE);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    const float zoom = float(L.zx) / 256.0f, step = float(g_frame.w) * zoom / float(kScreenWidth),
                from = float(L.sx & 0x3ffffu) / 256.0f;
    const float v0 = float((int(L.sy >> 8) - g_plate.y0) & 1023) + float(L.sy & 255u) / 256.0f + g_frame.top,
                v1 = v0 + g_frame.lines;
    const auto piece = [&](int x0, int x1, float round) {  // (`round`: the dots of the plane's turns before it)
        const float u0 = from + float(x0) * step - round, u1 = from + float(x1) * step - round;
        const int base = std::max(0, int(u0) - 1) & ~7;
        sceGuTexImage(0, 128, 512, kPlateW,
                      reinterpret_cast<const void*>(std::uintptr_t(0x04000000u + kPlateOffset + unsigned(base) * 2u)));
        sceGuTexFlush();
        tex_rect(u0 - float(base), v0, u1 - float(base), v1, float(x0), 0, float(x1), float(kScreenHeight));
    };
    float round = 0;
    for (int x = 0; x < kScreenWidth; x += kStrip) {
        while (from + float(x) * step - round >= float(kPlateW)) round += float(kPlateW);
        const float left = float(kPlateW) + round - from;  // (where the plane starts over)
        const int turn = int(std::ceil(left / step - 0.5f));
        if (turn > x && turn < x + kStrip)
            piece(x, turn, round), piece(turn, x + kStrip, round + float(kPlateW));
        else
            piece(x, x + kStrip, round);
    }
}

// The back screen: one colour, or a colour a line.
void draw_back(const Vdp2View& v, const Rect& to, float ky) {
    const auto reg = [&v](std::uint32_t o) { return std::uint32_t(v.regs[o] << 8 | v.regs[o + 1]); };
    const std::uint32_t at = ((reg(0xac) & 7u) << 16 | reg(0xae)) * 2u;
    const auto colour = [&](std::uint32_t a) { return back_colour(v, a); };
    sceGuDisable(GU_TEXTURE_2D);
    if (!(reg(0xac) & 0x8000u))
        fill_rect(to.x0, to.y0, to.x1, to.y1, colour(at));
    else {
        int y0 = to.y0, y = 0;
        std::uint32_t c = colour(at);
        for (y = 1; y <= g_frame.h; ++y) {  // (lines alike together)
            const std::uint32_t n = y < g_frame.h ? colour(at + 2u * std::uint32_t(y)) : ~c;
            if (n == c) continue;
            const int y1 = std::clamp(int(std::floor((float(y) - g_frame.top) * ky + 0.5f)), to.y0, to.y1);
            if (y1 > y0) fill_rect(to.x0, y0, to.x1, y1, c), y0 = y1;
            c = n;
        }
        if (y0 < to.y1) fill_rect(to.x0, y0, to.x1, to.y1, c);
    }
    sceGuEnable(GU_TEXTURE_2D);
}

// ---- The scroll screens' own-size buffer ----
// The chip keeps 8 KB of texture. Read across its whole width, a line of this buffer is far more than that, and every
// dot would be fetched again for each line: so it comes to the screen in strips, and of what lies over the polygons
// (some instruments, mostly nothing) only the tiles that hold something.
constexpr int kStripW = 20, kStrips = kScreenWidth / kStripW, kBandH = 8, kBands = kScreenHeight / kBandH;
bool g_wide_open = false, g_wide_solid = false, g_wide_16 = false;
std::uint64_t g_wide_used[kStrips];               // of each strip, the bands with something in them
void wide_mark(int x0, int y0, int x1, int y1) {  // dots of the buffer (the filter reaches one further)
    const float kx = float(kScreenWidth) / float(g_frame.w * kStripW),
                ky = float(kScreenHeight) / (g_frame.lines * float(kBandH));
    const int a = std::max(0, int(float(x0 - 1) * kx)), b = std::min(kStrips - 1, int(float(x1 + 1) * kx));
    const int c = std::max(0, int((float(y0 - 1) - g_frame.top) * ky)),
              d = std::min(kBands - 1, int((float(y1 + 1) - g_frame.top) * ky));
    if (b < a || d < c) return;
    const std::uint64_t m = (~std::uint64_t(0) >> (63 - (d - c))) << c;
    for (int i = a; i <= b; ++i) g_wide_used[i] |= m;
}
void wide_mark_layer(int k) {
    const Built& B = g_built[k];
    if (g_layer[k].bitmap) return wide_mark(0, 0, g_frame.w, g_frame.h);
    for (const Batch& b : B.batches) {
        const NbgVtx* v = &g_nv[k][b.first];
        int x0 = 0, y0 = 0, x1 = -1, y1 = 0;  // (neighbours on a line together)
        for (int i = 0; i + 1 < b.count; i += 2, v += 2) {
            if (v[0].y == y0 && v[1].y == y1 && v[0].x == x1) {
                x1 = v[1].x;
                continue;
            }
            if (x1 > x0) wide_mark(x0, y0, x1, y1);
            x0 = v[0].x, y0 = v[0].y, x1 = v[1].x, y1 = v[1].y;
        }
        if (x1 > x0) wide_mark(x0, y0, x1, y1);
    }
}
template <typename F>
void wide_tiles(F&& f) {  // f(strip, first band, bands) of all that is used
    for (int i = 0; i < kStrips; ++i) {
        std::uint64_t m = g_wide_used[i];
        while (m) {
            const int a = __builtin_ctzll(m), n = ~(m >> a) ? __builtin_ctzll(~(m >> a)) : 64;
            f(i, a, n);
            m = a + n >= 64 ? 0 : m >> (a + n) << (a + n);
        }
    }
}
// Draws go there from now on. `solid`: the picture starts with it (`deep`: some of it is mixed, 32 bits a dot, else the
// 16 of all colours here); else over nothing, where wide_mark said something comes.
void wide_open(bool solid, bool deep = true) {
    g_wide_16 = solid && !deep;
    sceGuDrawBufferList(g_wide_16 ? GU_PSM_5650 : GU_PSM_8888, reinterpret_cast<void*>(kWideOffset), kWideStride);
    sceGuSendCommandi(0x16, (kWideHeight - 1) << 10 | (kWideStride - 1));  // the drawing region
    sceGuScissor(0, 0, g_frame.w, g_frame.h);
    if (!g_wide_16) sceGuEnable(GU_STENCIL_TEST);  // (the stencil is the alpha of the dots drawn)
    sceGuStencilFunc(GU_ALWAYS, solid ? 0xff : 0, 0xff);
    sceGuStencilOp(GU_KEEP, GU_KEEP, GU_REPLACE);
    g_wide_open = true, g_wide_solid = solid;
    if (solid) return;
    sceGuDisable(GU_TEXTURE_2D);
    const float kx = float(g_frame.w * kStripW) / float(kScreenWidth),
                ky = g_frame.lines * float(kBandH) / float(kScreenHeight);
    wide_tiles([&](int i, int a, int n) {
        fill_rect(std::max(0, int(float(i) * kx) - 2), std::max(0, int(float(a) * ky + g_frame.top) - 2),
                  std::min(g_frame.w, int(float(i + 1) * kx) + 3),
                  std::min(g_frame.h, int(float(a + n) * ky + g_frame.top) + 3), 0);
    });
    sceGuEnable(GU_TEXTURE_2D);
}
void wide_close() {  // and that buffer over the screen
    if (!g_wide_open) return;
    g_wide_open = false;
    sceGuDisable(GU_STENCIL_TEST);
    to_screen();
    sceGuDisable(GU_ALPHA_TEST);
    sceGuTexMode(g_wide_16 ? GU_PSM_5650 : GU_PSM_8888, 0, 0, GU_FALSE);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuEnable(GU_TEXTURE_2D);
    if (!g_wide_solid) {  // (its empty dots are black: colours count by their alpha already)
        sceGuEnable(GU_BLEND);
        sceGuBlendFunc(GU_ADD, GU_FIX, GU_ONE_MINUS_SRC_ALPHA, 0xffffff, 0);
    }
    if (g_wide_solid) std::fill(g_wide_used, g_wide_used + kStrips, (std::uint64_t(1) << kBands) - 1);
    const float kx = float(g_frame.w * kStripW) / float(kScreenWidth),
                ky = g_frame.lines * float(kBandH) / float(kScreenHeight);
    const int half = g_frame.w / 2;  // (a texture reaches 512 dots: two halves)
    int at = -1;
    wide_tiles([&](int i, int a, int n) {
        const int k = i >= kStrips / 2;
        if (k != at) {
            at = k;
            sceGuTexImage(0, 512, 512, kWideStride,
                          reinterpret_cast<const void*>(
                              std::uintptr_t(0x04000000u + kWideOffset + unsigned(k * half) * (g_wide_16 ? 2u : 4u))));
            sceGuTexFlush();
        }
        tex_rect(float(i) * kx - float(k * half), float(a) * ky + g_frame.top, float(i + 1) * kx - float(k * half),
                 float(a + n) * ky + g_frame.top, float(i * kStripW), float(a * kBandH), float((i + 1) * kStripW),
                 float((a + n) * kBandH));
    });
    std::fill(g_wide_used, g_wide_used + kStrips, 0);
    sceGuDisable(GU_BLEND);
}
void set_blend(bool cc, std::uint32_t ratio, bool additive) {  // colour calculation: the layer over what is there
    if (!cc) {
        if (g_wide_open) sceGuStencilFunc(GU_ALWAYS, 0xff, 0xff);
        return sceGuDisable(GU_BLEND);
    }
    const std::uint32_t a = additive ? 255u : (31u - ratio) * 255u / 32u, b = additive ? 255u : 255u - a;
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, int(a * 0x010101u), int(b * 0x010101u));
    if (g_wide_open) sceGuStencilFunc(GU_ALWAYS, g_wide_solid ? 0xff : int(additive ? 0u : a), 0xff);
}
}  // namespace

static void mark_menu_text() {
    for (int i = 0; i < g_menu_texts; ++i) {
        const MenuText& t = g_menu_text[i];
        wide_mark(t.x - 6, t.y, t.x + int(std::strlen(t.text)) * t.step + 6, t.y + kMenuLetterH * t.tall);
    }
}
// The host's words (MenuText) into the own-size buffer.
static void draw_menu_text() {
    constexpr int kAcross = 20, kTexW = 256, kTexH = 32;  // letters a row of the texture
    alignas(64) static std::uint8_t tex[kTexW / 2 * kTexH];
    alignas(16) static std::uint16_t clut[2][16];
    static const auto rgb = [](int r, int g, int b) {
        return std::uint16_t(0x8000 | r >> 3 | (g >> 3) << 5 | (b >> 3) << 10);
    };
    static bool made = false;
    constexpr int kLetters = int(sizeof kMenuFont / sizeof kMenuFont[0]);
    static_assert(kLetters <= kAcross * (kTexH / kMenuLetterH));
    if (!made) {
        made = true;
        for (int c = 0; c < kLetters; ++c)
            for (int y = 0; y < kMenuLetterH; ++y)
                for (int x = 0; x < kMenuLetterW; ++x) {
                    const int tx = c % kAcross * kMenuLetterW + x, ty = c / kAcross * kMenuLetterH + y;
                    tex[ty * (kTexW / 2) + tx / 2] |=
                        std::uint8_t((kMenuFont[c][y] >> (2 * x) & 3u) << (tx & 1 ? 4 : 0));
                }
        clut[0][1] = rgb(60, 76, 94), clut[0][2] = rgb(120, 128, 136), clut[0][3] = rgb(168, 176, 176);
        clut[1][1] = rgb(200, 100, 120), clut[1][2] = rgb(224, 170, 184), clut[1][3] = rgb(232, 240, 240);
        sceKernelDcacheWritebackRange(tex, sizeof tex), sceKernelDcacheWritebackRange(clut, sizeof clut);
    }
    sceGuDisable(GU_TEXTURE_2D);
    for (int i = 0; i < g_menu_texts; ++i) {
        const MenuText& t = g_menu_text[i];
        const int n = int(std::strlen(t.text));
        fill_rect(t.x - 6, t.y, t.x + n * t.step + 6, t.y + kMenuLetterH * t.tall, t.lit ? 0xff2810a0u : 0xff301000u);
    }
    nbg_state();
    sceGuTexMode(GU_PSM_T4, 0, 0, GU_FALSE);
    sceGuClutMode(GU_PSM_5551, 0, 0xff, 0);
    sceGuTexImage(0, kTexW, kTexH, kTexW, tex);
    sceGuTexFlush();
    for (int i = 0; i < g_menu_texts; ++i) {
        const MenuText& t = g_menu_text[i];
        sceGuClutLoad(2, clut[t.lit]);
        for (int k = 0; t.text[k]; ++k) {
            const char* const at = std::strchr(kMenuLetters, t.text[k]);
            if (!at || t.text[k] == ' ') continue;
            const int c = int(at - kMenuLetters);
            const float u = float(c % kAcross * kMenuLetterW), w = float(c / kAcross * kMenuLetterH),
                        x = float(t.x + k * t.step), y = float(t.y);
            tex_rect(u, w, u + kMenuLetterW, w + kMenuLetterH, x, y, x + float(kMenuLetterW * t.step) * 0.1f,
                     y + float(kMenuLetterH * t.tall));
        }
    }
}

void psp_render_frame(const Vdp2View& v) {
    if (!g_gu_initialized) psp_init();
    psp_present();  // the GE must be done with the last list and buffers before they are rewritten
    g_psp_missing[0] = 0;
    sceGuStart(GU_DIRECT, g_display_list);
    GeWords::used = 0;
    if (g_ge_probe)
        for (unsigned& u : g_ge_part_us) u = 0;
    const auto finish = [] {
        ge_part(2), g_ge_probe = false;
        g_ge_from = unsigned(sceKernelGetSystemTimeWide()) | 1u;
        sceGuFinish();  // no sync here: the GE draws while the CPU runs the next field (psp_present)
        g_gu_pending = g_gu_drawing = true;
    };
    if (!v.regs || !v.vram || !v.cram || !(v.regs[0] & 0x80)) {  // the display off
        sceGuDisable(GU_TEXTURE_2D);
        fill_rect(0, 0, kScreenWidth, kScreenHeight, 0xff000000u);
        sceGuEnable(GU_TEXTURE_2D);
        return finish();
    }
    const auto reg = [&v](std::uint32_t o) { return std::uint32_t(v.regs[o] << 8 | v.regs[o + 1]); };
    display_size(v.regs, g_frame.w, g_frame.h);
    const bool hires = v.regs[1] >> 1 & 1u, interlaced = (v.regs[1] >> 6 & 3u) == 3u;
    g_frame.sw = hires ? g_frame.w / 2 : g_frame.w, g_frame.sh = interlaced ? g_frame.h / 2 : g_frame.h;
    g_frame.top = 0, g_frame.lines = float(g_frame.h);
    const bool wide = g_frame.w > 352 || g_frame.h > 256;

    for (int k = 0; k < 4; ++k) g_layer[k] = decode_layer(v.regs, k);
    g_rbg.setup(v);
    // (a race's screen: not the card that names the course before it, whose polygons are not shown)
    const bool polygons = ((reg(0xf0) | reg(0xf2) | reg(0xf4) | reg(0xf6)) & 0x0707u) != 0;
    if (const int tone = hires && !interlaced && polygons ? tone_now() : 0; tone != g_tone)
        g_tone = tone, ++g_colour_gen;
    update_colours(v);
    // The colour offset: over the finished picture when all of it goes through one, else in each layer's colours.
    static bool was_whole = false;
    const Offset* const whole = whole_offset(v);
    if (whole) {
        for (Layer& l : g_layer) l.offset = 0;
        if (g_spr.offset) g_spr.offset = 0, ++g_colour_gen;
    }
    was_whole = whole != nullptr;

    // Layers to draw, the lowest priority first; on a tie the sprites lie over RBG0, over NBG0 .. NBG3.
    struct Item {
        int prio, kind, levels;
    };  // kind: 0-3 NBG, 4 RBG0, 5 sprites
    Item items[16];
    int n = 0;
    for (int k = 3; k >= 0; --k)
        if (g_layer[k].on) items[n++] = {g_layer[k].prio, k, 0};
    if (g_rbg.on) items[n++] = {g_rbg.prio, 4, 0};
    unsigned by_prio[8] = {};
    const std::uint32_t sprite_regs[4] = {reg(0xf0), reg(0xf2), reg(0xf4), reg(0xf6)};
    if (g_v1.valid && g_v1ncmds) {
        const unsigned levels = v1_levels();
        for (unsigned l = 0; l < 8; ++l)
            if (levels >> l & 1u) by_prio[sprite_regs[l / 2] >> ((l & 1u) * 8u) & 7u] |= 1u << l;
        int used = 0;
        for (int p = 1; p < 8; ++p) used += by_prio[p] != 0;
        for (int p = 1; p < 8; ++p)
            if (by_prio[p]) items[n++] = {p, 5, used == 1 && !by_prio[0] ? 0xff : int(by_prio[p])};
        const float fx = float(kScreenWidth) / float(g_frame.sw),
                    fy = float(kScreenHeight) / (g_frame.lines * float(g_frame.sh) / float(g_frame.h));
        v1_ready(fx, fy, g_frame.top * float(g_frame.sh) / float(g_frame.h));
    }
    std::stable_sort(items, items + n, [](const Item& a, const Item& b) { return a.prio < b.prio; });

    // What the layers are drawn from.
    atlas_update(v.vram);
    const float sx = float(kScreenWidth) / float(g_frame.w), sy = float(kScreenHeight) / g_frame.lines;
    const float kx = wide ? 1.0f : sx, ky = wide ? 1.0f : sy, top = wide ? 0.0f : g_frame.top;
    // A race's sky alone under the polygons: from its plate.
    const bool sky = hires && !interlaced && g_frame.h <= 256 && n > 1 && items[0].kind == 1 && items[1].kind == 5 &&
                     plate_fits(v, g_layer[1]);
    bool make = false;
    if (!sky && wide) g_plate_ok = false;  // (its place may be drawn over)
    for (int k = 0; k < 4; ++k) {
        Layer& L = g_layer[k];
        if (!L.on) continue;
        if (L.bitmap)
            L.on = build_bitmap(k, L, v.vram);
        else {
            Layer key = L;  // (what does not move the cells)
            key.wctl = 0, key.prio = 0, key.cc = false, key.ratio = 0;
            if (sky && k == 1)
                make = plate_update(v, key);
            else if (key.line_scroll)
                build_layer(k, key, v.vram, g_frame.w, g_frame.h, kx, ky, top);
            else
                build_map_layer(k, key, v.vram, g_frame.w, g_frame.h, kx, ky, top);
            g_psp_stats.cells = k ? g_psp_stats.cells + unsigned(g_built[k].ncells) : unsigned(g_built[k].ncells);
        }
    }
    atlas_write_back();

    const Rect screen{0, 0, kScreenWidth, kScreenHeight}, own{0, 0, g_frame.w, g_frame.h};
    bool mixed = false;  // (some layer under the polygons is laid over another by halves)
    for (int i = 0; i < n && items[i].kind < 4; ++i) mixed |= g_layer[items[i].kind].on && g_layer[items[i].kind].cc;
    for (int k = 0; k < 4; ++k) mixed |= g_layer[k].on && g_layer[k].colours == 4u;
    if (sky) {
        if (make) plate_make(v);
        plate_show(g_layer[1]);
    } else if (wide)
        wide_open(true, mixed || g_menu_texts), draw_back(v, own, 1.0f);
    else
        draw_back(v, screen, sy);
    const bool additive = reg(0xec) >> 8 & 1u;
    bool over = false;  // (polygons lie under what comes)
    for (int i = sky ? 1 : 0; i < n; ++i) {
        const Item& it = items[i];
        if (it.kind == 5) {
            wide_close();
            ge_part(over ? 2 : 0), over = true;
            Rect rects[16];
            const std::uint32_t wctl = reg(0xd4) >> 8 & 0xffu;
            const int nr = window_rects(v.regs, wctl, g_frame.w, g_frame.h, rects, 16);
            for (int r = 0; r < nr; ++r)
                v1_draw(unsigned(it.levels), scaled(rects[r], sx, sy, g_frame.top, screen), it.levels == 0xff);
            ge_part(1);
            continue;
        }
        if (it.kind == 4) {
            wide_close();
            g_rbg.draw(v, g_frame.w, g_frame.h);
            continue;
        }
        const Layer& L = g_layer[it.kind];
        if (!L.on) continue;
        if (wide && !g_wide_open) {
            for (int j = i; j < n && items[j].kind < 4; ++j)
                if (g_layer[items[j].kind].on) wide_mark_layer(items[j].kind);
            mark_menu_text();
            wide_open(false);
        }
        set_blend(L.cc, L.ratio, additive);
        draw_layer(it.kind, v.regs, g_frame.w, g_frame.h, kx, ky, top, wide ? own : screen, additive);
        set_blend(false, 0, false);
        sceGuScissor(0, 0, wide ? g_frame.w : kScreenWidth, wide ? g_frame.h : kScreenHeight);
    }
    if (g_menu_texts && wide) {
        if (!g_wide_open) {
            mark_menu_text();
            wide_open(false);
        }
        set_blend(false, 0, false);
        draw_menu_text();
    }
    wide_close();
    sceGuScissor(0, 0, kScreenWidth, kScreenHeight);
    sceGuDisable(GU_ALPHA_TEST);
    if (whole && whole->any()) draw_offset(*whole);
    g_psp_stats.commands = unsigned(g_v1ncmds), g_psp_stats.textures = unsigned(g_v1uses.size()),
    g_psp_stats.layers = unsigned(n);
    finish();
}

}  // namespace spe::gfx
#endif  // SPE_PSP_GU
