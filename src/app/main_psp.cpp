// The PSP's program: the disc, the pacing, the pictures, the sound, the buttons and the saves around the ported game.
// (The shape of Hornet's, src/app/main_psp.cpp there.)
#ifdef SUPRA_PSP
#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspintrman.h>
#include <pspkernel.h>
#include <psppower.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "gfx/lights_vec.h"
#include "app/cd_stream.h"
#include "app/game_dir_psp.h"
#include "app/far_control.h"
#include "app/pad_map.h"
#include "app/pause_menu.h"
#include "cd/chd_disc.h"
#include "cd/iso9660.h"
#include "game/game.h"
#include "game/lib.h"
#include "game/m2e_fast.h"
#include "game/pause_more.h"
#include "game/picture.h"
#include "game/rate.h"
#include "gfx/direct_list.h"
#include "gfx/lights.h"
#include "gfx/renderer.h"
#include "gfx/renderer_psp.h"
#include "sat/devices.h"
#include "sat/machine.h"
#include "sat/prof.h"
#include "snd/driver.h"

PSP_MODULE_INFO("Supra", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-1024);  // leave 1 MB for the threads' stacks

namespace spe::snd {
extern bool g_psp_skip_render;
extern int g_psp_rate_div;
}  // namespace spe::snd

namespace spe::sat {
extern bool g_psp_vdp1_gpu;
}  // namespace spe::sat

namespace supra::psp {
bool init_audio();
void audio_pump(spe::sat::Machine& m);
void audio_stats(unsigned& pumped, unsigned& blocks, unsigned& underruns);
void shutdown_audio();
void init_input();
struct PadState {
    uint32_t buttons = 0;
    int8_t analog_x = 0;
    int8_t analog_y = 0;
};
PadState poll_input();
}  // namespace supra::psp

