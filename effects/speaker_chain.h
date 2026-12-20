/*
 * speaker_chain.h -- the speaker-protection half of the gaokun3 effect.
 *
 * WHY THIS EXISTS
 * ---------------
 * Two independent problems, both measured on this device, share the same
 * underlying cause: the speaker's diaphragm excursion is spent where nobody can
 * hear it.
 *
 * (1) Sub-150 Hz is inaudible but eats the whole excursion budget.
 *     Measured with the internal mic at PA=25:
 *         60 Hz   THD -7.9 dB      <-- and only -59 dBFS at the mic,
 *         150 Hz  THD -2.7 dB          i.e. 42 dB below 1 kHz
 *         440 Hz  THD -21.8 dB
 *     The distortion does not move when PA changes, so it is not amplifier
 *     clipping -- it is the driver running out of travel.  Adding an LR4
 *     high-pass at 150 Hz took the 150 Hz distortion from -2.7 to -26.8 dB
 *     while costing 440 Hz / 1 kHz *zero* loudness.  That is how Windows
 *     (Smart PA / Histen APO) gets its loudness, and it is why simply raising
 *     PA never worked: more gain pushes an already-exhausted diaphragm further
 *     past its limit.  Freed excursion is what makes headroom for gain.
 *
 * (2) A post-gain hard clamp is guaranteed to buzz, and an instant-attack
 *     peak limiter modulates highs at twice the bass frequency.
 *     An instant-attack peak follower snaps up on every half-cycle peak of a
 *     180 Hz tone (every 2.78 ms) and decays between peaks, creating 360 Hz
 *     gain ripple that yields -45..-57 dB IMD sidebands on a 2 kHz probe.
 *     Replacing it with a 3 ms look-ahead limiter (sliding minimum over 3 ms
 *     + smooth release + 3 ms moving-average gain filter) bridges the 180 Hz
 *     half-cycle completely, keeps the ceiling exact for every transient, and
 *     pushes dual-tone IMD down dramatically.
 *
 * THE CHAIN
 * ---------
 *     Histen -> LR4 HPF @hpf -> makeup gain -> 3 ms look-ahead limiter -> soft clip
 *               (excursion)     (loudness)     (owns ceiling, low IMD)    (safety)
 *
 * Placement note: the HPF sits *after* Histen on purpose.  Histen's virtual
 * bass works by generating harmonics (>= 2f), which are all above 150 Hz even
 * when the fundamental is at 60 Hz -- so cutting the inaudible fundamental
 * keeps the harmonics that make the bass *sound* present, while handing the
 * excursion budget back.
 *
 * FAILURE POLICY
 * --------------
 * Same spirit as HistenChain: nothing allocates, every stage is bounded, and
 * no stage can emit a NaN.  The soft clipper is the last line of defence and
 * stays idle whenever the limiter is enabled (its knee sits above the -1 dBFS
 * ceiling), so it never colours normal audio.
 *
 * Coefficients are recomputed only when a knob actually changes, so the audio
 * thread pays for the trig calls once per change, not once per block.
 */
#ifndef GAOKUN_SPEAKER_CHAIN_H
#define GAOKUN_SPEAKER_CHAIN_H

#include <cmath>
#include <cstdint>

