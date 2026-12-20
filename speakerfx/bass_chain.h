/*
 * bass_chain.h -- the speaker processing that runs in the audio HAL.
 *
 * WHY THIS EXISTS
 * ---------------
 * The two WSA8835 speakers give almost nothing below ~150 Hz and fall about
 * 12 dB per octave below ~500 Hz, but on their own they stay clean at full
 * scale down to 75 Hz.  This chain spends the headroom the current level
 * leaves on bass, without the bass ever pumping the rest of the mix.
 *
 * It runs on the speaker PCM in the audio HAL (speakerfx.cpp), after
 * AudioFlinger has mixed everything: music, games' FAST tracks, ringtones and
 * UI sounds all go through it, so its ceiling holds for every sound the
 * speakers play.
 *
 * THE CHAIN (48 kHz stereo only -- the fixed filters are designed for it)
 * ---------
 *   x -> LR4 split @ xoverHz
 *        high band -> AP2 @ lowHpHz -> low shelf shelfDb --------+-> base
 *        low band, mono -> harmonics ----------------------------'
 *        high band, shelf dynTargetDb minus shelfDb -------------+
 *        low band, split @ lowHpHz:                              |
 *          above, + lowBoostDb ----------------------------------+--> extra
 *          below, + lowSubDb ------------------------------------+
 *   base  -> band-split dynamics (3 kHz ramp control) -> outer-band XTC -> baseTrimDb
 *   extra -> matching AP2 phase alignment (MBC + XTC crossovers)
 *   out = (base + gb * extra) * gf, both gains from one look-ahead
 *
 * NUMERICS AND PERFORMANCE
 * ------------------------
 * Everything runs in double precision: the low-band poles sit within 0.2 % of
 * z = 1.  All symmetric stereo filters and the Hilbert A/B allpass pairs use
 * ARM64 NEON float64x2_t (stereo_simd.h) with an equivalent scalar fallback on
 * non-ARM64 hosts.  The MBC gain computer runs at 3 kHz (K=16) with 16-sample
 * linear gain interpolation, ring indices use power-of-2 bitmasks, and filter /
 * envelope states flush sub-1e-60 residuals periodically to avoid denormal
 * stalls during silence.  configure() only computes coefficients and reset()
 * only clears state; neither allocates, and step() is strictly bounded per
 * frame.  Latency is kLook samples (3 ms).
 */
#ifndef GAOKUN_BASS_CHAIN_H
#define GAOKUN_BASS_CHAIN_H

#include <cmath>
#include <cstddef>

#include "bass_chain_coeffs.h"
#include "stereo_simd.h"

namespace gaokun {

/* Defaults are what ships; speakerfx.cpp reads a subset from properties. */
struct BassParams {
    bool reference = false;      /* true: A/B reference */
    double xoverHz = 150.0;
    double shelfDb = 8.0;        /* fixed upper-bass shelf, always there */
    double dynTargetDb = 12.0;   /* shelf the extra group tops up to */
    double shelfHz = 250.0;
    double lowBoostDb = 14.0;    /* the real band lowHpHz..xoverHz, in the extra group */
    double lowHpHz = 50.0;       /* where that band ends; 0 = it goes all the way down */
    double lowSubDb = 10.0;      /* the band under lowHpHz (<= -60: removed), extra group */
    double baseTrimDb = -3.0;    /* fixed trim of base, room for the extra group */
    double lcSlope = 0.15;       /* loudness compensation, dB per dB under lcRefDb */
    double lcRefDb = -19.0;      /* paired with +8 dB makeup & -4 dB 1..12 speaker curve */
    double lcMaxDb = 12.0;
    double lcTauS = 4.0;
    double lcGateDb = -74.0;
    double lcShelfFrac = 0.5;
    double srcHpHz = 30.0;
    double weights[3] = {1.0, 0.4, 0.15};   /* harmonics 2, 3, 4 */
    double harmHpHz = 140.0;
    double harmLpHz = 500.0;
    double vbGainDb = -9.0;      /* <= -60: no harmonics */
    double envRelMs = 80.0;
    double onsetMs = 30.0;
    double makeupDb = 8.0;
    double ceilingDb = -1.0;
    double lowCeilingDb = -4.0;  /* <150 Hz real-bass peak cap in dBFS (>= 0: off) */
    double releaseDbPerS = 60.0;
    double bassReleaseMs = 150.0;
    double extraHeadroomMarginDb = 1.0; /* soft headroom margin above |base| for extra (<= 0: legacy cliff) */
    bool mbcOn = true;
    bool mbcExtraAlign = true;   /* align extra with MBC 500 Hz + 4 kHz allpass phase */
    double mbcRatio = 1.6;
    double mbcBoostDb = 4.0;
    double mbcCutDb = 4.0;
    double mbcXover1 = 500.0;
    double mbcXover2 = 4000.0;
    double mbcAttMs[3] = {25.0, 10.0, 10.0};
    double mbcRelMs = 150.0;
    double mbcRefS = 1.5;
    double mbcGateDb = -60.0;
    double mbcWarmMs = 200.0;
    double mbcQuietS = 1.0;
    double xtcK = 0.80;          /* 0: no crosstalk cancellation */
    bool xtcOuterBand = true;    /* true: band-limit outside the physical XTC feedback loop */
    double xtcSpanCm = 26.0;     /* distance between the two speakers */
    double xtcDistCm = 30.0;     /* listening distance */
    double xtcLoHz = 250.0;
    double xtcHiHz = 8000.0;
};

template <SimdMode Mode = kDefaultSimdMode, int MbcStride = 16>
class BassChainT {
    static_assert(MbcStride >= 1, "MbcStride must be positive");

