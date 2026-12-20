/*
 * stereo_simd.h -- Portable double-precision stereo SIMD primitives for speakerfx.
 *
 * Processes left and right channels in lockstep using ARM64 NEON float64x2_t
 * (vfmaq_laneq_f64 / vfmsq_laneq_f64 / vmulq_laneq_f64) when built for AArch64,
 * falling back to mathematically equivalent scalar double operations on non-ARM64
 * hosts (such as x86_64 test builds).
 *
 * Exposes Scalar, ScalarFma (std::fma parity model), and Neon modes so host and
 * device tests can instantiate scalar and vector paths side by side without ODR
 * conflicts.
 */
#ifndef GAOKUN_STEREO_SIMD_H
#define GAOKUN_STEREO_SIMD_H

#include <cmath>
#include <cstdint>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace gaokun {

enum class SimdMode {
    Scalar,     /* Portable double {l, r} with standard *, +, - */
    ScalarFma,  /* Portable double {l, r} with std::fma (IEEE-754 FMA parity) */
#if defined(__aarch64__)
    Neon,       /* ARM64 <arm_neon.h> float64x2_t vector FMA */
#endif
};

#if defined(__aarch64__) && !defined(GAOKUN_BASS_NO_NEON)
inline constexpr SimdMode kDefaultSimdMode = SimdMode::Neon;
#else
inline constexpr SimdMode kDefaultSimdMode = SimdMode::Scalar;
#endif

/* Denormal flush thresholds: 1e-60 (-1200 dBFS) for amplitude/gain states and
 * 1e-120 for squared-power followers.  Even under the fastest pole in the chain
 * (8 kHz, r ~ 0.49), 32 samples of decay stay > 1e-70 (squared > 1e-140), far
 * above DBL_MIN (~2.225e-308), while leaving audio precision untouched. */
inline constexpr double kDenormalThresh = 1e-60;
inline constexpr double kDenormalPowerThresh = 1e-120;

inline double flushScalar(double x, double thresh = kDenormalThresh) noexcept {
    return std::fabs(x) >= thresh ? x : 0.0;
}

inline double clampFilterFreq(double fc, double fs) noexcept {
    if (fc < 1.0) return 1.0;
    const double hi = 0.49 * fs;
    if (fc > hi) return hi;
    return fc;
}

template <SimdMode Mode = kDefaultSimdMode>
struct Vec2;

/* ---- Scalar fallback (standard double arithmetic) --------------------- */

template <>
struct Vec2<SimdMode::Scalar> {
    double l = 0.0;
    double r = 0.0;

    static inline Vec2 zero() noexcept { return {0.0, 0.0}; }
    static inline Vec2 make(double a, double b) noexcept { return {a, b}; }
    static inline Vec2 splat(double x) noexcept { return {x, x}; }

    inline double lane0() const noexcept { return l; }
    inline double lane1() const noexcept { return r; }

    static inline Vec2 add(Vec2 a, Vec2 b) noexcept { return {a.l + b.l, a.r + b.r}; }
    static inline Vec2 sub(Vec2 a, Vec2 b) noexcept { return {a.l - b.l, a.r - b.r}; }
    static inline Vec2 mul(Vec2 a, Vec2 b) noexcept { return {a.l * b.l, a.r * b.r}; }
    static inline Vec2 mulScalar(Vec2 a, double s) noexcept { return {a.l * s, a.r * s}; }

    /* a * b + c */
    static inline Vec2 fma(Vec2 a, Vec2 b, Vec2 c) noexcept {
        return {a.l * b.l + c.l, a.r * b.r + c.r};
    }
    /* c - a * b */
    static inline Vec2 fnma(Vec2 a, Vec2 b, Vec2 c) noexcept {
        return {c.l - a.l * b.l, c.r - a.r * b.r};
    }
    /* a * s + c */
    static inline Vec2 fmaScalar(Vec2 a, double s, Vec2 c) noexcept {
        return {a.l * s + c.l, a.r * s + c.r};
    }
    /* c - a * s */
    static inline Vec2 fnmaScalar(Vec2 a, double s, Vec2 c) noexcept {
        return {c.l - a.l * s, c.r - a.r * s};
    }

    static inline double sumSqHalf(Vec2 v) noexcept { return 0.5 * (v.l * v.l + v.r * v.r); }
    static inline double maxAbs(Vec2 v) noexcept { return std::fmax(std::fabs(v.l), std::fabs(v.r)); }
    static inline Vec2 flushZero(Vec2 v, double thresh = kDenormalThresh) noexcept {
        return {flushScalar(v.l, thresh), flushScalar(v.r, thresh)};
    }
};

