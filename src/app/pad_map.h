// The PSP's buttons as the Saturn's standard pad (no PSP headers here, so that a PC test can run it).
#pragma once
#include <cstdint>

namespace supra {

struct PadMap {
    // sceCtrl's bits
    static constexpr std::uint32_t kSelect = 1, kStart = 8, kUp = 0x10, kRight = 0x20, kDown = 0x40, kLeft = 0x80,
                                   kL = 0x100, kR = 0x200, kTriangle = 0x1000, kCircle = 0x2000, kCross = 0x4000,
                                   kSquare = 0x8000;
    // the Saturn's (machine.h): Right Left Down Up Start A C B, R X Y Z L
    static constexpr std::uint16_t sRight = 1u << 15, sLeft = 1u << 14, sDown = 1u << 13, sUp = 1u << 12,
                                   sStart = 1u << 11, sA = 1u << 10, sC = 1u << 9, sB = 1u << 8, sR = 1u << 7,
                                   sXYZ = 7u << 4, sL = 1u << 3;

    // The game's own assignment (its table at 0x0600695C, digital pad): gas, brake, gear up, gear down, view. Its KEY
    // CONFIG changes it; a PSP's button stands for what it does, not for a Saturn's button, so it does the same with all.
    struct Keys {
        std::uint16_t gas = sB, brake = sA, gear_up = sR, gear_down = sL, view = sXYZ;
    } keys;

    bool pedals = false;          // L brakes, R accelerates, Square / Circle shift down / up
    bool switch_numbers = false;  // set once when Select is pressed: the numbers over the picture
    bool switch_lamps = false;    // set once when, driving, the button without another use is: the car's lights
    std::uint32_t before = 0;

    void assign(std::uint16_t gas, std::uint16_t brake, std::uint16_t up, std::uint16_t down, std::uint16_t view) {
        keys = {};  // (before the game made its table)
        if (gas | brake) keys = {gas, brake, up, down, view};
    }

    // One field's pad. `driving`: the race runs and is not paused; else a menu: Cross confirms, Circle and Square go back.
    // `paused`: the pause menu, where Start picks.
    std::uint16_t field(std::uint32_t b, int analog_x, int analog_y, bool driving, bool paused) {
        const std::uint32_t pressed = b & ~before;
        before = b;
        std::uint16_t s = 0;
        const auto on = [&](std::uint32_t psp, std::uint16_t sat) { if (b & psp) s = std::uint16_t(s | sat); };
        if (pressed & kSelect) switch_numbers = true;
        on(kRight, sRight), on(kLeft, sLeft), on(kDown, sDown), on(kUp, sUp), on(kStart, sStart);
        if (analog_x < -40) s |= sLeft;
        else if (analog_x > 40) s |= sRight;
        if (driving) {
            on(kTriangle, keys.view);
            if (pressed & (pedals ? kCross : kCircle)) switch_lamps = true;
            if (pedals) on(kR, keys.gas), on(kL, keys.brake), on(kCircle, keys.gear_up), on(kSquare, keys.gear_down);
            else on(kCross, keys.gas), on(kSquare, keys.brake), on(kR, keys.gear_up), on(kL, keys.gear_down);
            return s;
        }
        if (analog_y < -60) s |= sUp;
        else if (analog_y > 60) s |= sDown;
        if (paused) {
            on(kCross, sStart), on(kTriangle, sXYZ), on(kCircle, sB), on(kSquare, sB);
            return s;
        }
        on(kCross, sA), on(kCircle, sB), on(kSquare, sB), on(kTriangle, sXYZ), on(kR, sR), on(kL, sL);
        return s;
    }
};

}  // namespace supra