  public:
    static constexpr double kFs = 48000.0;
    static constexpr int kLook = 144;            /* 3 ms; even, so the window is centred */
    static constexpr int kWin = kLook + 1;
    static constexpr int kMbcStride = MbcStride; /* 16 => 3 kHz control rate; 1 => per-sample */

    BassChainT() noexcept { reset(); }

    /* New coefficients; filter states and the look-ahead are kept, so a knob
     * moved during playback is heard as a change, not as a restart. */
    void configure(const BassParams &p) noexcept {
        const bool firstConfigure = !mConfigured;
        mP = p;
        mConfigured = true;
        const double split = p.lowHpHz > 0.0 ? p.lowHpHz : 20.0;
        mLo.butter(p.xoverHz, false, kFs);
        mHi.butter(p.xoverHz, true, kFs);
        mLowHp.butter(split, true, kFs);
        mLowLp.butter(split, false, kFs);
        mHiAp.lr4Allpass(split, kFs);
        if (p.lowHpHz <= 0.0) {
            mLowHp.clear();
            mLowLp.clear();
            mHiAp.clear();
        }
        mShelf.lowShelf(p.shelfDb, p.shelfHz, kFs);
        mFull.lowShelf(p.dynTargetDb, p.shelfHz, kFs);

        mSrcHp.butter(p.srcHpHz, true);
        for (int s = 0; s < 2; s++) {
            mHarmHp[s].butter(p.harmHpHz, true);
        }
        mHarmLp.butter(p.harmLpHz, false);
        const double envRelMs = p.envRelMs > 0.1 ? p.envRelMs : 0.1;
        const double onsetMs = p.onsetMs > 0.1 ? p.onsetMs : 0.1;
        mEnvAttFast = std::exp(-1.0 / (0.1e-3 * kFs));
        mEnvRel = std::exp(-1.0 / (envRelMs * 1e-3 * kFs));
        mEnvAttOnset = std::exp(-1.0 / (onsetMs * 1e-3 * kFs));
        mVbGain = p.vbGainDb > -60.0 ? std::pow(10.0, p.vbGainDb / 20.0) : 0.0;
        if (mVbGain <= 0.0) {
            mSrcHp.clear();
            for (auto &b : mHarmHp) b.clear();
            mHarmLp.clear();
            mHarmGen.clear();
        }

        mMakeup = std::pow(10.0, p.makeupDb / 20.0);
        mLowBoost = std::pow(10.0, p.lowBoostDb / 20.0);
        mLowSub = p.lowSubDb > -60.0 ? std::pow(10.0, p.lowSubDb / 20.0) : 0.0;
        if (mLowSub <= 0.0) mLowLp.clear();

        const double lcTauS = p.lcTauS > 1e-3 ? p.lcTauS : 1e-3;
        mLcA = std::exp(-kLcBlock / (lcTauS * kFs));
        if (firstConfigure) {
            mLcEst = std::pow(10.0, p.lcRefDb / 10.0);
        }
        if (p.lcSlope <= 0.0) {
            /* Off: no compensation left over from before. */
            mLcDb = 0.0;
            mLcSum = 0.0;
            mLcCount = 0;
        }
        mLcGate = std::pow(10.0, p.lcGateDb / 10.0);
        applyLc();

        mBaseTrim = std::pow(10.0, p.baseTrimDb / 20.0);
        mCeil = std::pow(10.0, p.ceilingDb / 20.0);
        mLowCeil = p.lowCeilingDb < 0.0 ? std::pow(10.0, p.lowCeilingDb / 20.0) : 0.0;
        const double bassRelMs = p.bassReleaseMs > 0.1 ? p.bassReleaseMs : 0.1;
        const double relDbPerS = p.releaseDbPerS > 0.1 ? p.releaseDbPerS : 0.1;
        mStepB = 1.0 / (bassRelMs * 1e-3 * kFs);
        mStepF = std::pow(10.0, relDbPerS / kFs / 20.0);
        mExtraMargin = p.extraHeadroomMarginDb > 0.0
                               ? std::pow(10.0, p.extraHeadroomMarginDb / 20.0)
                               : 1.0;
        configureXtc(p);
        configureMbc(p);
    }

    /* Start from silence: filter states, envelopes and the look-ahead. */
    void reset() noexcept {
        mLo.clear();
        mHi.clear();
        mLowHp.clear();
        mLowLp.clear();
        mHiAp.clear();
        mShelf.clear();
        mFull.clear();

        mSrcHp.clear();
        for (auto &b : mHarmHp) b.clear();
        mHarmLp.clear();
        mHarmGen.clear();

        for (int i = 0; i < kWin; i++) {
            mRB[i] = mRF[i] = 1.0;
            mBase[i] = V::zero();
            mExtra[i] = V::zero();
        }
        mMinB.clear();
        mMinF.clear();
        mSumB = mSumF = kWin;
        mFrame = 0;
        mRBPrev = mRFPrev = 1.0;
        mPos = 0;

        mLcEst = std::pow(10.0, mP.lcRefDb / 10.0);
        mLcSum = 0.0;
        mLcCount = 0;
        mLcDb = 0.0;
        mLcWarm = kLcWarmBlocks;
        mLcWarmSum = 0.0;
        mLcWarmN = 0;
        mLcQuiet = 0;
        applyLc();

        clearMbcState();
        mMbcActive = mConfigured && mP.mbcOn && !mP.reference;

        clearXtcState();
        mFlushTick = 0;
        resetStats();
    }