/* ---- Scalar IEEE-754 FMA fallback (bit-exact model of ARM64 FMLA) ----- */

template <>
struct Vec2<SimdMode::ScalarFma> {
    double l = 0.0;
    double r = 0.0;

    static inline Vec2 zero() noexcept { return {0.0, 0.0}; }
    static inline Vec2 make(double a, double b) noexcept { return {a, b}; }
    static inline Vec2 splat(double x) noexcept { return {x, x}; }

    inline double lane0() const noexcept { return l; }
    inline double lane1() const noexcept { return r; }

    static inline Vec2 add(Vec2 a, Vec2 b) noexcept { return {a.l + b.l, a.r + b.r}; }
    static inline Vec2 sub(Vec2 a, Vec2 b) noexcept { return {a.l - b.l, a.r - b.r}; }
    static inline Vec2 mul(Vec2 a, Vec2 b) noexcept { return {a.l * b.l, a.r * b.r}; }
    static inline Vec2 mulScalar(Vec2 a, double s) noexcept { return {a.l * s, a.r * s}; }

    /* a * b + c */
    static inline Vec2 fma(Vec2 a, Vec2 b, Vec2 c) noexcept {
        return {std::fma(a.l, b.l, c.l), std::fma(a.r, b.r, c.r)};
    }
    /* c - a * b */
    static inline Vec2 fnma(Vec2 a, Vec2 b, Vec2 c) noexcept {
        return {std::fma(-a.l, b.l, c.l), std::fma(-a.r, b.r, c.r)};
    }
    /* a * s + c */
    static inline Vec2 fmaScalar(Vec2 a, double s, Vec2 c) noexcept {
        return {std::fma(a.l, s, c.l), std::fma(a.r, s, c.r)};
    }
    /* c - a * s */
    static inline Vec2 fnmaScalar(Vec2 a, double s, Vec2 c) noexcept {
        return {std::fma(-a.l, s, c.l), std::fma(-a.r, s, c.r)};
    }

    static inline double sumSqHalf(Vec2 v) noexcept { return 0.5 * (v.l * v.l + v.r * v.r); }
    static inline double maxAbs(Vec2 v) noexcept { return std::fmax(std::fabs(v.l), std::fabs(v.r)); }
    static inline Vec2 flushZero(Vec2 v, double thresh = kDenormalThresh) noexcept {
        return {flushScalar(v.l, thresh), flushScalar(v.r, thresh)};
    }
};

/* ---- ARM64 NEON float64x2_t implementation ---------------------------- */

#if defined(__aarch64__)
template <>
struct Vec2<SimdMode::Neon> {
    float64x2_t v;

    Vec2() noexcept : v(vdupq_n_f64(0.0)) {}
    explicit Vec2(float64x2_t raw) noexcept : v(raw) {}

    static inline Vec2 zero() noexcept { return Vec2(vdupq_n_f64(0.0)); }
    static inline Vec2 make(double a, double b) noexcept {
        return Vec2(vsetq_lane_f64(b, vdupq_n_f64(a), 1));
    }
    static inline Vec2 splat(double x) noexcept { return Vec2(vdupq_n_f64(x)); }

    inline double lane0() const noexcept { return vgetq_lane_f64(v, 0); }
    inline double lane1() const noexcept { return vgetq_lane_f64(v, 1); }

    static inline Vec2 add(Vec2 a, Vec2 b) noexcept { return Vec2(vaddq_f64(a.v, b.v)); }
    static inline Vec2 sub(Vec2 a, Vec2 b) noexcept { return Vec2(vsubq_f64(a.v, b.v)); }
    static inline Vec2 mul(Vec2 a, Vec2 b) noexcept { return Vec2(vmulq_f64(a.v, b.v)); }
    static inline Vec2 mulScalar(Vec2 a, double s) noexcept { return Vec2(vmulq_n_f64(a.v, s)); }

    /* a * b + c -> vfmaq_f64(acc=c, a, b) */
    static inline Vec2 fma(Vec2 a, Vec2 b, Vec2 c) noexcept {
        return Vec2(vfmaq_f64(c.v, a.v, b.v));
    }
    /* c - a * b -> vfmsq_f64(acc=c, a, b) */
    static inline Vec2 fnma(Vec2 a, Vec2 b, Vec2 c) noexcept {
        return Vec2(vfmsq_f64(c.v, a.v, b.v));
    }
    /* a * s + c */
    static inline Vec2 fmaScalar(Vec2 a, double s, Vec2 c) noexcept {
        return Vec2(vfmaq_n_f64(c.v, a.v, s));
    }
    /* c - a * s */
    static inline Vec2 fnmaScalar(Vec2 a, double s, Vec2 c) noexcept {
        return Vec2(vfmsq_n_f64(c.v, a.v, s));
    }

