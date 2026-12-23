// The 3D engine's inner work once more, for a PSP (m2e_fast.cpp): the slave's draw list (0x060D3DAC) model by model with
// its state in registers and the memory reached directly; what it leaves in the Saturn's memory (the VDP1 commands, the
// sort buckets, the draw state) is the same, word for word. The polygons that touch the near plane or the screen's edge
// go through the ported routines.
#pragma once

#include <cstdint>

namespace spe::game::m2e {

#if defined(__PSP__) || defined(SPE_FAST_WH)
#define SPE_M2E_FAST 1
inline bool g_on = true;  // (tests: off, the ported routines alone)
#else
#define SPE_M2E_FAST 0
inline constexpr bool g_on = false;
#endif

// How far the course is drawn, in units (a course block is about 35 long; the game's own list ends some 220 to 260 ahead);
// 0: as the game does. Set by the host. The last fifth of the way fades: a corner's opacity goes with its depth, so
// blocks and trackside objects come in out of nothing instead of popping up.
inline float g_far_limit = 0;
inline bool g_course = false;  // the pass that runs has drawn the course (0x06026B4E): its models fade
constexpr int kMoreBlocks = 10; // blocks put after each end of the game's list, when in reach
// The blocks put so in the last course drawn: what stands or drives on them is shown too (0x0601B25C).
inline int g_more[2 * kMoreBlocks] = {}, g_more_n = 0;
// Whether a block at the engine's current matrix can be seen within the limit.
bool block_in_reach();

// The vertices through the PSP's vector unit (m2e_vfpu.S), tried against the C once; 0 not tried, 1 in use, -1 not.
inline int g_vec = 0;

// One record of the draw list (56 bytes at `rec`). False, with nothing done: a model where this cannot reach.
bool draw_record(std::uint32_t rec);
// 0x060D3230's walk: the buckets' commands linked from the last bucket to the first.
// (`more`: 0x060D319E's, whose list goes on after the end command.)
bool link(std::uint32_t counts, std::uint32_t entries, int buckets, int stride, bool more = false);
// With gfx::direct on, the polygons drawn whole have no commands: a batch (0x060D332E .. 0x060D3378) copies only the others.
void batch_open();
bool batch_done(std::uint32_t dst, std::uint32_t src, int count);
void list_begin();  // 0x060D32D4: a new list
void list_reset();  // 0x060D3144: and nothing of the last ones is left
// The host's bytes of a word address in work RAM (either), or null.
const std::uint8_t* reach(std::uint32_t a);
// The point tests 0x060D342E and 0x060D3502: n packed points at `p` against the scaled position (x, z).
__attribute__((aligned(64))) bool outside(const std::uint8_t* p, std::int32_t x, std::int32_t z, int n);
// The cars' lights (gfx/lights.h): the car at `car` is about to be drawn with the engine's current matrix, its models the
// draw list's from the next one on; car_done: its last one is in.
void car_lamps(std::uint32_t car, bool mirror = false);
void car_done();
// Every near car's lamps, before the course they light is drawn (0x06026B4E's view): the player's too when its body is not.
void course_lamps();
// The list's commands are complete: where each car's lamps belong.
void lamps_place();
// A copy from work RAM to the VDP1's memory (0x060D6128's).
bool to_vdp1(std::uint32_t dst, std::uint32_t src, int bytes);

}  // namespace spe::game::m2e