    /* One stereo frame; returns the frame kLook samples ago. */
    void step(double inL, double inR, double &outL, double &outR) noexcept {
        const V in = V::make(inL, inR);
        V base, extra;
        V lowReal = V::zero();
        if (mP.reference) {
            base = V::mulScalar(V::mulScalar(in, mMakeup), mBaseTrim);
            extra = V::zero();
        } else {
            const V lo = mLo.step(in);
            V hi = mHi.step(in);
            V loX = lo;
            V loSub = V::zero();
            if (mP.lowHpHz > 0.0) {
                loX = mLowHp.step(lo);
                if (mLowSub > 0.0) loSub = mLowLp.step(lo);
                hi = mHiAp.step(hi);
            }
            const V fixed = mShelf.step(hi);
            const V full = mFull.step(hi);
            const double vb =
                    mVbGain > 0.0 ? harmonics(0.5 * (lo.lane0() + lo.lane1())) * mVbGain : 0.0;
            base = V::mulScalar(V::add(fixed, V::splat(vb)), mMakeup);
            V shelfExtra = V::mulScalar(V::mulScalar(V::sub(full, fixed), mShelfLc), mMakeup);
            lowReal = V::mulScalar(V::mulScalar(loX, mLowLc), mMakeup);
            if (mLowSub > 0.0) {
                lowReal = V::add(lowReal, V::mulScalar(V::mulScalar(loSub, mLowSub), mMakeup));
            }
            if (mP.mbcOn) {
                mbc(base);
                if (mP.mbcExtraAlign) {
                    shelfExtra = mExtraMbcAp2.step(mExtraMbcAp1.step(shelfExtra));
                    lowReal = mLowMbcAp2.step(mLowMbcAp1.step(lowReal));
                }
            }
            if (mXtcK > 0.0) {
                if (mP.xtcOuterBand) {
                    const double bL = base.lane0();
                    const double bR = base.lane1();
                    const double deltaS = xtcOuterDelta(0.5 * (bL - bR));
                    base = mXtcBaseApHi.step(mXtcBaseApLo.step(base));
                    shelfExtra = mXtcExtraApHi.step(mXtcExtraApLo.step(shelfExtra));
                    lowReal = mXtcLowApHi.step(mXtcLowApLo.step(lowReal));
                    base = V::add(base, V::make(deltaS, -deltaS));
                } else {
                    const double bL = base.lane0();
                    const double bR = base.lane1();
                    const double m = 0.5 * (bL + bR);
                    const double side = xtcLegacy(0.5 * (bL - bR));
                    base = V::make(m + side, m - side);
                }
            }
            extra = V::add(shelfExtra, lowReal);
            base = V::mulScalar(base, mBaseTrim);
        }

        /* The block that ends with this frame sets the compensation for the
         * next block (this frame used the one from the block before). */
        if (mP.lcSlope > 0.0) {
            mLcSum += V::sumSqHalf(in);
            if (++mLcCount == kLcBlock) {
                const double pw = mLcSum / kLcBlock;
                if (pw > mLcGate) {
                    mLcQuiet = 0;
                    if (mLcWarm > 0) {
                        mLcWarmSum += pw;
                        mLcEst = mLcWarmSum / ++mLcWarmN;
                        mLcWarm--;
                    } else {
                        mLcEst = mLcA * mLcEst + (1.0 - mLcA) * pw;
                    }
                } else if (++mLcQuiet > kLcQuietBlocks) {
                    mLcWarm = kLcWarmBlocks;
                    mLcWarmSum = 0.0;
                    mLcWarmN = 0;
                    mLcQuiet = kLcQuietBlocks;
                }
                const double est = mLcEst > 1e-20 ? mLcEst : 1e-20;
                double c = mP.lcSlope * (mP.lcRefDb - 10.0 * std::log10(est));
                mLcDb = c < 0.0 ? 0.0 : (c > mP.lcMaxDb ? mP.lcMaxDb : c);
                applyLc();
                mLcSum = 0.0;
                mLcCount = 0;
            }
        }

        /* Gains this frame could take.
         *
         * Legacy (extraHeadroomMarginDb <= 0): extra fits strictly under mCeil
         * beside base, and needF covers base alone.
         *
         * Soft headroom (extraHeadroomMarginDb > 0): extra fits under
         * C_eff = max(mCeil, peakBase, mExtraMargin * |base[ch]|), so base barely
         * crossing mCeil does not zero needB for 150 ms, while extra can never
         * add more than extraHeadroomMarginDb to gf.  needF covers both |base|
         * and |base + needB * extra|; by convexity, |(base + gB * extra) * gF|
         * <= mCeil holds strictly for all 0 <= gB <= needB and 0 <= gF <= needF.
         *
         * Fast-path: since effCeil[ch] >= baseCeil >= mCeil, |base + extra| <= baseCeil
         * guarantees needB == 1.0 without executing either division. */
        const double peakBase = V::maxAbs(base);
        const double baseCeil = mExtraMargin > 1.0 ? std::fmax(mCeil, peakBase) : mCeil;
        const double sumPeak = V::maxAbs(V::add(base, extra));
        double needB = 1.0;
        if (sumPeak > baseCeil) {
            const double bL = base.lane0(), bR = base.lane1();
            const double eL = extra.lane0(), eR = extra.lane1();
            const double effL = mExtraMargin > 1.0
                                        ? std::fmax(baseCeil, mExtraMargin * std::fabs(bL))
                                        : mCeil;
            const double effR = mExtraMargin > 1.0
                                        ? std::fmax(baseCeil, mExtraMargin * std::fabs(bR))
                                        : mCeil;
            if (eL > 0.0) {
                double lim = (effL - bL) / eL;
                if (lim < 0.0) lim = 0.0;
                if (lim < needB) needB = lim;
            } else if (eL < 0.0) {
                double lim = (-effL - bL) / eL;
                if (lim < 0.0) lim = 0.0;
                if (lim < needB) needB = lim;
            }
            if (eR > 0.0) {
                double lim = (effR - bR) / eR;
                if (lim < 0.0) lim = 0.0;
                if (lim < needB) needB = lim;
            } else if (eR < 0.0) {
                double lim = (-effR - bR) / eR;
                if (lim < 0.0) lim = 0.0;
                if (lim < needB) needB = lim;
            }
        }
        /* Independent <150 Hz excursion cap: time-aligned with base/extra through
         * identical Allpass2 chains, so the 3 ms look-ahead holds |gB * lowReal| <= mLowCeil. */
        if (mLowCeil > 0.0) {
            const double lowPeak = V::maxAbs(lowReal);
            if (lowPeak > mLowCeil) {
                const double lim = mLowCeil / lowPeak;
                if (lim < needB) needB = lim;
            }
        }
        /* By convexity of |base + t*extra| on [0, needB], covering both endpoints
         * guarantees |(base + gB * extra) * gF| <= mCeil for all 0 <= gB <= needB. */
        const double peakTotal =
                (needB == 1.0) ? std::fmax(peakBase, sumPeak)
                               : std::fmax(peakBase, V::maxAbs(V::fmaScalar(extra, needB, base)));
        const double needF = peakTotal > mCeil ? mCeil / peakTotal : 1.0;

        /* The ring holds the last kWin frames; mPos is where this one goes.
         * The oldest entry (mPos + 1) is the frame that leaves now. */
        mBase[mPos] = base;
        mExtra[mPos] = extra;

        const double mB = mMinB.push(needB, mFrame);
        const double mF = mMinF.push(needF, mFrame);
        mFrame++;
        double rB = mRBPrev + mStepB;
        if (rB > 1.0) rB = 1.0;
        if (mB < rB) rB = mB;
        double rF = mRFPrev * mStepF;
        if (rF > 1.0) rF = 1.0;
        if (mF < rF) rF = mF;
        mRBPrev = rB;
        mRFPrev = rF;

        /* Running sums over the window; recomputed exactly once per lap so the
         * rounding never accumulates. */
        mSumB += rB - mRB[mPos];
        mSumF += rF - mRF[mPos];
        mRB[mPos] = rB;
        mRF[mPos] = rF;
        if (mPos == 0) {
            double sB = 0.0, sF = 0.0;
            for (int i = 0; i < kWin; i++) {
                sB += mRB[i];
                sF += mRF[i];
            }
            mSumB = sB;
            mSumF = sF;
        }
        double gB = mSumB / static_cast<double>(kWin);
        double gF = mSumF / static_cast<double>(kWin);
        if (gB < 0.0) gB = 0.0;
        else if (gB > 1.0) gB = 1.0;
        if (gF < 0.0) gF = 0.0;
        else if (gF > 1.0) gF = 1.0;
        if (gB < mMinGB) mMinGB = gB;
        if (gF < mMinGF) mMinGF = gF;

        const int old = (mPos + 1 == kWin) ? 0 : (mPos + 1);
        const V out = V::mulScalar(V::fmaScalar(mExtra[old], gB, mBase[old]), gF);
        outL = out.lane0();
        outR = out.lane1();
        mPos = old;

        if (!mP.reference && ++mFlushTick >= kFlushStride) {
            mFlushTick = 0;
            flushDenormals();
        }
    }