namespace gaokun {

/* LR4 = two cascaded 2nd-order Butterworth sections, so Q = 1/sqrt(2). */
constexpr float kButterworthQ = 0.70710678f;
constexpr float kTwoPi = 6.283185307179586f;

/* Defaults.  Chosen from the measurements above, not by taste:
 *   hpf     150 Hz   -- the value that fixed the 150 Hz distortion outright
 *   ceiling  -1 dBFS -- leaves the limiter just enough room that it never has
 *                       to reach full scale, so the soft clipper stays idle
 *   release 120 ms   -- long enough not to pump on bass, short enough to
 *                       recover before the next transient
 *   makeup    0 dB   -- deliberately neutral at first: the initial state is
 *                       "excursion fixed, level unchanged", so any loudness
 *                       change the listener hears is the HPF at work and not a
 *                       gain knob.  Raise it afterwards, on purpose. */
constexpr float kDefHpfHz = 150.0f;
constexpr float kDefCeilingDb = -1.0f;
constexpr float kDefReleaseMs = 120.0f;
constexpr float kDefMakeupDb = 0.0f;

/* Sanity bounds.  These exist to reject typos, not to limit the user: a stray
 * property must never turn into a NaN that would poison every sample, and a
 * cutoff outside the range where the filter is numerically well behaved at
 * 48 kHz must never reach the biquads. */
constexpr float kMinHpfHz = 20.0f;
constexpr float kMaxHpfHz = 2000.0f;
constexpr float kMinCeilingDb = -24.0f;
constexpr float kMaxCeilingDb = 0.0f;
constexpr float kMinReleaseMs = 5.0f;
constexpr float kMaxReleaseMs = 2000.0f;
constexpr float kMaxMakeupDb = 24.0f;

/* One biquad, direct form I, with its state.  Double precision on purpose: a
 * 4th-order high-pass at 150 Hz runs with a2 very close to 1, and single
 * precision is exactly where that kind of filter starts to drift.  The cost is
 * negligible at 48 kHz stereo. */
struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;

    void reset() { x1 = x2 = y1 = y2 = 0.0; }

    inline double step(double x) {
        double y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        if (std::fabs(y) < 1e-30) y = 0.0;
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        return y;
    }

    /* RBJ audio-EQ-cookbook high-pass, normalised so that a0 == 1. */
    void setHighPass(double fc, double sr, double q) {
        const double w0 = kTwoPi * fc / sr;
        const double cw = std::cos(w0);
        const double sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha;
        b0 = (1.0 + cw) / 2.0 / a0;
        b1 = -(1.0 + cw) / a0;
        b2 = b0;
        a1 = -2.0 * cw / a0;
        a2 = (1.0 - alpha) / a0;
    }
};

/* Fourth-order Linkwitz-Riley high-pass: two cascaded Butterworth sections. */
struct Lr4 {
    Biquad a, b;

    void reset() {
        a.reset();
        b.reset();
    }
    inline double step(double x) { return b.step(a.step(x)); }
    void setHighPass(double fc, double sr) {
        a.setHighPass(fc, sr, kButterworthQ);
        b.setHighPass(fc, sr, kButterworthQ);
    }
};

class SpeakerChain {
  public:
    /* Above this the soft clipper starts working.  Must sit above the limiter
     * ceiling (at the -1 dBFS default the ceiling is 0.891 linear) so that in
     * normal operation the clipper is never reached -- it is a last resort,
     * not a tone control. */
    static constexpr float kSoftKnee = 0.94f;

    /* Look-ahead duration: 3 ms (144 frames at 48 kHz; up to 1152 at 384 kHz).
     * Fixed-capacity POD buffers keep the chain strictly allocation-free. */
    static constexpr double kLookMs = 3.0;
    static constexpr int kMaxLook = 1152;
    static constexpr int kMaxWin = kMaxLook + 1;

    SpeakerChain() { resetLimiter(); }

    /* Call once from the non-realtime side (createContext / open).
     *
     * Do NOT simplify this by seeding the members and then calling the setters:
     * each setter short-circuits when the value is unchanged, so derived state
     * (mMakeupLin, mCeilLin, mRelStep, mLook, and biquad coefficients) would
     * never be computed. Compute everything explicitly here instead. */
    void configure(float sampleRate) {
        mSr = (std::isfinite(sampleRate) && sampleRate >= 8000.0f && sampleRate <= 384000.0f)
                      ? sampleRate
                      : 48000.0f;

        int look = static_cast<int>(std::lround(kLookMs * 0.001 * static_cast<double>(mSr)));
        if (look < 1) look = 1;
        if (look > kMaxLook) look = kMaxLook;
        mLook = look;
        mWin = look + 1;

        mHpfHz = kDefHpfHz;
        mLeft.setHighPass(mHpfHz, mSr);
        mRight.setHighPass(mHpfHz, mSr);

        mMakeupDb = kDefMakeupDb;
        mMakeupLin = std::pow(10.0f, mMakeupDb / 20.0f);

        mLimitOn = true;
        mCeilingDb = kDefCeilingDb;
        mCeilLin = std::pow(10.0, static_cast<double>(mCeilingDb) / 20.0);
        mReleaseMs = kDefReleaseMs;
        updateReleaseStep();

        reset();
    }