    static inline double sumSqHalf(Vec2 a) noexcept {
        return 0.5 * vaddvq_f64(vmulq_f64(a.v, a.v));
    }
    static inline double maxAbs(Vec2 a) noexcept {
        return vmaxvq_f64(vabsq_f64(a.v));
    }
    static inline Vec2 flushZero(Vec2 a, double thresh = kDenormalThresh) noexcept {
        const uint64x2_t mask = vcageq_f64(a.v, vdupq_n_f64(thresh));
        return Vec2(vreinterpretq_f64_u64(vandq_u64(vreinterpretq_u64_f64(a.v), mask)));
    }
};
#endif

/* ---- Coefficient storage per SIMD mode (no dead fields in D-cache) ---- */

template <SimdMode Mode>
struct BiquadCoeffs {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    inline void set(double nb0, double nb1, double nb2, double na1, double na2) noexcept {
        b0 = nb0;
        b1 = nb1;
        b2 = nb2;
        a1 = na1;
        a2 = na2;
    }
};

template <SimdMode Mode>
struct AllpassCoeffs {
    double a1 = 0.0, a2 = 1.0;
    inline void set(double na1, double na2) noexcept {
        a1 = na1;
        a2 = na2;
    }
};

#if defined(__aarch64__)
template <>
struct BiquadCoeffs<SimdMode::Neon> {
    float64x2_t b01;
    float64x2_t b2a1;
    float64x2_t a2v;
    BiquadCoeffs() noexcept { set(1.0, 0.0, 0.0, 0.0, 0.0); }
    inline void set(double nb0, double nb1, double nb2, double na1, double na2) noexcept {
        b01 = vsetq_lane_f64(nb1, vdupq_n_f64(nb0), 1);
        b2a1 = vsetq_lane_f64(na1, vdupq_n_f64(nb2), 1);
        a2v = vdupq_n_f64(na2);
    }
};

template <>
struct AllpassCoeffs<SimdMode::Neon> {
    float64x2_t a12;
    AllpassCoeffs() noexcept { set(0.0, 1.0); }
    inline void set(double na1, double na2) noexcept {
        a12 = vsetq_lane_f64(na2, vdupq_n_f64(na1), 1);
    }
};
#endif

/* ---- Stereo 2nd-order DF2T biquad (shared coeffs, stereo state) ------- */

/* Uses the exact DF2T evaluation order z1 = (b1*x - a1*y) + z2 so the scalar
 * fallback matches reference scalar DF2T bit-for-bit, while NEON evaluates
 * b1*x and b2*x in parallel with y = b0*x + z1 (critical path remains 1 FMA). */
template <SimdMode Mode = kDefaultSimdMode>
struct Biquad2T {
    using V = Vec2<Mode>;

    Biquad2T() noexcept {
        setCoeffs(1.0, 0.0, 0.0, 0.0, 0.0);
        clear();
    }

    void clear() noexcept {
        z1 = V::zero();
        z2 = V::zero();
    }

    void flushDenormals(double thresh = kDenormalThresh) noexcept {
        z1 = V::flushZero(z1, thresh);
        z2 = V::flushZero(z2, thresh);
    }

    void setCoeffs(double nb0, double nb1, double nb2, double na1, double na2) noexcept {
        mC.set(nb0, nb1, nb2, na1, na2);
    }

    /* Second-order Butterworth, bilinear with prewarping (= scipy butter). */
    void butter(double fc, bool high, double fs = 48000.0) noexcept {
        const double k = std::tan(M_PI * clampFilterFreq(fc, fs) / fs);
        const double n = 1.0 / (1.0 + M_SQRT2 * k + k * k);
        double nb0, nb1, nb2;
        if (high) {
            nb0 = n;
            nb1 = -2.0 * n;
            nb2 = n;
        } else {
            nb0 = k * k * n;
            nb1 = 2.0 * nb0;
            nb2 = nb0;
        }
        const double na1 = 2.0 * (k * k - 1.0) * n;
        const double na2 = (1.0 - M_SQRT2 * k + k * k) * n;
        setCoeffs(nb0, nb1, nb2, na1, na2);
    }