    /* ---- reporting, for the log --------------------------------------- */

    double loudnessCompDb() const noexcept { return mLcDb; }
    double minBassGain() const noexcept { return mMinGB; }
    double minFullGain() const noexcept { return mMinGF; }
    void resetStats() noexcept { mMinGB = mMinGF = 1.0; }

  private:
    using V = Vec2<Mode>;

    static constexpr int kXtcMaxDelay = 32;
    static constexpr int kXtcRingCap = 64;       /* power of 2 > kXtcMaxDelay */
    static constexpr int kXtcRingMask = kXtcRingCap - 1;
    static constexpr int kLcBlock = 480;
    static constexpr int kLcWarmBlocks = 20;     /* 200 ms */
    static constexpr int kLcQuietBlocks = 100;   /* 1 s */
    static constexpr int kFlushStride = 32;      /* periodic denormal flush interval */

    void applyLc() noexcept {
        mLowLc = mLowBoost * std::pow(10.0, mLcDb / 20.0);
        mShelfLc = std::pow(10.0, mP.lcShelfFrac * mLcDb / 20.0);
    }

    void flushDenormals() noexcept {
        mLo.flushDenormals();
        mHi.flushDenormals();
        mLowHp.flushDenormals();
        mLowLp.flushDenormals();
        mHiAp.flushDenormals();
        mShelf.flushDenormals();
        mFull.flushDenormals();

        mSrcHp.flushDenormals();
        for (auto &b : mHarmHp) b.flushDenormals();
        mHarmLp.flushDenormals();
        mHarmGen.flushDenormals();

        mMbcLo.flushDenormals();
        mMbcRest.flushDenormals();
        mMbcMid.flushDenormals();
        mMbcHi.flushDenormals();
        mMbcLowAp.flushDenormals();
        mExtraMbcAp1.flushDenormals();
        mExtraMbcAp2.flushDenormals();
        mLowMbcAp1.flushDenormals();
        mLowMbcAp2.flushDenormals();
        for (auto &b : mMbcBand) {
            b.fast = flushScalar(b.fast, kDenormalPowerThresh);
            b.gain = flushScalar(b.gain);
        }

        mXtcShadow.flushDenormals();
        mXtcHp.flushDenormals();
        mXtcLp.flushDenormals();
        for (auto &b : mXtcBandHp) b.flushDenormals();
        for (auto &b : mXtcBandLp) b.flushDenormals();
        mXtcBaseApLo.flushDenormals();
        mXtcBaseApHi.flushDenormals();
        mXtcExtraApLo.flushDenormals();
        mXtcExtraApHi.flushDenormals();
        mXtcLowApLo.flushDenormals();
        mXtcLowApHi.flushDenormals();
        for (double &v : mXtcRing) v = flushScalar(v);
    }

