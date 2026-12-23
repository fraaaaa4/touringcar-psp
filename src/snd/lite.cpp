#include "snd/lite.h"

#include <algorithm>
#include <cmath>

namespace spe::snd {

namespace {
constexpr float kSilent = 0.02f;  // of a 16-bit step: a state under it is over

float coef(const std::uint8_t* regs, int k) {
    return float(std::int16_t(std::uint16_t(regs[0x700 + 2 * k] << 8 | regs[0x701 + 2 * k])) >> 3) * (1.0f / 4096.0f);
}
// Half the rate: z^-1 of the full rate is (1 + 3 q) / (3 + q) of the half rate's q (the bilinear transform of both).
void halve(float& c0, float& c1, float& c2) {
    const float a = c0, b = c1, c = c2;
    c0 = 9 * a + 3 * b + c, c1 = 6 * a + 10 * b + 6 * c, c2 = a + 3 * b + 9 * c;
}
void settle(float& v) {
    if (std::fabs(v) < 1e-6f) v = 0;  // (no denormals)
}
}  // namespace

void LiteDsp::reset() {
    dirty_ = true;
    kind_ = DspKind::none;
    for (Biquad& b : bq_) b.x1 = b.x2 = b.y1 = b.y2 = 0;
    for (Reverb& r : rv_) r.d1.s = r.d2.s = 0;
    ec_.da.s = ec_.db.s = 0;
    std::fill(ring_.begin(), ring_.end(), 0.0f);
    idle_ = 1 << 24;
}

void LiteDsp::decode(DspKind kind, const std::uint8_t* regs, int div) {
    const auto c = [&](int k) { return coef(regs, k); };
    const int shift = div == 2 ? 1 : 0;
    const std::uint32_t words = (0x2000u << (((regs[0x402] << 8 | regs[0x403]) >> 7) & 3)) >> shift;
    if (ring_.empty() || mask_ != words - 1 || div_ != div) {
        ring_.assign(words, 0.0f);
        mask_ = words - 1;
    }
    const auto m = [&](int k) { return int((std::uint32_t(regs[0x780 + 2 * k] << 8 | regs[0x781 + 2 * k]) >> shift) & mask_); };
    const auto bq = [&](Biquad& b, int k, float in) {  // `in`: the gain before it, folded into its input coefficients
        const float x = c(0) * in;
        float b0 = 2 * c(k) , b1 = 2 * c(k + 1), b2 = 2 * c(k + 2);
        float a0 = 1, a1 = -2 * c(k + 3), a2 = -2 * c(k + 4);
        if (shift) halve(b0, b1, b2), halve(a0, a1, a2);
        const float g = 1 / a0;
        b.b0 = b0 * g * x, b.b1 = b1 * g * x, b.b2 = b2 * g * x, b.a1 = -a1 * g, b.a2 = -a2 * g, b.k = 2 * c(2) * x;
    };
    const auto damp = [&](Damp& d, int t0, int t1, int lp) {
        float b0 = c(t0), b1 = c(t1), a0 = 1, a1 = -c(lp);
        if (shift) {
            const float p = b0, q = b1, r = a0, s = a1;
            b0 = 3 * p + q, b1 = p + 3 * q, a0 = 3 * r + s, a1 = r + 3 * s;
        }
        d.g0 = b0 / a0, d.g1 = b1 / a0, d.lp = -a1 / a0;
    };
    const auto rv = [&](Reverb& r, int write, int pre, int c1w, int c1r, int c2w, int c2r, int l1, int l2, int r1, int r2, int comb,
                        int out, int wet, int dry, int oa, int ob) {
        r.write = m(write), r.pre = m(pre), r.c1w = m(c1w), r.c1r = m(c1r), r.c2w = m(c2w), r.c2r = m(c2r);
        r.l1 = m(l1), r.l2 = m(l2), r.r1 = m(r1), r.r2 = m(r2);
        r.in1 = c(comb) * c(0), r.in2 = c(comb + 4) * c(0);
        damp(r.d1, comb + 1, comb + 2, comb + 3), damp(r.d2, comb + 5, comb + 6, comb + 7);
        r.ol1 = c(out), r.or1 = c(out + 1), r.ol2 = c(out + 2), r.or2 = c(out + 3);
        r.wet = c(wet), r.dry = c(dry), r.out_a = c(oa), r.out_b = c(ob);
    };
    bq(bq_[0], 10, c(9)), bq(bq_[1], 15, 1);
    bq(bq_[2], 37, c(36)), bq(bq_[3], 42, 1);
    rv(rv_[0], 0, 3, 1, 4, 2, 7, 5, 8, 6, 9, 24, 20, 32, 33, 34, 35);
    if (kind == DspKind::stck_race) {
        rv(rv_[1], 10, 13, 11, 14, 12, 17, 15, 18, 16, 19, 51, 47, 59, 60, 61, 62);
    } else {
        // Eleven doublings, each clipped at full scale, are one gain clipped there.
        const float g = std::fabs(2 * c(47));
        float p = 1;
        for (int i = 0; i < 11; ++i) p *= g;
        gain_drive_ = c(47) < 0 ? -p : p, gain_od_ = c(48);
        ec_.write = m(10), ec_.a = m(11), ec_.b = m(12);
        damp(ec_.da, 49, 50, 51), damp(ec_.db, 49, 50, 51);
        ec_.fb = c(52), gain_in_ = c(0), ec_.wet = c(53), ec_.dry = c(54), ec_.out_a = c(55), ec_.out_b = c(56);
    }
    // The first path is worked out before the second, a piece at a time. The ring is nearly full: what the first writes must
    // not reach what the second still has to read.
    most_ = kMax;
    const int second[8] = {rv_[1].pre, rv_[1].c1r, rv_[1].c2r, rv_[1].l1, rv_[1].l2, rv_[1].r1, rv_[1].r2, rv_[1].c1r + 1}, other[4] = {ec_.a, ec_.b, ec_.a + 1, ec_.b + 1};
    for (const int w : {rv_[0].write, rv_[0].c1w, rv_[0].c2w}) {
        const auto check = [&](int r) { if (const int far = int(std::uint32_t(w - r) & mask_)) most_ = std::min(most_, far); };
        if (kind == DspKind::stck_race) { for (const int r : second) check(r); check(rv_[1].c2r + 1); }
        else for (const int r : other) check(r);
    }
    kind_ = kind, div_ = div, dirty_ = false;
}

void LiteDsp::biquad(Biquad& b, float* v, int n) {
    float x1 = b.x1, x2 = b.x2, y1 = b.y1, y2 = b.y2;
    const float b0 = b.b0, b1 = b.b1, b2 = b.b2, a1 = b.a1, a2 = b.a2, k = b.k;
    for (int i = 0; i < n; ++i) {
        const float x = v[i];
        const float y = b0 * x + b1 * x1 + b2 * x2 + a1 * y1 + a2 * y2;
        x2 = x1, x1 = x, y2 = y1, y1 = y;
        v[i] = y + k * x;
    }
    settle(y1), settle(y2);
    b.x1 = x1, b.x2 = x2, b.y1 = y1, b.y2 = y2;
}

void LiteDsp::reverb(Reverb& r, const float* in, int n, const float* pan) {
    float* const ring = ring_.data();
    const std::uint32_t mask = mask_;
    std::uint32_t dec = dec_;
    const float al = pan[0] * r.out_a, ar = pan[1] * r.out_a, bl = pan[2] * r.out_b, br = pan[3] * r.out_b;
    float s1 = r.d1.s, s2 = r.d2.s;
    for (int i = 0; i < n;) {
        // As many samples as every address can step down without wrapping round the ring.
        const int at[10] = {r.write, r.pre, r.c1w, r.c1r, r.c2w, r.c2r, r.l1, r.l2, r.r1, r.r2};
        float* p[10];
        int run = n - i;
        for (int k = 0; k < 10; ++k) {
            const std::uint32_t a = (dec + std::uint32_t(at[k])) & mask;
            p[k] = ring + a;
            run = std::min(run, int(a) + 1);
            if ((k == 3 || k == 5) && a == mask) run = 1;  // (the pair's second word wraps)
        }
        for (int e = i + run; i < e; ++i) {
            const float x = in[i];
            *p[0]-- = x;
            const float pre = *p[1]--;
            const float* const t1 = p[3]--;
            const float* const t2 = p[5]--;
            const float w1 = *t1, z1 = t1 == ring + mask ? ring[0] : t1[1];
            const float w2 = *t2, z2 = t2 == ring + mask ? ring[0] : t2[1];
            s1 = s1 * r.d1.lp + w1 * r.d1.g0 + z1 * r.d1.g1;
            *p[2]-- = s1 + pre * r.in1;
            s2 = s2 * r.d2.lp + w2 * r.d2.g0 + z2 * r.d2.g1;
            *p[4]-- = s2 + pre * r.in2;
            const float d = x * r.dry;
            const float a = d + r.wet * (*p[6]-- * r.ol1 + *p[7]-- * r.ol2), b = d + r.wet * (*p[8]-- * r.or1 + *p[9]-- * r.or2);
            left_[i] += a * al + b * bl, right_[i] += a * ar + b * br;
        }
        dec -= std::uint32_t(run);
    }
    settle(s1), settle(s2);
    r.d1.s = s1, r.d2.s = s2;
}

void LiteDsp::echo(Echo& e, const float* in, int n, const float* pan) {
    float* const ring = ring_.data();
    const std::uint32_t mask = mask_;
    std::uint32_t dec = dec_;
    const float al = pan[0] * e.out_a, ar = pan[1] * e.out_a, bl = pan[2] * e.out_b, br = pan[3] * e.out_b;
    if (e.wet == 0) {  // (the races': only the dry part is heard)
        const float l = e.dry * (al + bl), r = e.dry * (ar + br);
        for (int i = 0; i < n; ++i) left_[i] += in[i] * l, right_[i] += in[i] * r;
        return;
    }
    float s1 = e.da.s, s2 = e.db.s;
    for (int i = 0; i < n; ++i, --dec) {
        const float a0 = ring[(dec + std::uint32_t(e.a)) & mask], a1 = ring[(dec + std::uint32_t(e.a) + 1) & mask];
        const float b0 = ring[(dec + std::uint32_t(e.b)) & mask], b1 = ring[(dec + std::uint32_t(e.b) + 1) & mask];
        s1 = s1 * e.da.lp + a0 * e.da.g0 + a1 * e.da.g1;
        s2 = s2 * e.db.lp + b0 * e.db.g0 + b1 * e.db.g1;
        ring[(dec + std::uint32_t(e.write)) & mask] = (s1 + s2) * e.fb + in[i] * gain_in_;
        const float a = a0 * e.wet + in[i] * e.dry, b = b0 * e.wet + in[i] * e.dry;
        left_[i] += a * al + b * bl, right_[i] += a * ar + b * br;
    }
    settle(s1), settle(s2);
    e.da.s = s1, e.db.s = s2;
}

bool LiteDsp::run(DspKind kind, const std::uint8_t* regs, int div, int n, const std::int32_t* in0, const std::int32_t* in1,
                  float scale, std::int32_t* sum_l, std::int32_t* sum_r) {
    if (kind != DspKind::stck_menu && kind != DspKind::stck_race) return false;
    if (dirty_ || kind != kind_ || div != div_) decode(kind, regs, div);
    if (n > most_) {
        for (int i = 0; i < n; i += most_) run(kind, regs, div, std::min(n - i, most_), in0 + i, in1 + i, scale, sum_l + i, sum_r + i);
        return true;
    }
    // Nothing goes in and everything has died away: nothing comes out.
    std::int32_t any = 0;
    for (int i = 0; i < n; ++i) any |= in0[i] | in1[i];
    if (any) idle_ = 0;
    else if (idle_ > int(mask_)) {
        dec_ -= std::uint32_t(n);
        return true;
    }
    // The returns' levels and pans (EFSDL, EFPAN of slots 0-3), as Scsp::mix.
    float pan[4][2];
    for (int k = 0; k < 4; ++k) {
        const int r = regs[k * 0x20 + 0x17], p = r & 0x0f;
        float v = r >> 5 ? 1.0f / float(1 << (7 - (r >> 5))) : 0.0f;
        const float a = p == 15 ? 0.0f : v / float(1 << (p >> 1)) * (p & 1 ? 0.75f : 1.0f);
        pan[k][r & 0x10 ? 0 : 1] = v, pan[k][r & 0x10 ? 1 : 0] = a;
    }
    const float g = 1 / scale;
    float f[kMax], h[kMax];
    const bool race = kind == DspKind::stck_race;
    const std::int32_t* const a = race ? in0 : in1;  // the first path's input
    const std::int32_t* const b = race ? in1 : in0;
    for (int i = 0; i < n; ++i) f[i] = float(a[i]) * g, h[i] = float(b[i]) * g, left_[i] = right_[i] = 0;
    biquad(bq_[0], f, n), biquad(bq_[1], f, n);
    reverb(rv_[0], f, n, pan[race ? 0 : 2]);
    biquad(bq_[2], h, n), biquad(bq_[3], h, n);
    if (race) {
        reverb(rv_[1], h, n, pan[2]);
    } else {
        for (int i = 0; i < n; ++i) {
            const float v = h[i] * gain_drive_;
            h[i] = (v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v) * gain_od_;
        }
        echo(ec_, h, n, pan[0]);
    }
    dec_ -= std::uint32_t(n);
    float most = 0;
    for (int i = 0; i < n; ++i) {
        most = std::max(most, std::fabs(left_[i]) + std::fabs(right_[i]));
        sum_l[i] += std::int32_t(left_[i]), sum_r[i] += std::int32_t(right_[i]);
    }
    if (!any) idle_ = most < kSilent * 25 ? idle_ + n : 0;
    return true;
}

}  // namespace spe::snd