    /* RBJ cookbook low shelf, slope 1. */
    void lowShelf(double gainDb, double f0, double fs = 48000.0) noexcept {
        const double A = std::pow(10.0, gainDb / 40.0);
        const double w = 2.0 * M_PI * clampFilterFreq(f0, fs) / fs;
        const double al = std::sin(w) / 2.0 * M_SQRT2;
        const double c = std::cos(w);
        const double sa = 2.0 * std::sqrt(A) * al;
        const double a0 = (A + 1.0) + (A - 1.0) * c + sa;
        const double nb0 = A * ((A + 1.0) - (A - 1.0) * c + sa) / a0;
        const double nb1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * c) / a0;
        const double nb2 = A * ((A + 1.0) - (A - 1.0) * c - sa) / a0;
        const double na1 = -2.0 * ((A - 1.0) + (A + 1.0) * c) / a0;
        const double na2 = ((A + 1.0) + (A - 1.0) * c - sa) / a0;
        setCoeffs(nb0, nb1, nb2, na1, na2);
    }

    inline V step(V x) noexcept {
#if defined(__aarch64__)
        if constexpr (Mode == SimdMode::Neon) {
            const float64x2_t y = vfmaq_laneq_f64(z1.v, x.v, mC.b01, 0);
            const float64x2_t bx1 = vmulq_laneq_f64(x.v, mC.b01, 1);
            const float64x2_t bx2 = vmulq_laneq_f64(x.v, mC.b2a1, 0);
            const float64x2_t d1 = vfmsq_laneq_f64(bx1, y, mC.b2a1, 1);
            z1.v = vaddq_f64(d1, z2.v);
            z2.v = vfmsq_f64(bx2, y, mC.a2v);
            return V(y);
        } else
#endif
        {
            const V y = V::fmaScalar(x, mC.b0, z1);
            const V bx1 = V::mulScalar(x, mC.b1);
            const V bx2 = V::mulScalar(x, mC.b2);
            z1 = V::add(V::fnmaScalar(y, mC.a1, bx1), z2);
            z2 = V::fnmaScalar(y, mC.a2, bx2);
            return y;
        }
    }

  private:
    BiquadCoeffs<Mode> mC;
    V z1, z2;
};

/* ---- Stereo 4th-order Linkwitz-Riley (2 identical biquads, shared coeffs) */

template <SimdMode Mode = kDefaultSimdMode>
struct Lr4Biquad2T {
    using V = Vec2<Mode>;

    Lr4Biquad2T() noexcept {
        setCoeffs(1.0, 0.0, 0.0, 0.0, 0.0);
        clear();
    }

    void clear() noexcept {
        z1a = z2a = V::zero();
        z1b = z2b = V::zero();
    }

    void flushDenormals(double thresh = kDenormalThresh) noexcept {
        z1a = V::flushZero(z1a, thresh);
        z2a = V::flushZero(z2a, thresh);
        z1b = V::flushZero(z1b, thresh);
        z2b = V::flushZero(z2b, thresh);
    }

    void setCoeffs(double nb0, double nb1, double nb2, double na1, double na2) noexcept {
        mC.set(nb0, nb1, nb2, na1, na2);
    }

    void butter(double fc, bool high, double fs = 48000.0) noexcept {
        const double k = std::tan(M_PI * clampFilterFreq(fc, fs) / fs);
        const double n = 1.0 / (1.0 + M_SQRT2 * k + k * k);
        double nb0, nb1, nb2;
        if (high) {
            nb0 = n;
            nb1 = -2.0 * n;
            nb2 = n;
        } else {
            nb0 = k * k * n;
            nb1 = 2.0 * nb0;
            nb2 = nb0;
        }
        const double na1 = 2.0 * (k * k - 1.0) * n;
        const double na2 = (1.0 - M_SQRT2 * k + k * k) * n;
        setCoeffs(nb0, nb1, nb2, na1, na2);
    }