    void reset() {
        mLeft.reset();
        mRight.reset();
        resetLimiter();
        resetStats();
        mSoftClips = 0;
    }

    /* ---- knobs.  All are idempotent and cheap enough to call once per block:
     * a coefficient rebuild happens only when the value actually changes. --- */

    /* fc <= 0 disables the high-pass entirely. */
    void setHighPass(float fc) {
        const float want = (!std::isfinite(fc)) ? kDefHpfHz
                                                : ((fc <= 0.0f) ? 0.0f
                                                                : clampf(fc, kMinHpfHz, kMaxHpfHz));
        if (want == mHpfHz) return;
        mHpfHz = want;
        if (want > 0.0f) {
            mLeft.setHighPass(want, mSr);
            mRight.setHighPass(want, mSr);
        } else {
            mLeft.reset();
            mRight.reset();
        }
    }

    void setMakeupDb(float db) {
        const float want = clampf(db, -60.0f, kMaxMakeupDb);
        if (want == mMakeupDb) return;
        mMakeupDb = want;
        mMakeupLin = std::pow(10.0f, want / 20.0f);
    }

    void setLimiter(bool on, float ceilingDb, float releaseMs) {
        const float c = clampf(ceilingDb, kMinCeilingDb, kMaxCeilingDb);
        const float r = clampf(releaseMs, kMinReleaseMs, kMaxReleaseMs);
        if (on == mLimitOn && c == mCeilingDb && r == mReleaseMs) return;
        const bool modeChanged = (on != mLimitOn);
        const bool ceilChanged = (c != mCeilingDb);
        mLimitOn = on;
        mCeilingDb = c;
        mReleaseMs = r;
        mCeilLin = std::pow(10.0, static_cast<double>(c) / 20.0);
        updateReleaseStep();
        if (modeChanged) {
            resetLimiter();
        } else if (mLimitOn && ceilChanged) {
            /* Ceiling moved mid-stream: tighten buffered gain targets against
             * the samples already sitting in the 3 ms delay ring so even a
             * downward ceiling change never overshoots on in-flight audio. */
            rebuildLimiterCeiling();
        }
    }

    /* ---- the audio path.  Interleaved stereo, processed in place. ------ */

    /* `samples` counts FLOATS (= frames * 2), matching what the HAL hands us.
     * An odd trailing float is left untouched -- the caller owns the tail. */
    void process(float* buf, int samples) {
        if (buf == nullptr || samples <= 1) return;
        if (!engaged()) return;   /* bit-exact wire, and no meter overhead */

        const int n = samples & ~1;
        const bool hpf = (mHpfHz > 0.0f);

        for (int i = 0; i < n; i += 2) {
            float l = buf[i];
            float r = buf[i + 1];

            /* Reject non-finite inputs before they can poison filter or ring state. */
            if (!std::isfinite(l)) l = 0.0f;
            if (!std::isfinite(r)) r = 0.0f;

            if (hpf) {
                l = static_cast<float>(mLeft.step(l));
                r = static_cast<float>(mRight.step(r));
            }

            if (mMakeupLin != 1.0f) {
                l *= mMakeupLin;
                r *= mMakeupLin;
                if (!std::isfinite(l)) l = 0.0f;
                if (!std::isfinite(r)) r = 0.0f;
            }

            if (mLimitOn) {
                stepLimiter(l, r);
            }

            /* Last resort.  Transparent below the knee, asymptotic to +/-1
             * above it -- this is what replaces the hard clamp. */
            const float al = std::fabs(l);
            const float ar = std::fabs(r);
            if (al > mPeakBefore) mPeakBefore = al;
            if (ar > mPeakBefore) mPeakBefore = ar;

            if (al > kSoftKnee) {
                l = softClip(l, al);
                mSoftClips++;
            }
            if (ar > kSoftKnee) {
                r = softClip(r, ar);
                mSoftClips++;
            }

            buf[i] = l;
            buf[i + 1] = r;

            const float oal = std::fabs(l);
            const float oar = std::fabs(r);
            if (oal > mPeakAfter) mPeakAfter = oal;
            if (oar > mPeakAfter) mPeakAfter = oar;
        }
    }