namespace {

using spe::prof::Mark;

constexpr std::uint64_t kFieldUs = 16683;
// How far behind its clock a pass may start and still be drawn; at most kMaxOut left out in a row.
constexpr std::uint64_t kLateUs = kFieldUs;
constexpr int kMaxOut = 2;
#ifndef SUPRA_PSP_TICK
#define SUPRA_PSP_TICK 60  // the race's steps a second: 60, or 30, the original's
#endif

std::atomic<bool> g_running{true};
std::uint64_t now_us() { return sceKernelGetSystemTimeWide(); }

// --- the clock ---------------------------------------------------------------------------------------------------
std::uint64_t g_deadline_us = 0;    // where the last field should have ended
volatile unsigned g_vblank_us = 0;  // the time of the display's last vertical blank (its interrupt)
void vblank_handler(int, void*) { g_vblank_us = sceKernelGetSystemTimeLow() | 1u; }
float g_spare_us = 0;  // the pacing sleep of a field, averaged

// Waits for the field's time. A deadline that accumulates, so the cheap fields pay back the heavy ones; far behind it
// starts again from now.
std::uint64_t pace() {
    const std::uint64_t t = now_us();
    if (!g_deadline_us || t > g_deadline_us + 12 * kFieldUs) g_deadline_us = t;
    g_deadline_us += kFieldUs;
    if (t + 300 >= g_deadline_us) return 0;
    Mark sleep(spe::prof::kSleep);
    const std::uint64_t wait = g_deadline_us - t - 100;
    sceKernelDelayThread(unsigned(wait));
    if (const unsigned blank = g_vblank_us) {  // drift the deadline to 250 us after the blank's start
        int phase = int((unsigned(now_us()) - blank) % unsigned(kFieldUs)) - 250;
        if (phase > int(kFieldUs / 2)) phase -= int(kFieldUs);
        g_deadline_us -= std::int64_t(std::clamp(phase / 8, -60, 60));
    }
    return wait;
}

// --- the pictures ------------------------------------------------------------------------------------------------
int g_out_row = 0;        // passes left out in a row
unsigned g_shown = 0;     // pictures since the numbers were last worked out
bool g_list_out = false;  // the last list the VDP1 started belongs to a pass that was not drawn
int g_list_age = 0;

// A race with a step every field that cannot draw them all draws every second one, steadily: far better to look at than
// an uneven mix. In when pictures were left out often for two seconds (a loading is over sooner), out when the time to
// spare covers the drawing.
bool g_half = false, g_half_wanted = false;  // (wanted: the player's FRAME RATE 30)
int g_half_fields = 0;
unsigned g_left_out = 0;                 // for want of time, so far
float g_cost_drawn = 0, g_cost_out = 0;  // from a pass's start to its field's end, us, averaged
std::uint64_t g_pass_us = 0;
bool g_pass_drew = false;

bool want_picture() {
    const std::uint64_t t = now_us();
    g_pass_us = t;
    const bool late = g_deadline_us && t > g_deadline_us + kLateUs && g_out_row < kMaxOut;
    if (late) ++g_left_out;
    const bool out = late || ((g_half || g_half_wanted) && spe::sat::machine().rate.one_field && g_out_row == 0);
    g_out_row = out ? g_out_row + 1 : 0;
    return g_pass_drew = !out;
}
void half_control(std::uint64_t field_end) {  // each field, before its sleep
    if (g_pass_us) {
        float& c = g_pass_drew ? g_cost_drawn : g_cost_out;
        const float v = float(field_end - g_pass_us);
        c = c == 0.0f ? v : c + (v - c) * (1.0f / 16.0f);
        g_pass_us = 0;
    }
    static unsigned seen = 0, out = 0, window = 0, bad = 0;
    out += g_left_out - seen, seen = g_left_out;
    if (++window >= 60) {
        bad = out >= 6 ? bad + 1 : 0;
        if (!g_half && bad >= 2) g_half = true, g_half_fields = 0;
        window = out = 0;
    }
    if (g_half && ++g_half_fields > 120 && g_spare_us > std::max(0.0f, g_cost_drawn - g_cost_out) * 0.5f + 2000.0f)
        g_half = false;
}

void vdp1_draw(spe::sat::Vdp1Frame& f) {
    if (spe::game::picture::g_out) {
        g_list_out = true, g_list_age = 0;
        return;
    }
    g_list_out = false;
    Mark mark(spe::prof::kVdp1);
    spe::gfx::psp_vdp1_list(spe::sat::machine().mem.vdp1_vram.data(), f.erase_word);
}

void draw_field(spe::sat::Machine& mm) {
    static std::uint64_t seen_list = ~std::uint64_t(0);
    static std::uint32_t seen_gen = 0;
    static std::vector<std::uint8_t> seen_regs;
    auto* vdp1 = dynamic_cast<spe::sat::Vdp1Device*>(mm.mem.device_at(0x05D00000));
    const std::uint64_t rev = vdp1 ? vdp1->shown().revision : 0;
    if (g_list_out && ++g_list_age < 6) {  // (after that nothing else came: show what there is)
        mm.display_pending = false;
        return;
    }
    if (rev == seen_list && mm.display_gen == seen_gen && mm.display.regs == seen_regs) return;
    // While a race runs a picture a list is enough: its scroll registers change on the fields between too.
    const std::uint32_t scene = mm.mem.r32(0x06006200), step = mm.mem.r32(0x06006204);
    if (scene == 1 && step == 5 && rev == seen_list && mm.display_still <= 3) return;
    seen_list = rev, seen_gen = mm.display_gen, seen_regs = mm.display.regs;
    Mark mark(spe::prof::kVdp2);
    spe::gfx::Vdp2View v;
    v.regs = mm.display.regs.data(), v.vram = mm.display.vram.data(), v.cram = mm.display.cram.data();
    spe::gfx::psp_render_frame(v);
    mm.display_pending = false;  // the next copy of the VDP2's memory waits for the next list
    ++g_shown;
}

// --- the numbers over the picture (Select) -----------------------------------------------------------------------
bool g_numbers = false;
std::uint64_t g_part_us[spe::prof::kParts] = {}, g_part_t = 0;
char g_text[5][72] = {};
void prof_switch(int) {
    const std::uint64_t t = now_us();
    if (g_part_t) g_part_us[spe::prof::g_part] += t - g_part_t;
    g_part_t = t;
}
void prof_text(spe::sat::Machine& m) {
    static unsigned fields = 0;
    static std::uint64_t t0 = 0;
    const std::uint64_t t = now_us();
    if (++fields < 60) return;
    if (t0) {
        using namespace spe::prof;
        const auto ms = [](int p) { return double(g_part_us[p]) / 60000.0; };
        const float sec = float(t - t0) * 1e-6f;
        std::snprintf(g_text[0], sizeof g_text[0], "speed %3d%%  fps %2d%s  busy %2d%%  scene %x.%x  logic %d",
                      int(100.1f / sec + 0.5f), int(float(g_shown) / sec + 0.5f),
                      g_half || g_half_wanted ? " HALF" : "",
                      int(100.0f - float(g_part_us[kSleep] + g_part_us[kGeWait]) / float(t - t0) * 100.0f + 0.5f),
                      unsigned(m.mem.r32(0x06006200)), unsigned(m.mem.r32(0x06006204)), m.rate.one_field ? 60 : 30);
        std::snprintf(g_text[1], sizeof g_text[1], "game %4.1f  3d %4.1f  vdp1 %4.1f  vdp2 %4.1f  gpu wait %4.1f",
                      ms(kOther), ms(kDrawTrack), ms(kVdp1), ms(kVdp2), ms(kGeWait));
        std::snprintf(g_text[2], sizeof g_text[2], "sound %4.1f  cd %4.1f  host %4.1f  idle %4.1f  text %4.1f",
                      ms(kSound), ms(kCd), ms(kHost), ms(kSleep), ms(kText));
        const unsigned drawn = std::max(1u, unsigned(spe::gfx::g_ge_pictures));
        const auto part = [](int i) { return double(spe::gfx::g_ge_part_us[i]) / 1000.0; };
        std::snprintf(g_text[4], sizeof g_text[4], "gpu a picture %4.1f  under %4.1f  polygons %4.1f  over %4.1f",
                      double(spe::gfx::g_ge_us) / 1000.0 / drawn, part(0), part(1), part(2));
        spe::gfx::g_ge_us = 0, spe::gfx::g_ge_pictures = 0, spe::gfx::g_ge_probe = true;
        std::snprintf(g_text[3], sizeof g_text[3], "sfx %d kHz  commands %u  cells %u  far %d  vfpu %d%c  %s",
                      44 / spe::snd::g_psp_rate_div, spe::gfx::g_psp_stats.commands, spe::gfx::g_psp_stats.cells,
                      int(spe::game::m2e::g_far_limit), spe::game::m2e::g_vec, spe::gfx::lights::g_glow > 0 ? '+' : ' ',
                      spe::gfx::g_psp_missing);
    }
    t0 = t, fields = 0, g_shown = 0;
    for (auto& u : g_part_us) u = 0;
}
void prof_overlay(std::uint32_t fb) {
    Mark mark(spe::prof::kText);
    pspDebugScreenSetBase(reinterpret_cast<u32*>(0x44000000u + fb));
    for (int i = 0; i < 5; ++i) pspDebugScreenSetXY(0, i), pspDebugScreenPuts(g_text[i]);
}
void numbers(bool on) {
    if (on == g_numbers) return;
    if (on) pspDebugScreenInitEx(reinterpret_cast<void*>(0x04000000u), PSP_DISPLAY_PIXEL_FORMAT_565, 0);
    for (auto& t : g_text) t[0] = 0;
    g_part_t = 0;
    spe::prof::g_switch = on ? prof_switch : nullptr, spe::gfx::g_overlay = on ? prof_overlay : nullptr;
    g_numbers = on;
}

// --- the disc's music -------------------------------------------------------------------------------------------
std::uint32_t g_cd_cursor = 0;
bool g_cd_queued = false;

// One CD-DA sector as 588 stereo samples; silence when it is not an audio track's or cannot be read.
void cd_read_sector(const spe::sat::Machine& m, spe::cd::ChdDisc& disc, std::uint32_t fad, std::int16_t* pcm) {
    alignas(4) std::uint8_t raw[2352];
    bool ok = false;
    const std::uint8_t n = m.cd.track_at(fad);
    for (const spe::cd::Track& t : disc.tracks()) {
        if (t.number != n || !t.is_audio()) continue;
        const std::uint32_t first = m.cd.toc[n].start - t.stored_pregap();
        if (fad >= first && fad - first < t.frames)
            ok = disc.read_track_raw(t, fad - first, std::span<std::uint8_t, 2352>(raw));
        break;
    }
    if (ok)
        std::memcpy(pcm, raw, sizeof raw);
    else
        std::memset(pcm, 0, sizeof raw);
}

supra::CdStream g_cd_stream;
std::unique_ptr<spe::cd::ChdDisc> g_music_disc;  // the stream thread's own; null: sectors are read on the main thread
SceUID g_cd_sema = -1;
int cd_thread(SceSize, void*) {
    for (;;) {
        sceKernelWaitSema(g_cd_sema, 1, nullptr);
        while (g_cd_stream.fill([](std::uint32_t f, std::int16_t* pcm) {
            cd_read_sector(spe::sat::machine_ref(), *g_music_disc, f, pcm);
        })) {}
    }
    return 0;
}
void start_cd_stream(const char* path) {
    std::string error;
    g_music_disc = spe::cd::ChdDisc::open(path, error);
    if (!g_music_disc) return;
    g_cd_sema = sceKernelCreateSema("cd_stream", 0, 0, 1, nullptr);
    // Above the main thread (0x20), below the audio output: it mostly sleeps on the memory stick.
    const SceUID th = g_cd_sema >= 0 ? sceKernelCreateThread("cd_stream", cd_thread, 0x18, 0x20000, 0, nullptr) : -1;
    if (th < 0 || sceKernelStartThread(th, 0, nullptr) < 0) g_music_disc.reset();
}

void cd_field(spe::sat::Machine& m, spe::cd::ChdDisc& disc) {
    constexpr std::uint32_t kAhead = spe::snd::Driver::kCddaAhead, kResync = 5;
    const auto& cd = m.cd;
    auto& d = m.sound;
    const bool playing = cd.state == 3;
    if (!playing || cd.fad + kResync < g_cd_cursor || cd.fad > g_cd_cursor + kResync) {
        if (d.cdda_queued() || g_cd_queued) d.cdda_flush(), g_cd_queued = false;
        g_cd_cursor = cd.fad;
        if (!playing) return;
    }
    static std::int16_t pcm[2 * 588];
    if (g_music_disc) g_cd_stream.want(g_cd_cursor, cd.play_end), sceKernelSignalSema(g_cd_sema, 1);
    while (g_cd_cursor < cd.fad + kAhead && g_cd_cursor < cd.play_end) {
        if (!g_music_disc)
            cd_read_sector(m, disc, g_cd_cursor, pcm);
        else if (!g_cd_stream.take(g_cd_cursor, pcm))
            break;  // (not decoded yet: at the next field)
        d.cdda_push(pcm, 588);
        g_cd_queued = true;
        ++g_cd_cursor;
    }
}

// --- the saves (supra.sav: the console's internal backup memory) and the player's choices (supra.cfg) -------------
supra::PadMap g_pad;
std::string g_save_path, g_choice_path;
int g_save_wait = 0;
void save_records() {
    g_save_wait = 0;
    std::vector<std::uint8_t> image;
    if (!spe::game::bup_save_internal(image) || !supra::psp::write_file_safe(g_save_path, image)) g_save_wait = 600;
}
void load_records(const std::string& dir) {
    g_save_path = dir + "supra.sav";
    for (const char* end : {"", ".new"}) {
        std::vector<std::uint8_t> image;
        std::string error;
        if (supra::psp::read_file(g_save_path + end, image, 0x8000) && spe::game::bup_load_internal(image, error))
            break;
    }
    spe::game::bup_on_change([] { g_save_wait = 30; });
}
// The options page of the pause menu (pause_menu.h).
int g_time = 0;           // 0 the round's own light, 1 dawn, 2 sunset, 3 night
bool g_long_view = true;  // the course further than the game draws it, as far as the time allows
enum { kControls, kTimeOfDay, kFrameRate, kDistance, kOptions };
const supra::PauseRow* option_rows() {
    static supra::PauseRow r[kOptions];
    static const char* const kTimes[4] = {"DAY", "DAWN", "SUNSET", "NIGHT"};
    r[kControls] = {"CONTROLS", g_pad.pedals ? "TYPE B" : "TYPE A"};
    r[kTimeOfDay] = {"TIME OF DAY", kTimes[g_time]};
    r[kFrameRate] = {"FRAME RATE", g_half_wanted ? "30" : "60"};
    r[kDistance] = {"DRAW DISTANCE", g_long_view ? "LONG" : "ORIGINAL"};
    return r;
}
bool g_choice_changed = false;  // written when the pause ends: the memory stick is slow
bool g_lamps_changed = false;
bool g_lamps = true;  // the player's lights at night (gfx/lights.h), switched while driving
void change_option(int row, int way) {
    if (row == kControls)
        g_pad.pedals = !g_pad.pedals;
    else if (row == kTimeOfDay)
        g_time = (g_time + way + 4) % 4;
    else if (row == kFrameRate)
        g_half_wanted = !g_half_wanted;
    else if (row == kDistance)
        g_long_view = !g_long_view;
    g_choice_changed = true;
}
void save_choice() {
    g_choice_changed = false;
    if (FILE* f = std::fopen(g_choice_path.c_str(), "w"))
        std::fprintf(f, "pedals=%d\ntime=%d\nfps=%d\nfar=%d\nlights=%d\n", g_pad.pedals ? 1 : 0, g_time,
                     g_half_wanted ? 30 : 60, g_long_view ? 1 : 0, g_lamps ? 1 : 0),
            std::fclose(f);
}
void load_choice(const std::string& dir) {
    g_choice_path = dir + "supra.cfg";
    int pedals = 0, time = 0, fps = 60, far = 1, lamps = 1;
    if (FILE* f = std::fopen(g_choice_path.c_str(), "r")) {
        if (std::fscanf(f, "pedals=%d time=%d fps=%d far=%d lights=%d", &pedals, &time, &fps, &far, &lamps) < 1)
            pedals = 0;
        std::fclose(f);
    }
    g_pad.pedals = pedals == 1, g_time = time & 3, g_half_wanted = fps == 30, g_long_view = far != 0,
    g_lamps = lamps != 0;
}

// --- leaving, errors --------------------------------------------------------------------------------------------
int exit_callback(int, int, void*) {
    g_running.store(false, std::memory_order_release);
    return 0;
}
int callback_thread(SceSize, void*) {
    sceKernelRegisterExitCallback(sceKernelCreateCallback("Exit Callback", exit_callback, nullptr));
    sceKernelSleepThreadCB();
    return 0;
}
void setup_callbacks() {
    const int th = sceKernelCreateThread("update_thread", callback_thread, 0x11, 0xFA0, 0, nullptr);
    if (th >= 0) sceKernelStartThread(th, 0, nullptr);
}

void fatal_screen(const std::string& msg, const std::string& dir) {
    if (FILE* f = std::fopen((dir + "supra_error.txt").c_str(), "w")) std::fputs(msg.c_str(), f), std::fclose(f);
    spe::gfx::psp_shutdown();
    pspDebugScreenInit();
    pspDebugScreenPrintf("Supra PSP stopped:\n\n%s\n\nPress HOME to leave.\n", msg.c_str());
    while (g_running.load(std::memory_order_relaxed)) sceDisplayWaitVblankStart();
    sceKernelExitGame();
}

void on_field(spe::sat::Machine& mm, spe::cd::ChdDisc& disc) {
    if (!g_running.load(std::memory_order_relaxed)) {
        if (g_save_wait) save_records();
        if (g_choice_changed || g_lamps_changed) save_choice();
        supra::psp::shutdown_audio();
        spe::gfx::psp_shutdown();
        sceKernelExitGame();
    }
    if (g_save_wait && --g_save_wait == 0) save_records();
    Mark host(spe::prof::kHost);
    half_control(now_us());
    const std::uint64_t slept = pace();
    g_spare_us += (float(slept) - g_spare_us) * (1.0f / 16.0f);
    spe::gfx::psp_present();  // the last frame (the GE drew it while the machine ran this field)

    {  // The voices at half rate while the game needs the time, whole where there is plenty; no flapping.
        static int div = 2, held = 0;
        const int want = g_spare_us > (div == 1 ? 5000.0f : 8000.0f) ? 1 : 2;
        if (want == div)
            held = 0;
        else if (++held > 60)
            div = want, held = 0;
        spe::snd::g_psp_rate_div = div;
    }
    mm.sound.set_effects(false), mm.sound.set_lite(true);

    const auto pad = supra::psp::poll_input();
    const std::uint32_t scene = mm.mem.r32(0x06006200), step = mm.mem.r32(0x06006204);
    const bool paused = mm.mem.r8(0x06006208) != 0;
    constexpr std::uint32_t kKeys = 0x0600695c;
    g_pad.assign(mm.mem.r16(kKeys), mm.mem.r16(kKeys + 2), mm.mem.r16(kKeys + 8), mm.mem.r16(kKeys + 10),
                 mm.mem.r16(kKeys + 12));
    mm.pad[0] = g_pad.field(pad.buttons, pad.analog_x, pad.analog_y, scene == 1 && step == 5 && !paused,
                            scene == 1 && step == 5 && paused);
    if (g_pad.switch_numbers) g_pad.switch_numbers = false, numbers(!g_numbers);

    {
        Mark mark(spe::prof::kCd);
        cd_field(mm, disc);
    }
    supra::psp::audio_pump(mm);
    {  // How far the course is drawn follows the time to spare (far_control.h).
        static supra::FarControl control{.far = 300};
        static unsigned seen = 0;
        const float least = g_time == 3 ? 190.0f : 230.0f;  // (at night the end of it is in the dark)
        const float far = control.field(float(slept), g_spare_us, g_half || g_left_out != seen, 0, false, least, 420);
        seen = g_left_out;
        spe::game::m2e::g_far_limit = g_long_view ? far : 0;
    }
    {  // The hour, and at night the cars' lights. The rivals' are drawn anew each race.
        namespace lights = spe::gfx::lights;
        const bool race = scene == 1 && step == 5;
        static bool raced = false;
        if (race && !raced) lights::g_chance = unsigned(now_us());
        if (g_pad.switch_lamps) {
            g_pad.switch_lamps = false;
            if (race && g_time == 3) g_lamps = !g_lamps, g_lamps_changed = true;
        }
        if (g_lamps_changed && (!race || paused)) g_lamps_changed = false, g_choice_changed = true;
        raced = race;
        spe::gfx::g_psp_time = race ? g_time : 0;
        lights::g_own_lit = g_lamps, lights::g_on = race && g_time == 3 && mm.mem.r32(0x06006948) != 1;  // (one player)
    }
    supra::pause_words(mm, option_rows(), kOptions);
    {  // CONTROLS of the pause and the front end's KEY CONFIG are one setting: the game's own byte says TYPE A or B.
        constexpr std::uint32_t kType = 0x06004e43;
        const bool page = spe::game::more::g_key_page > 0;
        const int type = mm.mem.r8(kType);
        if (page && type < 2 && (type == 1) != g_pad.pedals)
            g_pad.pedals = type == 1, g_choice_changed = true;
        else if (!page && type != (g_pad.pedals ? 1 : 0))
            mm.mem.w8(kType, g_pad.pedals ? 1 : 0);
        supra::key_words(g_pad.pedals);
        if (g_choice_changed && !paused && !page) save_choice();
    }
    draw_field(mm);
    if (g_numbers) prof_text(mm);
}

}  // namespace