    inline V step(V x) noexcept {
#if defined(__aarch64__)
        if constexpr (Mode == SimdMode::Neon) {
            const float64x2_t y0 = vfmaq_laneq_f64(z1a.v, x.v, mC.b01, 0);
            const float64x2_t bx1a = vmulq_laneq_f64(x.v, mC.b01, 1);
            const float64x2_t bx2a = vmulq_laneq_f64(x.v, mC.b2a1, 0);
            z1a.v = vaddq_f64(vfmsq_laneq_f64(bx1a, y0, mC.b2a1, 1), z2a.v);
            z2a.v = vfmsq_f64(bx2a, y0, mC.a2v);

            const float64x2_t y1 = vfmaq_laneq_f64(z1b.v, y0, mC.b01, 0);
            const float64x2_t bx1b = vmulq_laneq_f64(y0, mC.b01, 1);
            const float64x2_t bx2b = vmulq_laneq_f64(y0, mC.b2a1, 0);
            z1b.v = vaddq_f64(vfmsq_laneq_f64(bx1b, y1, mC.b2a1, 1), z2b.v);
            z2b.v = vfmsq_f64(bx2b, y1, mC.a2v);
            return V(y1);
        } else
#endif
        {
            const V y0 = V::fmaScalar(x, mC.b0, z1a);
            const V bx1a = V::mulScalar(x, mC.b1);
            const V bx2a = V::mulScalar(x, mC.b2);
            z1a = V::add(V::fnmaScalar(y0, mC.a1, bx1a), z2a);
            z2a = V::fnmaScalar(y0, mC.a2, bx2a);

            const V y1 = V::fmaScalar(y0, mC.b0, z1b);
            const V bx1b = V::mulScalar(y0, mC.b1);
            const V bx2b = V::mulScalar(y0, mC.b2);
            z1b = V::add(V::fnmaScalar(y1, mC.a1, bx1b), z2b);
            z2b = V::fnmaScalar(y1, mC.a2, bx2b);
            return y1;
        }
    }

  private:
    BiquadCoeffs<Mode> mC;
    V z1a, z2a, z1b, z2b;
};

/* ---- Stereo 2nd-order allpass H(z) = (a2 + a1 z^-1 + z^-2) / (1 + a1 z^-1 + a2 z^-2) */

template <SimdMode Mode = kDefaultSimdMode>
struct Allpass2T {
    using V = Vec2<Mode>;

    Allpass2T() noexcept {
        setCoeffs(0.0, 1.0);
        clear();
    }

    void clear() noexcept {
        z1 = V::zero();
        z2 = V::zero();
    }

    void flushDenormals(double thresh = kDenormalThresh) noexcept {
        z1 = V::flushZero(z1, thresh);
        z2 = V::flushZero(z2, thresh);
    }

    void setCoeffs(double na1, double na2) noexcept { mC.set(na1, na2); }

    /* Phase-matching allpass algebraically identical to LR4_LP(fc) + LR4_HP(fc):
     * (1 + s^4) / (s^2 + sqrt(2) s + 1)^2 = (s^2 - sqrt(2) s + 1) / (s^2 + sqrt(2) s + 1),
     * mapping under bilinear transform to (a2 + a1 z^-1 + z^-2) / (1 + a1 z^-1 + a2 z^-2)
     * with the same (a1, a2) as a 2nd-order Butterworth filter at fc. */
    void lr4Allpass(double fc, double fs = 48000.0) noexcept {
        const double k = std::tan(M_PI * clampFilterFreq(fc, fs) / fs);
        const double n = 1.0 / (1.0 + M_SQRT2 * k + k * k);
        const double na1 = 2.0 * (k * k - 1.0) * n;
        const double na2 = (1.0 - M_SQRT2 * k + k * k) * n;
        setCoeffs(na1, na2);
    }

    inline V step(V x) noexcept {
#if defined(__aarch64__)
        if constexpr (Mode == SimdMode::Neon) {
            const float64x2_t y = vfmaq_laneq_f64(z1.v, x.v, mC.a12, 1);
            const float64x2_t d = vsubq_f64(x.v, y);
            z1.v = vfmaq_laneq_f64(z2.v, d, mC.a12, 0);
            z2.v = vfmsq_laneq_f64(x.v, y, mC.a12, 1);
            return V(y);
        } else
#endif
        {
            const V y = V::fmaScalar(x, mC.a2, z1);
            const V d = V::sub(x, y);
            z1 = V::fmaScalar(d, mC.a1, z2);
            z2 = V::fnmaScalar(y, mC.a2, x);
            return y;
        }
    }

  private:
    AllpassCoeffs<Mode> mC;
    V z1, z2;
};

using Biquad2 = Biquad2T<kDefaultSimdMode>;
using Lr4Biquad2 = Lr4Biquad2T<kDefaultSimdMode>;
using Allpass2 = Allpass2T<kDefaultSimdMode>;

}  // namespace gaokun

#endif  // GAOKUN_STEREO_SIMD_H