    /* ---- reporting ---------------------------------------------------- */

    bool hpfOn() const { return mHpfHz > 0.0f; }
    float hpfHz() const { return mHpfHz; }
    float makeupDb() const { return mMakeupDb; }
    bool limiterOn() const { return mLimitOn; }
    float ceilingDb() const { return mLimitOn ? mCeilingDb : 0.0f; }
    float releaseMs() const { return mLimitOn ? mReleaseMs : 0.0f; }

    /* Look-ahead latency in frames when limiter is active (0 when off). */
    int lookAheadFrames() const { return mLimitOn ? mLook : 0; }

    /* Worst-case gain reduction in dB (a positive number) since the last
     * resetStats().  Zero means the limiter never engaged, which is the
     * expected reading for material that is not already near full scale. */
    double maxGainReductionDb() const { return mGrMaxDb; }
    uint64_t softClipCount() const { return mSoftClips; }
    float peakBefore() const { return mPeakBefore; }
    float peakAfter() const { return mPeakAfter; }

    void resetStats() {
        mGrMaxDb = 0.0;
        mPeakBefore = mPeakAfter = 0.0f;
    }

    /* True when at least one stage is actually doing something. */
    bool engaged() const { return (mHpfHz > 0.0f) || (mMakeupLin != 1.0f) || mLimitOn; }

    /* Short, log-friendly summary of the active configuration. */
    const char* tag() const {
        if (!engaged()) return "SPK:off";
        if (mHpfHz > 0.0f && mLimitOn) return "SPK:hpf+lim";
        if (mHpfHz > 0.0f) return "SPK:hpf";
        if (mLimitOn) return "SPK:lim";
        return "SPK:gain";
    }

  private:
    /* Sliding minimum over the last mWin pushes (monotonic queue, amortized O(1)). */
    struct MinWindow {
        double v[kMaxWin + 1] = {};
        int64_t t[kMaxWin + 1] = {};
        int head = 0, size = 0;

        void clear() { head = size = 0; }

        double push(double x, int64_t now, int win) {
            const int cap = win + 1;
            while (size > 0 && v[(head + size - 1) % cap] >= x) size--;
            const int at = (head + size) % cap;
            v[at] = x;
            t[at] = now;
            size++;
            while (size > 0 && t[head] <= now - win) {
                head = (head + 1) % cap;
                size--;
            }
            return v[head];
        }
    };

    void updateReleaseStep() {
        const double samples = static_cast<double>(mReleaseMs) * 0.001 * static_cast<double>(mSr);
        /* Multiplicative gain recovery exp(+1/tau) matches exponential envelope decay exp(-1/tau). */
        mRelStep = std::exp(1.0 / (samples > 1.0 ? samples : 1.0));
    }

    void resetLimiter() {
        for (int i = 0; i < mWin; i++) {
            mDelay[i][0] = 0.0f;
            mDelay[i][1] = 0.0f;
            mR[i] = 1.0;
        }
        mMin.clear();
        mFrame = 0;
        mPos = 0;
        mRPrev = 1.0;
        mSum = static_cast<double>(mWin);
    }

    /* Re-derive buffered gain targets after a live ceiling adjustment while keeping
     * the stereo audio delay ring intact. */
    void rebuildLimiterCeiling() {
        mMin.clear();
        double worst = 1.0;
        for (int i = 1; i < mWin; i++) {
            const int idx = (mPos + i) % mWin;
            const double pk = std::fmax(std::fabs(static_cast<double>(mDelay[idx][0])),
                                        std::fabs(static_cast<double>(mDelay[idx][1])));
            const double need = (pk > mCeilLin && pk > 1e-12) ? (mCeilLin / pk) : 1.0;
            if (need < worst) worst = need;
            mMin.push(need, mFrame - mWin + i, mWin);
        }
        double sum = 0.0;
        for (int i = 0; i < mWin; i++) {
            if (mR[i] > worst) mR[i] = worst;
            sum += mR[i];
        }
        if (mRPrev > worst) mRPrev = worst;
        mSum = sum;
    }

