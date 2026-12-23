// Touring Car's two DSP programs once more (stck_menu, stck_race: src/snd/effects.h describes them), for a PSP: whole
// blocks of samples in floating point, at the rate the slots are rendered at (every sample or every second one). Same
// graph, same coefficients and ring addresses read from the registers; at half rate every filter is converted (bilinear,
// both rates) and every delay halved, so the sound stays the same. Not bit exact with Effects, and about 15 times cheaper.
#pragma once

#include <cstdint>
#include <vector>

#include "snd/effects.h"

namespace spe::snd {

class LiteDsp {
public:
    // The program was loaded again: every state silent.
    void reset();
    // The coefficients or ring addresses changed (they are decoded before the next block).
    void invalidate() { dirty_ = true; }
    // `n` samples: `in0`, `in1` the input mixes 0 and 1 (`scale` of them make 1.0 of a 16-bit sample), the effects' returns
    // added to the sums. `div`: 1 or 2, the render's rate. False when the program is not one of the two.
    bool run(DspKind kind, const std::uint8_t* regs, int div, int n, const std::int32_t* in0, const std::int32_t* in1,
             float scale, std::int32_t* sum_l, std::int32_t* sum_r);

    static constexpr int kMax = 256;  // samples at once

private:
    struct Biquad {
        float b0, b1, b2, a1, a2, k;            // coefficients (k: the input's share added to the output)
        float x1 = 0, x2 = 0, y1 = 0, y2 = 0;   // state
    };
    struct Damp {
        float g0, g1, lp;  // the loop tap's two words and the last output
        float s = 0;
    };
    struct Reverb {
        int write, pre, c1w, c1r, c2w, c2r, l1, l2, r1, r2;
        Damp d1, d2;
        float in1, in2, ol1, or1, ol2, or2, wet, dry, out_a, out_b;
    };
    struct Echo {
        int write, a, b;
        Damp da, db;
        float fb, wet, dry, out_a, out_b;
    };
    void decode(DspKind kind, const std::uint8_t* regs, int div);
    void biquad(Biquad& b, float* v, int n);
    void reverb(Reverb& r, const float* in, int n, const float* pan);
    void echo(Echo& e, const float* in, int n, const float* pan);

    std::vector<float> ring_;
    std::uint32_t mask_ = 0, dec_ = 0;
    int div_ = 0, most_ = kMax;  // most_: samples at once (decode)
    DspKind kind_ = DspKind::none;
    bool dirty_ = true;
    int idle_ = 0;            // samples since anything was heard
    float gain_in_ = 0, gain_drive_ = 0, gain_od_ = 0, od_out_ = 0;
    Biquad bq_[4]{};
    Reverb rv_[2]{};
    Echo ec_{};
    float left_[kMax], right_[kMax];
};

}  // namespace spe::snd