    /* Sliding minimum over the last kWin pushes: power-of-2 ring capacity
     * eliminates integer modulo on the hot path. */
    struct MinWindow {
        static constexpr int kCap = 256;         /* power of 2 > kWin */
        static constexpr int kMask = kCap - 1;
        double v[kCap] = {};
        long long t[kCap] = {};
        int head = 0, size = 0;
        void clear() noexcept { head = size = 0; }
        double push(double x, long long now) noexcept {
            while (size > 0 && v[(head + size - 1) & kMask] >= x) size--;
            const int at = (head + size) & kMask;
            v[at] = x;
            t[at] = now;
            size++;
            while (t[head] <= now - kWin) {
                head = (head + 1) & kMask;
                size--;
            }
            return v[head];
        }
    };

    /* Mono scalar DF2T biquad (used for mono harmonics and XTC side paths). */
    struct Biquad {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
        void clear() noexcept { z1 = z2 = 0.0; }
        void flushDenormals() noexcept {
            z1 = flushScalar(z1);
            z2 = flushScalar(z2);
        }
        double step(double x) noexcept {
            const double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
        void butter(double fc, bool high) noexcept {
            const double k = std::tan(M_PI * clampFilterFreq(fc, kFs) / kFs);
            const double n = 1.0 / (1.0 + M_SQRT2 * k + k * k);
            if (high) {
                b0 = n;
                b1 = -2.0 * n;
                b2 = n;
            } else {
                b0 = k * k * n;
                b1 = 2.0 * b0;
                b2 = b0;
            }
            a1 = 2.0 * (k * k - 1.0) * n;
            a2 = (1.0 - M_SQRT2 * k + k * k) * n;
        }
    };

    /* First-order section (b0 + b1 z^-1) / (1 + a1 z^-1), DF2T. */
    struct First {
        double b0 = 1, b1 = 0, a1 = 0, z1 = 0;
        void clear() noexcept { z1 = 0.0; }
        void flushDenormals() noexcept { z1 = flushScalar(z1); }
        double step(double x) noexcept {
            const double y = b0 * x + z1;
            z1 = b1 * x - a1 * y;
            return y;
        }
    };

    static double lr4(Biquad (&f)[2], double x) noexcept { return f[1].step(f[0].step(x)); }

    void clearXtcState() noexcept {
        mXtcShadow.clear();
        mXtcHp.clear();
        mXtcLp.clear();
        for (auto &b : mXtcBandHp) b.clear();
        for (auto &b : mXtcBandLp) b.clear();
        mXtcBaseApLo.clear();
        mXtcBaseApHi.clear();
        mXtcExtraApLo.clear();
        mXtcExtraApHi.clear();
        mXtcLowApLo.clear();
        mXtcLowApHi.clear();
        for (double &v : mXtcRing) v = 0.0;
        mXtcPos = 0;
    }