    /* Linked-stereo 3 ms look-ahead limiter:
     *   1. Push incoming frame into mWin-frame delay ring; compute required gain `need <= 1`.
     *   2. Sliding minimum over mWin frames bridges bass half-cycles (3 ms > 2.78 ms @ 180 Hz)
     *      and ensures every sample in the delay ring sees at least its required attenuation.
     *   3. Smooth multiplicative release (time constant mReleaseMs).
     *   4. mWin-point moving average shapes the gain envelope into a smooth 3 ms ramp whose
     *      value at the moment a peak exits the delay ring is strictly <= need. */
    inline void stepLimiter(float& l, float& r) {
        const double dl = static_cast<double>(l);
        const double dr = static_cast<double>(r);
        const double peak = std::fmax(std::fabs(dl), std::fabs(dr));
        const double need = (peak > mCeilLin && peak > 1e-12) ? (mCeilLin / peak) : 1.0;

        mDelay[mPos][0] = l;
        mDelay[mPos][1] = r;

        const double m = mMin.push(need, mFrame, mWin);
        mFrame++;

        double curR = mRPrev * mRelStep;
        if (curR > 1.0) curR = 1.0;
        if (m < curR) curR = m;
        mRPrev = curR;

        mSum += curR - mR[mPos];
        mR[mPos] = curR;
        if (mPos == 0) {
            /* Recompute running sum once per lap to eliminate floating-point drift. */
            double s = 0.0;
            for (int k = 0; k < mWin; k++) s += mR[k];
            mSum = s;
        }

        double g = mSum / static_cast<double>(mWin);
        if (g > 1.0) g = 1.0;
        if (g < 0.0) g = 0.0;

        if (g < 1.0) {
            const double grDb = -20.0 * std::log10(g > 1e-6 ? g : 1e-6);
            if (grDb > mGrMaxDb) mGrMaxDb = grDb;
        }

        int old = mPos + 1;
        if (old >= mWin) old = 0;
        const float gf = static_cast<float>(g);
        l = mDelay[old][0] * gf;
        r = mDelay[old][1] * gf;
        mPos = old;
    }

    static float clampf(float v, float lo, float hi) {
        if (!std::isfinite(v)) return lo; /* NaN/Inf -> safe default */
        return v < lo ? lo : (v > hi ? hi : v);
    }

    /* `a` is already |x| -- passed in so the caller does not compute it twice. */
    static float softClip(float x, float a) {
        const float s = (x < 0.0f) ? -1.0f : 1.0f;
        if (a <= kSoftKnee) return x;
        const float range = 1.0f - kSoftKnee;
        const float over = a - kSoftKnee;
        const float shaped = kSoftKnee + range * (1.0f - std::exp(-over / range));
        return s * shaped;
    }

    float mSr = 48000.0f;
    int mLook = 144;
    int mWin = 145;

    float mHpfHz = 0.0f;
    Lr4 mLeft, mRight;          /* POD state, so the chain stays allocation-free */

    float mMakeupDb = kDefMakeupDb;
    float mMakeupLin = 1.0f;

    bool mLimitOn = true;
    float mCeilingDb = kDefCeilingDb;
    double mCeilLin = 0.8912509381337456;
    float mReleaseMs = kDefReleaseMs;
    double mRelStep = 1.0;

    /* 3 ms look-ahead limiter state (zero heap allocation). */
    MinWindow mMin;
    int64_t mFrame = 0;
    int mPos = 0;
    double mRPrev = 1.0;
    double mSum = 145.0;
    double mR[kMaxWin] = {};
    float mDelay[kMaxWin][2] = {};

    /* stats, reset by the caller once per meter window */
    double mGrMaxDb = 0.0;
    uint64_t mSoftClips = 0;
    float mPeakBefore = 0.0f;
    float mPeakAfter = 0.0f;
};

}  // namespace gaokun

#endif  // GAOKUN_SPEAKER_CHAIN_H
