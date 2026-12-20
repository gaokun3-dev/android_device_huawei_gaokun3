/*
 * speakerfx_rt.h -- real-time audio processing engine for libgaokunspeakerfx.so.
 *
 * REAL-TIME GUARANTEES
 * --------------------
 * Every function in this header that runs on the audio thread (RtProcessor::process,
 * AtomicSnapshot::tryLoad, tapEchoReference) performs:
 *   - ZERO syscalls (no open/close/ioctl/poll/read/write/futex/clock_gettime)
 *   - ZERO locks (no mutexes, no spinlocks)
 *   - ZERO dynamic heap allocations
 *   - ZERO logd writes
 *
 * FEATURES
 * --------
 *   1. Click-free 8 ms (384-frame) raised-cosine crossfades with 3 ms look-ahead
 *      pre-roll for all transitions: off<->bass, bass<->histen, ref 0<->1,
 *      makeup/boost/knob updates, and mid-fade reversals.
 *   2. Safe mid-stream WSA mixer borrow/return valley coordination: smoothly
 *      fades out to zero, holds >= 100 ms (4800 frames) of digital silence so
 *      the ALSA + ADSP pipeline drains completely before the control thread
 *      moves WSA_RXn Digital Volume, then pre-rolls and fades smoothly back in.
 *   3. All-zero silence short-circuit skip: after continuous all-zero input and
 *      complete filter/delay-line tail decay (< -180 dBFS for 50 ms), resets
 *      the chain and skips DSP while continuing to write zeros to EchoReference,
 *      waking on the very first non-zero sample with zero truncation.
 *   4. Clean BassChainAdapter isolation over the underlying BassChain engine.
 */
#ifndef GAOKUN_SPEAKERFX_RT_H
#define GAOKUN_SPEAKERFX_RT_H

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "bass_chain.h"
#include "echo_reference.h"

namespace gaokun::spkfx {

constexpr int kFormatS16 = 0; /* tinyalsa PCM_FORMAT_S16_LE */
constexpr int kFormatS32 = 1; /* tinyalsa PCM_FORMAT_S32_LE */

constexpr int kSampleRate = 48000;
constexpr int kFadeFrames = 384;              /* 8.0 ms raised-cosine crossfade (within 5-10 ms) */
constexpr uint64_t kPipeDrainFrames = 4800;   /* 100.0 ms silence to drain ALSA + ADSP pipeline */
constexpr uint64_t kSilentSkipFadeFrames = 48; /* >= 1 ms already zero -> skip valley fade-out */
constexpr uint64_t kTailQuietConfirmFrames = 2400; /* 50.0 ms continuous tail < -180 dBFS */
constexpr double kSilenceTailThreshold = 1e-9;     /* -180 dBFS */
constexpr int64_t kPauseGapNs = 100LL * 1000 * 1000; /* >= 100 ms gap between calls = paused */
constexpr unsigned kStatFrames = 96000;            /* ~2.0 s meter reporting interval */

/* ---- Compile-time raised-cosine (Hann) ramp table ------------------------ */

namespace detail {

constexpr double kPi = 3.14159265358979323846;

/* High-accuracy constexpr cos(x) for x in [0, pi/2] via Taylor series (err < 1e-16). */
constexpr double cosQuarter(double x) noexcept {
    const double x2 = x * x;
    double term = 1.0;
    double sum = 1.0;
    for (int k = 1; k <= 10; k++) {
        term = -term * x2 / static_cast<double>((2 * k - 1) * (2 * k));
        sum += term;
    }
    return sum;
}

constexpr double cosPiFrac(int k, int n) noexcept {
    if (k <= 0) return 1.0;
    if (k >= n) return -1.0;
    const double x = kPi * static_cast<double>(k) / static_cast<double>(n);
    if (2 * k <= n) return cosQuarter(x);
    return -cosQuarter(kPi - x);
}

struct HannTable {
    double w[kFadeFrames + 1] = {};
    constexpr HannTable() noexcept {
        for (int k = 0; k <= kFadeFrames; k++) {
            w[k] = 0.5 * (1.0 - cosPiFrac(k, kFadeFrames));
        }
        w[0] = 0.0;
        w[kFadeFrames] = 1.0;
    }
};

constexpr HannTable kHannUp{};

}  // namespace detail

inline double hannUp(int pos) noexcept {
    if (pos <= 0) return 0.0;
    if (pos >= kFadeFrames) return 1.0;
    return detail::kHannUp.w[pos];
}

/* ---- Lock-free wait-free atomic snapshot (single writer, N readers) ------ */

/* Uses atomic uint64_t words + odd/even sequence number with seq_cst fences so
 * concurrent access is well-defined in C++17, TSan-clean, and strictly wait-free
 * for readers (bounded retries; never blocks or spins indefinitely on RT thread). */
template <typename T>
class AtomicSnapshot {
    static_assert(std::is_trivially_copyable<T>::value, "T must be trivially copyable");
    static_assert(std::atomic<uint64_t>::is_always_lock_free,
                  "64-bit atomics must be lock-free");
    static constexpr size_t kWords = (sizeof(T) + sizeof(uint64_t) - 1) / sizeof(uint64_t);