    /* Brown-Duda head shadow (alpha_min 0.1 at 150 degrees, head radius
     * 8.75 cm), Woodworth delay, bilinear without prewarping. */
    void configureXtc(const BassParams &p) noexcept {
        mXtcK = p.xtcK <= 0.0 ? 0.0 : (p.xtcK > 0.99 ? 0.99 : p.xtcK);
        const double a = 0.0875, c = 343.0;
        const double dist = p.xtcDistCm > 1.0 ? p.xtcDistCm : 1.0;
        const double span = p.xtcSpanCm > 0.1 ? p.xtcSpanCm : 0.1;
        const double theta = std::atan((span / 2.0) / dist);
        int d = static_cast<int>(std::lround(a / c * (theta + std::sin(theta)) * kFs));
        mXtcDelay = d < 1 ? 1 : (d > kXtcMaxDelay ? kXtcMaxDelay : d);
        auto alpha = [](double incDeg) {
            return 1.05 + 0.95 * std::cos(incDeg * M_PI / 180.0 * 180.0 / 150.0);
        };
        const double thetaDeg = theta * 180.0 / M_PI;
        const double ai = alpha(90.0 - thetaDeg), ac = alpha(90.0 + thetaDeg);
        const double w0 = 2.0 * c / a;
        const double kc = 2.0 * kFs * ac / w0, ki = 2.0 * kFs * ai / w0;
        mXtcShadow.b0 = (kc + 1.0) / (ki + 1.0);
        mXtcShadow.b1 = (1.0 - kc) / (ki + 1.0);
        mXtcShadow.a1 = (1.0 - ki) / (ki + 1.0);
        mXtcHp.butter(p.xtcLoHz, true);
        mXtcLp.butter(p.xtcHiHz, false);
        for (int s = 0; s < 2; s++) {
            mXtcBandHp[s].butter(p.xtcLoHz, true);
            mXtcBandLp[s].butter(p.xtcHiHz, false);
        }
        mXtcBaseApLo.lr4Allpass(p.xtcLoHz, kFs);
        mXtcBaseApHi.lr4Allpass(p.xtcHiHz, kFs);
        mXtcExtraApLo.lr4Allpass(p.xtcLoHz, kFs);
        mXtcExtraApHi.lr4Allpass(p.xtcHiHz, kFs);
        mXtcLowApLo.lr4Allpass(p.xtcLoHz, kFs);
        mXtcLowApHi.lr4Allpass(p.xtcHiHz, kFs);
        if (mXtcK <= 0.0 || p.reference) {
            clearXtcState();
        }
    }

    /* Outer-band physical XTC: returns (H_phys - 1) * LP4(hi) * HP4(lo) * s,
     * where H_phys = 1 / (1 - k * H_shadow * z^-D).  Adding +/- delta to
     * AP2(lo)*AP2(hi)*base yields an exact LR4 complementary split with zero
     * crossover phase error relative to Mid and extra. */
    double xtcOuterDelta(double s) noexcept {
        const double sIn = lr4(mXtcBandLp, lr4(mXtcBandHp, s));
        const int back = (mXtcPos + kXtcRingCap - mXtcDelay) & kXtcRingMask;
        const double delta = mXtcK * mXtcRing[back];
        const double y = sIn + delta;
        mXtcRing[mXtcPos] = mXtcShadow.step(y);
        mXtcPos = (mXtcPos + 1) & kXtcRingMask;
        return delta;
    }

    /* Legacy in-loop XTC: S / (1 - k * H_shadow * HP2 * LP2 * z^-D). */
    double xtcLegacy(double s) noexcept {
        const int back = (mXtcPos + kXtcRingCap - mXtcDelay) & kXtcRingMask;
        const double y = s + mXtcK * mXtcRing[back];
        mXtcRing[mXtcPos] = mXtcLp.step(mXtcHp.step(mXtcShadow.step(y)));
        mXtcPos = (mXtcPos + 1) & kXtcRingMask;
        return y;
    }

    struct MbcBand {
        double fast = 0.0, ref = 0.0, gain = 0.0;
        double lin = 1.0, linStep = 0.0;
        bool started = false;
        int warm = 0, quiet = 0;
    };

    void clearMbcState() noexcept {
        mMbcLo.clear();
        mMbcRest.clear();
        mMbcMid.clear();
        mMbcHi.clear();
        mMbcLowAp.clear();
        mExtraMbcAp1.clear();
        mExtraMbcAp2.clear();
        mLowMbcAp1.clear();
        mLowMbcAp2.clear();
        for (auto &b : mMbcBand) {
            b = MbcBand();
            b.warm = mMbcWarmN;
        }
        mMbcTick = 0;
    }