int main(int argc, char* argv[]) {
    {  // A sum without a result (an overflow, a 0/0) is no reason to stop the program: new threads trap them.
        unsigned fcr;
        __asm__ volatile("cfc1 %0, $31" : "=r"(fcr));
        fcr &= ~0x0003ff80u;
        fcr |= 1u << 24;  // denormals as zero
        __asm__ volatile("ctc1 %0, $31" : : "r"(fcr));
    }
    setup_callbacks();
    scePowerSetClockFrequency(333, 333, 166);  // the default is 222 MHz
    pspDebugScreenInit();
    pspDebugScreenPrintf("Supra PSP\n\n");
    supra::psp::init_input();

    std::string dir, error;
    const std::vector<std::string> found = supra::psp::find_discs(argc > 0 ? argv[0] : nullptr, dir);
    std::unique_ptr<spe::cd::ChdDisc> disc;
    std::unique_ptr<spe::cd::Iso9660> iso;
    std::string disc_path;
    if (found.empty())
        fatal_screen(
            "No .chd file found.\nPut your Sega Touring Car Championship (USA) disc image\nin the same folder as EBOOT.PBP.",
            dir);
    for (const std::string& path : found) {
        pspDebugScreenPrintf("Opening %s\n", path.c_str());
        disc = spe::cd::ChdDisc::open(path, error);
        if (!disc) continue;
        if (auto mounted = spe::cd::Iso9660::mount(*disc, error)) {
            iso = std::make_unique<spe::cd::Iso9660>(std::move(*mounted));
            disc_path = path;
            break;
        }
        disc.reset();
    }
    if (!disc) fatal_screen(error, dir);

    supra::psp::init_audio();
    start_cd_stream(disc_path.c_str());
    load_records(dir);
    load_choice(dir);
    if (supra::psp::poll_input().buttons & PSP_CTRL_LTRIGGER) g_pad.pedals = !g_pad.pedals, save_choice();
    pspDebugScreenPrintf(g_pad.pedals
                             ? "R accelerator, L brake, Square / Circle gears\n"
                             : "Cross accelerator, Square brake, L / R gears\n(hold L while starting to swap them)\n");
    spe::gfx::psp_init();

    spe::sat::Machine& m = spe::sat::machine();
    spe::sat::g_psp_vdp1_gpu = true;
    spe::gfx::direct::g_on = true;
    m.rate.tick = SUPRA_PSP_TICK;
    m.display_lazy = true;
    sceKernelRegisterSubIntrHandler(PSP_VBLANK_INT, 0, reinterpret_cast<void*>(vblank_handler), nullptr);
    sceKernelEnableSubIntr(PSP_VBLANK_INT, 0);
    spe::game::picture::g_want = want_picture;
    spe::game::rate::g_rivals_whole = true, spe::game::more::g_one_player = true;
    spe::game::more::g_rows = kOptions, spe::game::more::g_change = change_option;
    m.vdp1_draw = vdp1_draw;
    m.on_field = [&](spe::sat::Machine& mm) { on_field(mm, *disc); };

    spe::sat::fatal_throws = true;  // an error is thrown, and shown below
    std::string end = "the game ended";
    try {
        if (!spe::game::run_game(m, *disc, *iso, error)) end = error;
    } catch (const spe::sat::FatalError& e) {
        end = e.message + "\nlast calls:" + m.recent_calls();
    } catch (const std::exception& e) {
        end = e.what();
    } catch (...) {
        end = "unknown exception";
    }
    supra::psp::shutdown_audio();
    fatal_screen(end, dir);
    return 0;
}
#endif