  public:
    void publish(const T &val) noexcept {
        uint64_t tmp[kWords] = {};
        std::memcpy(tmp, &val, sizeof(T));
        const uint64_t s = mSeq.load(std::memory_order_relaxed);
        mSeq.store(s + 1, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (size_t i = 0; i < kWords; i++) {
            mWords[i].store(tmp[i], std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        mSeq.store(s + 2, std::memory_order_seq_cst);
    }

    uint64_t seq() const noexcept { return mSeq.load(std::memory_order_seq_cst); }

    bool tryLoad(uint64_t &cachedSeq, T &out) const noexcept {
        for (int attempt = 0; attempt < 2; attempt++) {
            const uint64_t s1 = mSeq.load(std::memory_order_seq_cst);
            if ((s1 & 1u) != 0) return false;
            if (s1 == cachedSeq) return false;
            uint64_t tmp[kWords];
            for (size_t i = 0; i < kWords; i++) {
                tmp[i] = mWords[i].load(std::memory_order_relaxed);
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const uint64_t s2 = mSeq.load(std::memory_order_seq_cst);
            if (s1 == s2) {
                std::memcpy(&out, tmp, sizeof(T));
                cachedSeq = s1;
                return true;
            }
        }
        return false;
    }

  private:
    std::atomic<uint64_t> mSeq{0};
    std::atomic<uint64_t> mWords[kWords]{};
};

/* ---- Control -> Audio shared snapshot & Audio -> Control telemetry ------- */

enum class MixerPhase : uint32_t {
    STEADY = 0,
    DRAIN_FOR_RAISE = 1,
    COMMITTING_RAISE = 2,
    COMMITTING_RETURN = 3,
};

struct ControlSnapshot {
    uint64_t epoch = 0;
    uint64_t paramsGen = 0;
    MixerPhase mixerPhase = MixerPhase::STEADY;
    uint32_t wanted = 0;      /* 1 = BassChain active target, 0 = passthrough */
    double hwBoostDb = 0.0;   /* measured mixer boost above digBase */
    double compBoostDb = 0.0; /* compensation boost applied by DSP / passthrough */
    double passGain = 1.0;    /* exact 1.0 when compBoostDb <= 0, else 10^(-compBoostDb/20) */
    gaokun::BassParams params{};
};

struct MeterReport {
    double peakIn = 0.0;
    double peakOut = 0.0;
    double lcDb = 0.0;
    double minBassGain = 1.0;
    double minFullGain = 1.0;
    double boostDb = 0.0;
    double avgUs = 0.0;
    double maxUs = 0.0;
    double rtPercent = 0.0;
    uint32_t reference = 0;
    uint32_t silenceSkipped = 0;
};

/* Adapter isolating BassChain behind a minimal interface for RtProcessor. */
class BassChainAdapter {
  public:
    static constexpr int kLook = gaokun::BassChain::kLook;

    void configure(const gaokun::BassParams &p) { mChain.configure(p); }
    void reset() { mChain.reset(); }
    inline void step(double inL, double inR, double &outL, double &outR) {
        mChain.step(inL, inR, outL, outR);
    }
    double loudnessCompDb() const { return mChain.loudnessCompDb(); }
    double minBassGain() const { return mChain.minBassGain(); }
    double minFullGain() const { return mChain.minFullGain(); }
    void resetStats() { mChain.resetStats(); }

  private:
    gaokun::BassChain mChain;
};

/* Per-stream atomic coordination fields shared between one audio thread (writer)
 * and the non-RT control thread (reader). */
struct StreamCoord {
    std::atomic<bool> inProcess{false};
    std::atomic<uint64_t> seenEpoch{0};
    std::atomic<uint64_t> drainReadyEpoch{0};
    std::atomic<uint64_t> silentOutFrames{kPipeDrainFrames};
    std::atomic<bool> everProducedAudio{false};
    std::atomic<int64_t> lastNonSilentNs{0};
    std::atomic<int64_t> lastExitNs{0};
    std::atomic<bool> silenceSkipped{false};
    std::atomic<int> rtState{0};
    AtomicSnapshot<MeterReport> meter;
};

/* ---- Lock-free EchoReference writer -------------------------------------- */

inline double readPcmSample(int format, double scale, const void *buf, size_t i) noexcept {
    return format == kFormatS16 ? static_cast<const int16_t *>(buf)[i] / scale
                                : static_cast<const int32_t *>(buf)[i] / scale;
}

/* Wait-free try-acquire avoids a TSan data race on EchoReference::mono[] if
 * multiple concurrent streams invoke process() in parallel tests; single-stream
 * real hardware playback always acquires immediately on the first try. */
inline void tapEchoReference(gaokun::echoref::EchoReference &r, std::atomic<bool> &busyFlag,
                             int format, double scale, const void *buf, size_t frames,
                             bool allZeroOutput, int64_t nowNs) noexcept {
    if (busyFlag.exchange(true, std::memory_order_acquire)) return;
    uint64_t n = r.written.load(std::memory_order_relaxed);
    constexpr uint32_t kMask = gaokun::echoref::EchoReference::kFrames - 1u;
    static_assert((gaokun::echoref::EchoReference::kFrames & kMask) == 0u,
                  "EchoReference::kFrames must be power of two");
    if (allZeroOutput) {
        for (size_t i = 0; i < frames; i++, n++) {
            r.mono[n & kMask] = 0.0f;
        }
    } else {
        for (size_t i = 0; i < frames; i++, n++) {
            r.mono[n & kMask] = static_cast<float>(
                    0.5 * (readPcmSample(format, scale, buf, 2 * i) +
                           readPcmSample(format, scale, buf, 2 * i + 1)));
        }
    }
    r.lastWriteNs.store(nowNs, std::memory_order_relaxed);
    r.written.store(n, std::memory_order_release);
    busyFlag.store(false, std::memory_order_release);
}

/* ---- Pure Real-Time Per-Stream Audio Processor --------------------------- */

class RtProcessor {
  public:
    enum class State {
        PASSTHROUGH,
        PREROLL_ON,
        FADE_IN_FROM_PASS,
        ACTIVE,
        PREROLL_CROSSFADE,
        CROSSFADE_CHAINS,
        FADE_OUT_TO_PASS,
        VALLEY_FADE_OUT,
        VALLEY_HOLD,
        VALLEY_PREROLL_ON,
        VALLEY_FADE_IN,
        VALLEY_FADE_IN_PASS,
    };

    void init(int pcmFormat, const ControlSnapshot &initialSnap, uint64_t initialSeq) noexcept {
        mFormat = pcmFormat;
        mScale = (pcmFormat == kFormatS16) ? 32768.0 : 2147483648.0;
        mSnap = initialSnap;
        mSnapSeq = initialSeq;
        mAppliedParamsGen = initialSnap.paramsGen;
        mPassGain = initialSnap.passGain;
        mPassGainStart = initialSnap.passGain;
        mPassGainTarget = initialSnap.passGain;
        mPassRampPos = kFadeFrames;
        mCurChain = 0;
        mPrerollLeft = 0;
        mFadePos = 0;
        mConsecZeroInFrames = 0;
        mTailQuietFrames = 0;
        mSilenceSkipped = false;
        mSilentOutFrames = kPipeDrainFrames;
        mEverProducedAudio = false;
        mLastBlockEndNs = 0;
        resetMeterLocal();

        if (initialSnap.mixerPhase == MixerPhase::DRAIN_FOR_RAISE ||
            initialSnap.mixerPhase == MixerPhase::COMMITTING_RAISE) {
            setState(State::VALLEY_HOLD);
        } else if (initialSnap.wanted != 0) {
            mChains[0].configure(initialSnap.params);
            mChains[0].reset();
            setState(State::ACTIVE);
        } else {
            mChains[0].configure(initialSnap.params);
            mChains[0].reset();
            setState(State::PASSTHROUGH);
        }
    }

    /* Processes one stereo PCM block in place.
     * `Clock` must provide:
     *   uint64_t readTicks() const noexcept
     *   double ticksToUs(uint64_t deltaTicks) const noexcept
     *   int64_t ticksToMonoNs(uint64_t ticks) const noexcept
     * Returns true if the entire output buffer is strictly integer-zero. */
    template <typename Clock>
    bool processBlock(void *buf, size_t frames, const AtomicSnapshot<ControlSnapshot> &ctrlSnap,
                      StreamCoord &coord, const Clock &clock, int64_t &outEndNowNs) noexcept {
        /* Dekker entry: publish inProcess=true BEFORE reading control snapshot. */
        coord.inProcess.store(true, std::memory_order_seq_cst);

        const uint64_t startTicks = clock.readTicks();
        const int64_t startNowNs = clock.ticksToMonoNs(startTicks);

        /* If the stream was paused (>= 100 ms real-time gap since last block),
         * the hardware pipeline has already drained: treat output as silent so
         * any new passGain attenuation (e.g. mixer raised during pause) snaps
         * immediately on frame 0 without leaking a +6 dB transient. */
        if (mLastBlockEndNs > 0 && (startNowNs - mLastBlockEndNs) >= kPauseGapNs) {
            if (mSilentOutFrames < kPipeDrainFrames) mSilentOutFrames = kPipeDrainFrames;
        }

        const bool snapUpdated = ctrlSnap.tryLoad(mSnapSeq, mSnap);
        coord.seenEpoch.store(mSnap.epoch, std::memory_order_release);

        if (snapUpdated) {
            applyControlUpdate();
        }

        const bool inAllZero = isBufferAllZero(buf, frames);
        bool outAllZero = false;

        /* Fast path 1: Steady-state bit-exact passthrough (boost == 0, not ramping). */
        if (mState == State::PASSTHROUGH && mPassGain == 1.0 && mPassRampPos >= kFadeFrames) {
            if (inAllZero) {
                mSilentOutFrames += frames;
                outAllZero = true;
            } else {
                updateSilentCountFromBuffer(buf, frames);
                outAllZero = false;
            }
            const uint64_t endTicks = clock.readTicks();
            outEndNowNs = clock.ticksToMonoNs(endTicks);
            finishBlock(coord, outAllZero, outEndNowNs);
            return outAllZero;
        }

        /* Fast path 2: Steady-state attenuated passthrough on all-zero block. */
        if (mState == State::PASSTHROUGH && inAllZero) {
            advancePassRamp(frames);
            mSilentOutFrames += frames;
            outAllZero = true;
            const uint64_t endTicks = clock.readTicks();
            outEndNowNs = clock.ticksToMonoNs(endTicks);
            finishBlock(coord, outAllZero, outEndNowNs);
            return outAllZero;
        }

        /* Fast path 3: Valley hold (output strictly zero while draining / raising mixer). */
        if (mState == State::VALLEY_HOLD) {
            zeroBuffer(buf, frames);
            mSilentOutFrames += frames;
            if (mSilentOutFrames >= kPipeDrainFrames) {
                coord.drainReadyEpoch.store(mSnap.epoch, std::memory_order_release);
            }
            outAllZero = true;
            const uint64_t endTicks = clock.readTicks();
            outEndNowNs = clock.ticksToMonoNs(endTicks);
            finishBlock(coord, outAllZero, outEndNowNs);
            return outAllZero;
        }

        /* Fast path 4: Steady ACTIVE (with silence short-circuit skip & tight loop). */
        if (mState == State::ACTIVE) {
            if (mSilenceSkipped) {
                if (inAllZero) {
                    mConsecZeroInFrames += frames;
                    mSilentOutFrames += frames;
                    outAllZero = true;
                    const uint64_t endTicks = clock.readTicks();
                    outEndNowNs = clock.ticksToMonoNs(endTicks);
                    recordMeter(coord, frames, 0.0, 0.0, clock.ticksToUs(endTicks - startTicks));
                    finishBlock(coord, outAllZero, outEndNowNs);
                    return outAllZero;
                }
                /* Non-zero audio arrived: wake immediately on frame 0 with zero truncation. */
                mSilenceSkipped = false;
                mConsecZeroInFrames = 0;
                mTailQuietFrames = 0;
            }

            if (inAllZero) {
                mConsecZeroInFrames += frames;
            } else {
                mConsecZeroInFrames = 0;
                mTailQuietFrames = 0;
            }

            advancePassRamp(frames);
            BassChainAdapter &chain = mChains[mCurChain];
            double blockPeakIn = 0.0;
            double blockPeakOut = 0.0;
            bool sawNonZeroOut = false;

            for (size_t i = 0; i < frames; i++) {
                const double inL = readSample(buf, 2 * i);
                const double inR = readSample(buf, 2 * i + 1);
                const double absIn = std::fmax(std::fabs(inL), std::fabs(inR));
                if (absIn > blockPeakIn) blockPeakIn = absIn;

                double outL = 0.0;
                double outR = 0.0;
                chain.step(inL, inR, outL, outR);

                const bool frameZero = writeFrame(buf, i, outL, outR);
                const double absOut = std::fmax(std::fabs(outL), std::fabs(outR));
                if (absOut > blockPeakOut) blockPeakOut = absOut;

                if (frameZero) {
                    mSilentOutFrames++;
                    if (inAllZero && absOut < kSilenceTailThreshold) {
                        mTailQuietFrames++;
                    } else {
                        mTailQuietFrames = 0;
                    }
                } else {
                    mSilentOutFrames = 0;
                    mTailQuietFrames = 0;
                    mEverProducedAudio = true;
                    sawNonZeroOut = true;
                }
            }

            captureChainStats(chain);
            if (inAllZero &&
                mConsecZeroInFrames >= (static_cast<uint64_t>(BassChainAdapter::kLook) +
                                        kTailQuietConfirmFrames) &&
                mTailQuietFrames >= kTailQuietConfirmFrames) {
                chain.reset();
                mSilenceSkipped = true;
            }

            outAllZero = !sawNonZeroOut;
            const uint64_t endTicks = clock.readTicks();
            outEndNowNs = clock.ticksToMonoNs(endTicks);
            recordMeter(coord, frames, blockPeakIn, blockPeakOut,
                        clock.ticksToUs(endTicks - startTicks));
            finishBlock(coord, outAllZero, outEndNowNs);
            return outAllZero;
        }

        /* General sample-accurate processing loop covering attenuated/ramping
         * PASSTHROUGH and all smooth crossfade / pre-roll / valley transitions. */
        mConsecZeroInFrames = 0;
        mTailQuietFrames = 0;
        mSilenceSkipped = false;

        double blockPeakIn = 0.0;
        double blockPeakOut = 0.0;
        bool sawNonZeroOut = false;

        for (size_t i = 0; i < frames; i++) {
            const double inL = readSample(buf, 2 * i);
            const double inR = readSample(buf, 2 * i + 1);
            const double absIn = std::fmax(std::fabs(inL), std::fabs(inR));
            if (absIn > blockPeakIn) blockPeakIn = absIn;

            double outL = 0.0;
            double outR = 0.0;
            stepFrame(inL, inR, outL, outR, coord);

            const bool frameZero = writeFrame(buf, i, outL, outR);
            const double absOut = std::fmax(std::fabs(outL), std::fabs(outR));
            if (absOut > blockPeakOut) blockPeakOut = absOut;

            if (frameZero) {
                mSilentOutFrames++;
            } else {
                mSilentOutFrames = 0;
                mEverProducedAudio = true;
                sawNonZeroOut = true;
            }

            if (mState == State::VALLEY_HOLD && mSilentOutFrames >= kPipeDrainFrames) {
                coord.drainReadyEpoch.store(mSnap.epoch, std::memory_order_release);
            }
        }

        outAllZero = !sawNonZeroOut;
        const uint64_t endTicks = clock.readTicks();
        outEndNowNs = clock.ticksToMonoNs(endTicks);
        if (isChainMeteringState()) {
            captureChainStats(mChains[mCurChain]);
            recordMeter(coord, frames, blockPeakIn, blockPeakOut,
                        clock.ticksToUs(endTicks - startTicks));
        }
        finishBlock(coord, outAllZero, outEndNowNs);
        return outAllZero;
    }

    int format() const noexcept { return mFormat; }
    double scale() const noexcept { return mScale; }
    State state() const noexcept { return mState; }
    bool silenceSkipped() const noexcept { return mSilenceSkipped; }
    uint32_t reportedLatencyFrames() const noexcept {
        return mReportedLatencyFrames.load(std::memory_order_acquire);
    }

  private:
    static constexpr uint32_t latencyForState(State s) noexcept {
        return (s == State::PASSTHROUGH || s == State::PREROLL_ON)
                       ? 0u
                       : static_cast<uint32_t>(BassChainAdapter::kLook);
    }

    inline void setState(State next) noexcept {
        mState = next;
        mReportedLatencyFrames.store(latencyForState(next), std::memory_order_release);
    }
    enum class ValleySrc {
        PASS,
        CHAIN,
        BLEND_PASS_CHAIN,
        BLEND_TWO_CHAINS,
    };

    bool isChainMeteringState() const noexcept {
        return mState == State::ACTIVE || mState == State::PREROLL_CROSSFADE ||
               mState == State::CROSSFADE_CHAINS || mState == State::FADE_IN_FROM_PASS ||
               mState == State::FADE_OUT_TO_PASS || mState == State::VALLEY_FADE_IN;
    }

    void startPassRamp(double newTarget) noexcept {
        if (newTarget == mPassGainTarget) return;
        mPassGainStart = mPassGain;
        mPassGainTarget = newTarget;
        /* If already in silence/valley, snap immediately to avoid ramping silence. */
        if (mState == State::VALLEY_HOLD || mSilentOutFrames >= kSilentSkipFadeFrames) {
            mPassGain = newTarget;
            mPassRampPos = kFadeFrames;
        } else {
            mPassRampPos = 0;
        }
    }

    inline double stepPassGain() noexcept {
        if (mPassRampPos < kFadeFrames) {
            const double w = hannUp(mPassRampPos);
            mPassGain = mPassGainStart + (mPassGainTarget - mPassGainStart) * w;
            mPassRampPos++;
            if (mPassRampPos >= kFadeFrames) mPassGain = mPassGainTarget;
        }
        return mPassGain;
    }

    void advancePassRamp(size_t frames) noexcept {
        if (mPassRampPos < kFadeFrames) {
            if (frames >= static_cast<size_t>(kFadeFrames - mPassRampPos)) {
                mPassRampPos = kFadeFrames;
                mPassGain = mPassGainTarget;
            } else {
                mPassRampPos += static_cast<int>(frames);
                mPassGain = mPassGainStart +
                            (mPassGainTarget - mPassGainStart) * hannUp(mPassRampPos);
            }
        }
    }

    void enterValleyFadeOrHold() noexcept {
        if (mState == State::VALLEY_HOLD || mState == State::VALLEY_FADE_OUT) return;
        mSilenceSkipped = false;
        mConsecZeroInFrames = 0;
        mTailQuietFrames = 0;

        /* Already silent (or never played): enter VALLEY_HOLD directly with zero click. */
        if (!mEverProducedAudio || mSilentOutFrames >= kSilentSkipFadeFrames) {
            setState(State::VALLEY_HOLD);
            return;
        }

        /* Reverse smoothly if we were already fading back up out of a valley. */
        if (mState == State::VALLEY_FADE_IN) {
            mValleySrc = ValleySrc::CHAIN;
            mFadePos = kFadeFrames - mFadePos;
            setState(State::VALLEY_FADE_OUT);
            return;
        }
        if (mState == State::VALLEY_FADE_IN_PASS) {
            mValleySrc = ValleySrc::PASS;
            mFadePos = kFadeFrames - mFadePos;
            setState(State::VALLEY_FADE_OUT);
            return;
        }
        if (mState == State::VALLEY_PREROLL_ON) {
            /* Output was still 0.0 during valley pre-roll. */
            setState(State::VALLEY_HOLD);
            return;
        }

        if (mState == State::PASSTHROUGH || mState == State::PREROLL_ON) {
            mValleySrc = ValleySrc::PASS;
        } else if (mState == State::ACTIVE || mState == State::PREROLL_CROSSFADE) {
            mValleySrc = ValleySrc::CHAIN;
        } else if (mState == State::FADE_IN_FROM_PASS) {
            mValleySrc = ValleySrc::BLEND_PASS_CHAIN;
            mValleyBlendW = hannUp(mFadePos);
        } else if (mState == State::FADE_OUT_TO_PASS) {
            mValleySrc = ValleySrc::BLEND_PASS_CHAIN;
            mValleyBlendW = 1.0 - hannUp(mFadePos);
        } else {
            /* CROSSFADE_CHAINS */
            mValleySrc = ValleySrc::BLEND_TWO_CHAINS;
            mValleyBlendW = hannUp(mFadePos);
        }
        mFadePos = 0;
        setState(State::VALLEY_FADE_OUT);
    }

    /* React to the latest ControlSnapshot at block start (and after transitions finish). */
    void applyControlUpdate() noexcept {
        startPassRamp(mSnap.passGain);

        /* Priority 1: Mixer drain/commit request for safe 78 -> 84 borrow. */
        if (mSnap.mixerPhase == MixerPhase::DRAIN_FOR_RAISE ||
            mSnap.mixerPhase == MixerPhase::COMMITTING_RAISE) {
            enterValleyFadeOrHold();
            return;
        }

        const bool wantActive = (mSnap.wanted != 0);

        /* Exiting valley once mixer phase returned to STEADY / COMMITTING_RETURN. */
        if (mState == State::VALLEY_HOLD || mState == State::VALLEY_FADE_OUT) {
            if (mState == State::VALLEY_FADE_OUT) {
                /* Valley was cancelled while fading out: reverse back up smoothly. */
                if (!wantActive && mValleySrc == ValleySrc::PASS) {
                    mFadePos = kFadeFrames - mFadePos;
                    setState(State::VALLEY_FADE_IN_PASS);
                    return;
                }
                if (wantActive && mValleySrc == ValleySrc::CHAIN &&
                    mSnap.paramsGen == mAppliedParamsGen) {
                    mFadePos = kFadeFrames - mFadePos;
                    setState(State::VALLEY_FADE_IN);
                    return;
                }
                /* Otherwise finish fading smoothly to 0 in VALLEY_FADE_OUT; stepFrame
                 * will immediately exit VALLEY_HOLD on the sample it reaches 0. */
                return;
            }
            /* Currently at 0.0 in VALLEY_HOLD -> transition cleanly out of silence. */
            if (wantActive) {
                mChains[mCurChain].configure(mSnap.params);
                mChains[mCurChain].reset();
                mAppliedParamsGen = mSnap.paramsGen;
                mPrerollLeft = BassChainAdapter::kLook;
                setState(State::VALLEY_PREROLL_ON);
            } else {
                mPassGain = mSnap.passGain;
                mPassGainTarget = mSnap.passGain;
                mPassRampPos = kFadeFrames;
                mFadePos = 0;
                setState(State::VALLEY_FADE_IN_PASS);
            }
            return;
        }

        switch (mState) {
            case State::PASSTHROUGH:
                if (wantActive) {
                    mChains[mCurChain].configure(mSnap.params);
                    mChains[mCurChain].reset();
                    mAppliedParamsGen = mSnap.paramsGen;
                    mPrerollLeft = BassChainAdapter::kLook;
                    setState(State::PREROLL_ON);
                }
                break;

            case State::PREROLL_ON:
                if (!wantActive) {
                    /* Output has remained 100% passthrough: aborting has zero jump. */
                    setState(State::PASSTHROUGH);
                } else if (mSnap.paramsGen != mAppliedParamsGen) {
                    mChains[mCurChain].configure(mSnap.params);
                    mChains[mCurChain].reset();
                    mAppliedParamsGen = mSnap.paramsGen;
                    mPrerollLeft = BassChainAdapter::kLook;
                }
                break;

            case State::FADE_IN_FROM_PASS:
                if (!wantActive) {
                    /* Exact symmetric mid-fade reversal: 1 - hannUp(N - k) == hannUp(k). */
                    mFadePos = kFadeFrames - mFadePos;
                    setState(State::FADE_OUT_TO_PASS);
                }
                break;

            case State::ACTIVE:
                if (!wantActive) {
                    if (mSilenceSkipped) {
                        mChains[mCurChain].reset();
                        mSilenceSkipped = false;
                        setState(State::PASSTHROUGH);
                    } else {
                        mFadePos = 0;
                        setState(State::FADE_OUT_TO_PASS);
                    }
                } else if (mSnap.paramsGen != mAppliedParamsGen) {
                    if (mSilenceSkipped) {
                        mChains[mCurChain].configure(mSnap.params);
                        mChains[mCurChain].reset();
                        mAppliedParamsGen = mSnap.paramsGen;
                    } else {
                        const int alt = mCurChain ^ 1;
                        mChains[alt].configure(mSnap.params);
                        mChains[alt].reset();
                        mAppliedParamsGen = mSnap.paramsGen;
                        mPrerollLeft = BassChainAdapter::kLook;
                        setState(State::PREROLL_CROSSFADE);
                    }
                }
                break;

            case State::PREROLL_CROSSFADE:
                if (!wantActive) {
                    /* Current chain has been outputting uninterrupted: fade straight out. */
                    mFadePos = 0;
                    setState(State::FADE_OUT_TO_PASS);
                } else if (mSnap.paramsGen != mAppliedParamsGen) {
                    const int alt = mCurChain ^ 1;
                    mChains[alt].configure(mSnap.params);
                    mChains[alt].reset();
                    mAppliedParamsGen = mSnap.paramsGen;
                    mPrerollLeft = BassChainAdapter::kLook;
                }
                break;

            case State::CROSSFADE_CHAINS:
                /* Let the remaining <= 8 ms crossfade complete cleanly; applyControlUpdate()
                 * runs immediately upon completion in stepFrame() to pick up newer snapshots. */
                break;

            case State::FADE_OUT_TO_PASS:
                if (wantActive && mSnap.paramsGen == mAppliedParamsGen) {
                    mFadePos = kFadeFrames - mFadePos;
                    setState(State::FADE_IN_FROM_PASS);
                }
                break;

            case State::VALLEY_PREROLL_ON:
                if (!wantActive) {
                    /* Still at 0.0 -> smoothly fade in passthrough. */
                    mFadePos = 0;
                    setState(State::VALLEY_FADE_IN_PASS);
                } else if (mSnap.paramsGen != mAppliedParamsGen) {
                    mChains[mCurChain].configure(mSnap.params);
                    mChains[mCurChain].reset();
                    mAppliedParamsGen = mSnap.paramsGen;
                    mPrerollLeft = BassChainAdapter::kLook;
                }
                break;

            case State::VALLEY_FADE_IN:
                /* Finish the short <= 8 ms fade-in, then applyControlUpdate() handles changes. */
                break;

            case State::VALLEY_FADE_IN_PASS:
                break;

            case State::VALLEY_FADE_OUT:
            case State::VALLEY_HOLD:
                break;
        }
    }

    inline void stepFrame(double inL, double inR, double &outL, double &outR,
                          StreamCoord &coord) noexcept {
        const double pg = stepPassGain();
        const double passL = inL * pg;
        const double passR = inR * pg;

        switch (mState) {
            case State::PASSTHROUGH:
                outL = passL;
                outR = passR;
                return;

            case State::PREROLL_ON: {
                double dummyL = 0.0, dummyR = 0.0;
                mChains[mCurChain].step(inL, inR, dummyL, dummyR);
                outL = passL;
                outR = passR;
                if (--mPrerollLeft <= 0) {
                    mFadePos = 0;
                    setState(State::FADE_IN_FROM_PASS);
                }
                return;
            }

            case State::FADE_IN_FROM_PASS: {
                double cl = 0.0, cr = 0.0;
                mChains[mCurChain].step(inL, inR, cl, cr);
                const double w = hannUp(mFadePos);
                outL = (1.0 - w) * passL + w * cl;
                outR = (1.0 - w) * passR + w * cr;
                if (++mFadePos >= kFadeFrames) {
                    setState(State::ACTIVE);
                    applyControlUpdate();
                }
                return;
            }

            case State::ACTIVE:
                mChains[mCurChain].step(inL, inR, outL, outR);
                return;

            case State::PREROLL_CROSSFADE: {
                const int alt = mCurChain ^ 1;
                double dummyL = 0.0, dummyR = 0.0;
                mChains[mCurChain].step(inL, inR, outL, outR);
                mChains[alt].step(inL, inR, dummyL, dummyR);
                if (--mPrerollLeft <= 0) {
                    mFadePos = 0;
                    setState(State::CROSSFADE_CHAINS);
                }
                return;
            }

            case State::CROSSFADE_CHAINS: {
                const int alt = mCurChain ^ 1;
                double l0 = 0.0, r0 = 0.0, l1 = 0.0, r1 = 0.0;
                mChains[mCurChain].step(inL, inR, l0, r0);
                mChains[alt].step(inL, inR, l1, r1);
                const double w = hannUp(mFadePos);
                outL = (1.0 - w) * l0 + w * l1;
                outR = (1.0 - w) * r0 + w * r1;
                if (++mFadePos >= kFadeFrames) {
                    captureChainStats(mChains[mCurChain]);
                    captureChainStats(mChains[alt]);
                    mChains[mCurChain].reset();
                    mCurChain = alt;
                    setState(State::ACTIVE);
                    applyControlUpdate();
                }
                return;
            }

            case State::FADE_OUT_TO_PASS: {
                double cl = 0.0, cr = 0.0;
                mChains[mCurChain].step(inL, inR, cl, cr);
                const double w = hannUp(mFadePos);
                outL = (1.0 - w) * cl + w * passL;
                outR = (1.0 - w) * cr + w * passR;
                if (++mFadePos >= kFadeFrames) {
                    captureChainStats(mChains[mCurChain]);
                    mChains[mCurChain].reset();
                    setState(State::PASSTHROUGH);
                    applyControlUpdate();
                }
                return;
            }

            case State::VALLEY_FADE_OUT: {
                double srcL = passL;
                double srcR = passR;
                if (mValleySrc == ValleySrc::CHAIN) {
                    mChains[mCurChain].step(inL, inR, srcL, srcR);
                } else if (mValleySrc == ValleySrc::BLEND_PASS_CHAIN) {
                    double cl = 0.0, cr = 0.0;
                    mChains[mCurChain].step(inL, inR, cl, cr);
                    srcL = (1.0 - mValleyBlendW) * passL + mValleyBlendW * cl;
                    srcR = (1.0 - mValleyBlendW) * passR + mValleyBlendW * cr;
                } else if (mValleySrc == ValleySrc::BLEND_TWO_CHAINS) {
                    const int alt = mCurChain ^ 1;
                    double l0 = 0.0, r0 = 0.0, l1 = 0.0, r1 = 0.0;
                    mChains[mCurChain].step(inL, inR, l0, r0);
                    mChains[alt].step(inL, inR, l1, r1);
                    srcL = (1.0 - mValleyBlendW) * l0 + mValleyBlendW * l1;
                    srcR = (1.0 - mValleyBlendW) * r0 + mValleyBlendW * r1;
                }
                const double env = 1.0 - hannUp(mFadePos);
                outL = srcL * env;
                outR = srcR * env;
                if (++mFadePos >= kFadeFrames) {
                    captureChainStats(mChains[0]);
                    captureChainStats(mChains[1]);
                    mChains[0].reset();
                    mChains[1].reset();
                    setState(State::VALLEY_HOLD);
                    /* If valley was already cancelled while fading down, exit immediately. */
                    if (mSnap.mixerPhase != MixerPhase::DRAIN_FOR_RAISE &&
                        mSnap.mixerPhase != MixerPhase::COMMITTING_RAISE) {
                        applyControlUpdate();
                    }
                }
                return;
            }

            case State::VALLEY_HOLD:
                outL = 0.0;
                outR = 0.0;
                (void)coord;
                return;

            case State::VALLEY_PREROLL_ON: {
                double dummyL = 0.0, dummyR = 0.0;
                mChains[mCurChain].step(inL, inR, dummyL, dummyR);
                outL = 0.0;
                outR = 0.0;
                if (--mPrerollLeft <= 0) {
                    mFadePos = 0;
                    setState(State::VALLEY_FADE_IN);
                }
                return;
            }

            case State::VALLEY_FADE_IN: {
                double cl = 0.0, cr = 0.0;
                mChains[mCurChain].step(inL, inR, cl, cr);
                const double w = hannUp(mFadePos);
                outL = cl * w;
                outR = cr * w;
                if (++mFadePos >= kFadeFrames) {
                    setState(State::ACTIVE);
                    applyControlUpdate();
                }
                return;
            }

            case State::VALLEY_FADE_IN_PASS: {
                const double w = hannUp(mFadePos);
                outL = passL * w;
                outR = passR * w;
                if (++mFadePos >= kFadeFrames) {
                    setState(State::PASSTHROUGH);
                    applyControlUpdate();
                }
                return;
            }
        }
    }

    inline double readSample(const void *buf, size_t i) const noexcept {
        return readPcmSample(mFormat, mScale, buf, i);
    }

    /* Writes one stereo frame and returns true iff both quantized integer samples are 0. */
    inline bool writeFrame(void *buf, size_t frameIdx, double l, double r) const noexcept {
        if (!(l == l)) l = 0.0;
        if (!(r == r)) r = 0.0;
        const double sl = std::nearbyint(l * mScale);
        const double sr = std::nearbyint(r * mScale);
        if (mFormat == kFormatS16) {
            const int16_t il = static_cast<int16_t>(
                    sl > 32767.0 ? 32767.0 : (sl < -32768.0 ? -32768.0 : sl));
            const int16_t ir = static_cast<int16_t>(
                    sr > 32767.0 ? 32767.0 : (sr < -32768.0 ? -32768.0 : sr));
            auto *p = static_cast<int16_t *>(buf);
            p[2 * frameIdx] = il;
            p[2 * frameIdx + 1] = ir;
            return (il | ir) == 0;
        } else {
            const int32_t il = static_cast<int32_t>(
                    sl > 2147483647.0 ? 2147483647.0 : (sl < -2147483648.0 ? -2147483648.0 : sl));
            const int32_t ir = static_cast<int32_t>(
                    sr > 2147483647.0 ? 2147483647.0 : (sr < -2147483648.0 ? -2147483648.0 : sr));
            auto *p = static_cast<int32_t *>(buf);
            p[2 * frameIdx] = il;
            p[2 * frameIdx + 1] = ir;
            return (il | ir) == 0;
        }
    }

    bool isBufferAllZero(const void *buf, size_t frames) const noexcept {
        const size_t n = frames * 2;
        if (mFormat == kFormatS16) {
            const auto *p = static_cast<const int16_t *>(buf);
            uint16_t acc = 0;
            for (size_t i = 0; i < n; i++) acc |= static_cast<uint16_t>(p[i]);
            return acc == 0;
        } else {
            const auto *p = static_cast<const int32_t *>(buf);
            uint32_t acc = 0;
            for (size_t i = 0; i < n; i++) acc |= static_cast<uint32_t>(p[i]);
            return acc == 0;
        }
    }

    void updateSilentCountFromBuffer(const void *buf, size_t frames) noexcept {
        if (mFormat == kFormatS16) {
            const auto *p = static_cast<const int16_t *>(buf);
            for (size_t i = 0; i < frames; i++) {
                if ((p[2 * i] | p[2 * i + 1]) == 0) {
                    mSilentOutFrames++;
                } else {
                    mSilentOutFrames = 0;
                    mEverProducedAudio = true;
                }
            }
        } else {
            const auto *p = static_cast<const int32_t *>(buf);
            for (size_t i = 0; i < frames; i++) {
                if ((p[2 * i] | p[2 * i + 1]) == 0) {
                    mSilentOutFrames++;
                } else {
                    mSilentOutFrames = 0;
                    mEverProducedAudio = true;
                }
            }
        }
    }

    void zeroBuffer(void *buf, size_t frames) const noexcept {
        const size_t bytes =
                frames * 2 * (mFormat == kFormatS16 ? sizeof(int16_t) : sizeof(int32_t));
        std::memset(buf, 0, bytes);
    }

    void captureChainStats(BassChainAdapter &chain) noexcept {
        const double gb = chain.minBassGain();
        const double gf = chain.minFullGain();
        if (gb < mStatMinGB) mStatMinGB = gb;
        if (gf < mStatMinGF) mStatMinGF = gf;
        chain.resetStats();
    }

    void resetMeterLocal() noexcept {
        mStatFrames = 0;
        mStatCalls = 0;
        mStatPeakIn = 0.0;
        mStatPeakOut = 0.0;
        mStatMinGB = 1.0;
        mStatMinGF = 1.0;
        mStatUs = 0.0;
        mStatMaxUs = 0.0;
    }

    void recordMeter(StreamCoord &coord, size_t frames, double peakIn, double peakOut,
                     double us) noexcept {
        if (peakIn > mStatPeakIn) mStatPeakIn = peakIn;
        if (peakOut > mStatPeakOut) mStatPeakOut = peakOut;
        mStatUs += us;
        if (us > mStatMaxUs) mStatMaxUs = us;
        mStatCalls++;
        mStatFrames += static_cast<unsigned>(frames);
        if (mStatFrames >= kStatFrames) {
            MeterReport rep;
            rep.peakIn = mStatPeakIn;
            rep.peakOut = mStatPeakOut;
            rep.lcDb = mChains[mCurChain].loudnessCompDb();
            rep.minBassGain = mStatMinGB;
            rep.minFullGain = mStatMinGF;
            rep.boostDb = mSnap.compBoostDb;
            rep.avgUs = mStatCalls > 0 ? (mStatUs / mStatCalls) : 0.0;
            rep.maxUs = mStatMaxUs;
            rep.rtPercent =
                    mStatFrames > 0 ? (100.0 * mStatUs / (mStatFrames / 48.0 * 1000.0)) : 0.0;
            rep.reference = mSnap.params.reference ? 1u : 0u;
            rep.silenceSkipped = mSilenceSkipped ? 1u : 0u;
            coord.meter.publish(rep);
            mChains[mCurChain].resetStats();
            resetMeterLocal();
        }
    }

    void finishBlock(StreamCoord &coord, bool outAllZero, int64_t endNowNs) noexcept {
        mLastBlockEndNs = endNowNs;
        coord.silenceSkipped.store(mSilenceSkipped, std::memory_order_relaxed);
        coord.rtState.store(static_cast<int>(mState), std::memory_order_relaxed);
        coord.silentOutFrames.store(mSilentOutFrames, std::memory_order_release);
        coord.everProducedAudio.store(mEverProducedAudio, std::memory_order_release);
        if (!outAllZero) {
            coord.lastNonSilentNs.store(endNowNs, std::memory_order_release);
        }
        coord.lastExitNs.store(endNowNs, std::memory_order_release);
        coord.inProcess.store(false, std::memory_order_release);
    }

    int mFormat = kFormatS16;
    double mScale = 32768.0;

    ControlSnapshot mSnap{};
    uint64_t mSnapSeq = 0;
    uint64_t mAppliedParamsGen = 0;

    State mState = State::PASSTHROUGH;
    std::atomic<uint32_t> mReportedLatencyFrames{0};
    BassChainAdapter mChains[2];
    int mCurChain = 0;

    int mPrerollLeft = 0;
    int mFadePos = 0;

    double mPassGain = 1.0;
    double mPassGainStart = 1.0;
    double mPassGainTarget = 1.0;
    int mPassRampPos = kFadeFrames;

    ValleySrc mValleySrc = ValleySrc::PASS;
    double mValleyBlendW = 0.0;

    uint64_t mConsecZeroInFrames = 0;
    uint64_t mTailQuietFrames = 0;
    bool mSilenceSkipped = false;
    uint64_t mSilentOutFrames = kPipeDrainFrames;
    bool mEverProducedAudio = false;
    int64_t mLastBlockEndNs = 0;

    unsigned mStatFrames = 0;
    unsigned mStatCalls = 0;
    double mStatPeakIn = 0.0;
    double mStatPeakOut = 0.0;
    double mStatMinGB = 1.0;
    double mStatMinGF = 1.0;
    double mStatUs = 0.0;
    double mStatMaxUs = 0.0;
};

}  // namespace gaokun::spkfx

#endif  // GAOKUN_SPEAKERFX_RT_H