    void configureMbc(const BassParams &p) noexcept {
        mMbcLo.butter(p.mbcXover1, false, kFs);
        mMbcRest.butter(p.mbcXover1, true, kFs);
        mMbcMid.butter(p.mbcXover2, false, kFs);
        mMbcHi.butter(p.mbcXover2, true, kFs);
        mMbcLowAp.lr4Allpass(p.mbcXover2, kFs);
        mExtraMbcAp1.lr4Allpass(p.mbcXover1, kFs);
        mExtraMbcAp2.lr4Allpass(p.mbcXover2, kFs);
        mLowMbcAp1.lr4Allpass(p.mbcXover1, kFs);
        mLowMbcAp2.lr4Allpass(p.mbcXover2, kFs);

        mMbcK = p.mbcRatio > 1.0 ? (1.0 - 1.0 / p.mbcRatio) : 0.0;
        for (int b = 0; b < 3; b++) {
            const double att = p.mbcAttMs[b] > 0.1 ? p.mbcAttMs[b] : 0.1;
            mMbcAtt[b] = std::exp(-1.0 / (att * 1e-3 * kFs));
        }
        const double rel = p.mbcRelMs > 0.1 ? p.mbcRelMs : 0.1;
        const double refS = p.mbcRefS > 1e-3 ? p.mbcRefS : 1e-3;
        mMbcRel = std::exp(-1.0 / (rel * 1e-3 * kFs));
        mMbcRefA = std::exp(-static_cast<double>(kMbcStride) / (refS * kFs));
        mMbcSm = std::exp(-static_cast<double>(kMbcStride) / (0.005 * kFs));
        if constexpr (kMbcStride == 1) {
            mMbcWarmN = p.mbcWarmMs > 0.0 ? static_cast<int>(p.mbcWarmMs * 1e-3 * kFs) : 0;
            mMbcQuietN = p.mbcQuietS > 0.0 ? static_cast<int>(p.mbcQuietS * kFs) : 0;
        } else {
            mMbcWarmN = p.mbcWarmMs > 0.0
                                ? static_cast<int>(std::lround(p.mbcWarmMs * 1e-3 * kFs / kMbcStride))
                                : 0;
            mMbcQuietN = p.mbcQuietS > 0.0
                                 ? static_cast<int>(std::lround(p.mbcQuietS * kFs / kMbcStride))
                                 : 0;
        }

        const bool wantMbc = p.mbcOn && !p.reference;
        if (!wantMbc) {
            clearMbcState();
            mMbcActive = false;
        } else if (!mMbcActive) {
            clearMbcState();
            mMbcActive = true;
        } else {
            if (!p.mbcExtraAlign) {
                mExtraMbcAp1.clear();
                mExtraMbcAp2.clear();
                mLowMbcAp1.clear();
                mLowMbcAp2.clear();
            }
            for (auto &b : mMbcBand) {
                if (b.warm > mMbcWarmN) b.warm = mMbcWarmN;
                if (b.quiet > mMbcQuietN + 1) b.quiet = mMbcQuietN + 1;
            }
        }
    }

    void mbc(V &x) noexcept {
        const V lo = mMbcLo.step(x);
        const V rest = mMbcRest.step(x);
        const V band[3] = {
            mMbcLowAp.step(lo),
            mMbcMid.step(rest),
            mMbcHi.step(rest),
        };
        const bool update = (kMbcStride == 1) || (mMbcTick == 0);
        V y = V::zero();
        for (int b = 0; b < 3; b++) {
            MbcBand &s = mMbcBand[b];
            const double pw = V::sumSqHalf(band[b]);
            follow(pw, s.fast, mMbcAtt[b], mMbcRel);
            if (update) {
                const double lf = 10.0 * std::log10(s.fast > 1e-12 ? s.fast : 1e-12);
                const bool first = !s.started;
                if (first) {
                    s.ref = lf;
                    s.warm = mMbcWarmN;
                    s.started = true;
                }
                if (lf < mP.mbcGateDb) {
                    if (s.quiet <= mMbcQuietN && ++s.quiet > mMbcQuietN) s.warm = mMbcWarmN;
                } else {
                    s.quiet = 0;
                }
                if (s.warm > 0) {
                    if (lf >= mP.mbcGateDb) {
                        s.ref = lf;
                        s.warm--;
                    } else if (s.ref < lf) {
                        /* Track upward while waiting below gate so a quiet cold start
                         * does not leave s.ref stuck at -120 dB. */
                        s.ref = lf;
                    } else {
                        s.ref = mMbcRefA * s.ref + (1.0 - mMbcRefA) * lf;
                    }
                } else {
                    s.ref = mMbcRefA * s.ref + (1.0 - mMbcRefA) * lf;
                }
                double g = -mMbcK * (lf - s.ref);
                if (g < -mP.mbcCutDb) g = -mP.mbcCutDb;
                if (g > mP.mbcBoostDb) g = mP.mbcBoostDb;
                if (g > 0.0 && s.ref < mP.mbcGateDb) g = 0.0;
                if (g < 0.0 && lf < mP.mbcGateDb) g = 0.0;
                s.gain = (1.0 - mMbcSm) * g + mMbcSm * s.gain;
                const double targetLin = std::pow(10.0, s.gain / 20.0);
                if constexpr (kMbcStride == 1) {
                    s.lin = targetLin;
                } else {
                    if (first) {
                        s.lin = targetLin;
                        s.linStep = 0.0;
                    } else {
                        s.linStep = (targetLin - s.lin) * (1.0 / static_cast<double>(kMbcStride));
                    }
                }
            }
            if constexpr (kMbcStride > 1) {
                s.lin += s.linStep;
            }
            y = (b == 0) ? V::mulScalar(band[b], s.lin) : V::fmaScalar(band[b], s.lin, y);
        }
        if constexpr (kMbcStride > 1) {
            if (++mMbcTick >= kMbcStride) mMbcTick = 0;
        }
        x = y;
    }

    static double follow(double v, double &s, double att, double rel) noexcept {
        const double g = v > s ? att : rel;
        s = g * s + (1.0 - g) * v;
        return s;
    }

    /* Analytic-signal power-law harmonic generator (orders 2..4).
     * Hilbert chains A (in-phase) and B (quadrature) run in lockstep via Vec2. */
    struct HarmGen {
        V apAB[bass_coeffs::kHilSections];
        double envFast = 0.0, envOnset = 0.0;

        void clear() noexcept {
            for (int s = 0; s < bass_coeffs::kHilSections; s++) apAB[s] = V::zero();
            envFast = envOnset = 0.0;
        }

        void flushDenormals() noexcept {
            for (int s = 0; s < bass_coeffs::kHilSections; s++) {
                apAB[s] = V::flushZero(apAB[s]);
            }
            envFast = flushScalar(envFast);
            envOnset = flushScalar(envOnset);
        }

        /* Computes sum_{k=2..4} w[k-2] * Re(z^k) / E^(k-1) with onset fade. */
        double step(double src, const double w[3],
                    double attFast, double attOnset, double rel) noexcept {
            V iq = V::splat(src);
            for (int s = 0; s < bass_coeffs::kHilSections; s++) {
                const V c = V::make(bass_coeffs::kHilA[s], bass_coeffs::kHilB[s]);
                const V y = V::fma(c, iq, apAB[s]);
                apAB[s] = V::fnma(c, y, iq);
                iq = y;
            }
            const double i = iq.lane0();
            const double q = iq.lane1();
            const double a = std::sqrt(i * i + q * q);
            double e = follow(a, envFast, attFast, rel);
            if (a > e) e = a;
            if (e < 1e-6) e = 1e-6;
            const double invE = 1.0 / e;
            const double ur = i * invE, ui = q * invE;
            const double r2 = i * ur - q * ui;
            const double i2 = i * ui + q * ur;
            const double r3 = r2 * ur - i2 * ui;
            const double i3 = r2 * ui + i2 * ur;
            const double r4 = r3 * ur - i3 * ui;
            double y = w[0] * r2 + w[1] * r3 + w[2] * r4;
            const double onset = follow(a, envOnset, attOnset, rel) * invE;
            if (onset < 1.0) y *= onset;
            return y;
        }
    };

    double harmonics(double lo) noexcept {
        const double src = mSrcHp.step(lo);
        double y = mHarmGen.step(src, mP.weights, mEnvAttFast, mEnvAttOnset, mEnvRel);
        y = mHarmHp[1].step(mHarmHp[0].step(y));
        return mHarmLp.step(y);
    }

    BassParams mP;
    bool mConfigured = false;
    bool mMbcActive = false;

    Lr4Biquad2T<Mode> mLo, mHi, mLowHp, mLowLp;
    Allpass2T<Mode> mHiAp;
    Biquad2T<Mode> mShelf, mFull;

    Biquad mSrcHp, mHarmHp[2], mHarmLp;
    HarmGen mHarmGen;
    double mEnvAttFast = 0.0, mEnvRel = 0.0, mEnvAttOnset = 0.0;
    double mVbGain = 0.0, mMakeup = 1.0, mCeil = 1.0, mLowCeil = 0.0, mStepB = 0.0, mStepF = 1.0;
    double mExtraMargin = 1.0;
    double mLowBoost = 1.0, mLowSub = 0.0, mBaseTrim = 1.0;
    double mLcA = 0.0, mLcGate = 0.0, mLcEst = 1.0, mLcSum = 0.0, mLcDb = 0.0;
    double mLowLc = 1.0, mShelfLc = 1.0;
    int mLcCount = 0;
    int mLcWarm = 0, mLcWarmN = 0, mLcQuiet = 0;
    double mLcWarmSum = 0.0;

    MinWindow mMinB, mMinF;
    long long mFrame = 0;
    double mRB[kWin] = {}, mRF[kWin] = {};
    double mSumB = kWin, mSumF = kWin;
    V mBase[kWin], mExtra[kWin];
    double mRBPrev = 1.0, mRFPrev = 1.0;
    int mPos = 0;
    double mMinGB = 1.0, mMinGF = 1.0;

    Lr4Biquad2T<Mode> mMbcLo, mMbcRest, mMbcMid, mMbcHi;
    Allpass2T<Mode> mMbcLowAp;
    Allpass2T<Mode> mExtraMbcAp1, mExtraMbcAp2;
    Allpass2T<Mode> mLowMbcAp1, mLowMbcAp2;
    MbcBand mMbcBand[3];
    double mMbcK = 0.0, mMbcAtt[3] = {}, mMbcRel = 0.0, mMbcRefA = 0.0, mMbcSm = 0.0;
    int mMbcWarmN = 0, mMbcQuietN = 0;
    int mMbcTick = 0;

    double mXtcK = 0.0;
    First mXtcShadow;
    Biquad mXtcHp, mXtcLp;
    Biquad mXtcBandHp[2], mXtcBandLp[2];
    Allpass2T<Mode> mXtcBaseApLo, mXtcBaseApHi;
    Allpass2T<Mode> mXtcExtraApLo, mXtcExtraApHi;
    Allpass2T<Mode> mXtcLowApLo, mXtcLowApHi;
    double mXtcRing[kXtcRingCap] = {};
    int mXtcPos = 0, mXtcDelay = 1;
    int mFlushTick = 0;
};

class BassChain : public BassChainT<kDefaultSimdMode, 16> {};

}  // namespace gaokun

#endif  // GAOKUN_BASS_CHAIN_H
