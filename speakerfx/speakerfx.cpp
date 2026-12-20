/*
 * speakerfx.cpp -- libgaokunspeakerfx.so, the speaker processing behind the
 * audio HAL's playback hook (crdroid-patches:patches/hardware-interfaces/0009).
 *
 * WHERE IT RUNS
 * The AIDL audio HAL (StreamPrimary) hands every playback block to
 * playback_hook_process() right before writing it into ALSA, in place.  That
 * is after AudioFlinger has mixed everything, games' FAST tracks included --
 * which no session effect ever sees -- so the bass chain and its ceiling
 * cover every sound the speakers play.
 *
 * ACTIVATION
 * Enabled by default on the built-in speaker (card 0, device 1) whenever
 * `vendor.gaokun3.histen.on` is not "0" (unset = enabled) and
 * `vendor.gaokun3.speakerfx.engine` is not "histen" (unset or "bass").
 * Only "0" turns speaker enhancement off; "histen" hands off to the session
 * effect (effects/) while this hook stays a bit-exact passthrough.
 *
 * REAL-TIME ARCHITECTURE
 * ----------------------
 * All blocking work is offloaded to a single shared non-RT control thread
 * (`SCHED_OTHER`, started when the first speaker stream opens and joined when
 * the last closes):
 *   - System property reads (switch, mode, tuning knobs, base digital volume)
 *   - ALSA control device I/O (`poll` + `SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS` +
 *     periodic poll for mixer readback, safe mid-stream 78 <-> 84 borrow/return)
 *   - Periodic (~2 s) meter and state-transition logging to logd
 *
 * The real-time audio thread (`playback_hook_process()`, `SCHED_FIFO`) runs
 * exclusively inside `speakerfx_rt.h`:
 *   - ZERO syscalls, ZERO locks, ZERO heap allocations, ZERO logd writes
 *   - Wait-free `AtomicSnapshot<ControlSnapshot>` reads (1 atomic load steady-state)
 *   - 8 ms raised-cosine crossfades + 3 ms look-ahead pre-roll on all switches
 *   - 2-phase pipeline-drained (100 ms silence) safe mid-stream WSA borrow/return
 *   - All-zero silence short-circuit skip with zero-truncation wake-up and
 *     continuous EchoReference zero filling
 *
 * PUBLIC C ABI (only these 5 symbols are exported; latency_frames is optional)
 *   void *playback_hook_open(int card, int device, int sampleRate,
 *                            int channelCount, int pcmFormat);
 *   void playback_hook_process(void *handle, void *buffer, size_t frames);
 *   void playback_hook_close(void *handle);
 *   gaokun::echoref::EchoReference *playback_hook_echo_reference(void);
 *   uint32_t playback_hook_latency_frames(void *handle);  // lock-free; 0 or 144 (3 ms)
 *
 * TUNING KNOBS (persist.vendor.gaokun3.speakerfx.bass.*; unset = shipped defaults)
 *   lowboost=14 dB, lowhp=50 Hz, lowsub=10 dB, trim=-3 dB, harm=-9 dB,
 *   lc=0.15 (ref -19 dBFS, max 12 dB), mbc=1, mbcalign=1, xtc=0.80 (@30 cm / 250 Hz),
 *   xtcouter=1, margin=1.0 dB, lowceil=-4.0 dBFS (>=0: off),
 *   makeup=+8 dB (effective = makeup - borrowed dB).
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#ifndef GAOKUN_SPKFX_HOST_TEST
#include <android/log.h>
#include <sound/asound.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#endif

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "bass_chain.h"
#include "echo_reference.h"
#include "speakerfx_rt.h"

#ifdef GAOKUN_SPKFX_HOST_TEST
#include "speakerfx_host_test.h"
#endif

namespace {

using gaokun::spkfx::AtomicSnapshot;
using gaokun::spkfx::ControlSnapshot;
using gaokun::spkfx::kFormatS16;
using gaokun::spkfx::kFormatS32;
using gaokun::spkfx::kPipeDrainFrames;
using gaokun::spkfx::MeterReport;
using gaokun::spkfx::MixerPhase;
using gaokun::spkfx::RtProcessor;
using gaokun::spkfx::StreamCoord;

#ifndef GAOKUN_SPKFX_HOST_TEST
constexpr char kTag[] = "gaokun_spkfx";
#endif

constexpr int kSpeakerCard = 0;
constexpr int kSpeakerDevice = 1;
constexpr size_t kPropBufLen = 96;

constexpr char kMasterProp[] = "vendor.gaokun3.histen.on";
constexpr char kEngineProp[] = "vendor.gaokun3.speakerfx.engine";
constexpr char kBaseProp[] = "vendor.gaokun3.audioroute.spkdig";
constexpr char kRefProp[] = "vendor.gaokun3.speakerfx.ref";
#define BASS_PROP(name) "persist.vendor.gaokun3.speakerfx.bass." name

constexpr int kUnityDig = 84; /* 0 dB at 1 dB/step, kernel cap (audio-route.sh) */

constexpr int64_t kIdleDrainNs = 120LL * 1000 * 1000;            /* 120 ms idle -> pipe drained */
constexpr int64_t kBorrowRetryCooldownNs = 10LL * 1000 * 1000 * 1000; /* 10 s after write failure */
constexpr int kDefaultSteadyPollMs = 50;
constexpr int kDefaultFastPollMs = 2;

#ifdef GAOKUN_SPKFX_HOST_TEST
std::atomic<gaokun::spkfx::test::HostTestEnv *> gTestEnv{nullptr};
std::atomic<int> gSteadyPollMs{kDefaultSteadyPollMs};
std::atomic<int> gFastPollMs{kDefaultFastPollMs};
#else
constexpr char kCtlDevice[] = "/dev/snd/controlC0";
constexpr const char *kDigCtls[] = {"WSA_RX0 Digital Volume", "WSA_RX1 Digital Volume"};
#endif

/* ---- Non-RT monotonic clock & zero-syscall RT clock ---------------------- */

int64_t monoClockNs() noexcept {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<int64_t>(t.tv_sec) * 1000000000LL + static_cast<int64_t>(t.tv_nsec);
}

class RtClock {
  public:
    void init() noexcept {
#if defined(__aarch64__) && !defined(GAOKUN_SPKFX_HOST_TEST)
        uint64_t freq = 0;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        mFreq.store(freq > 0 ? freq : 19200000ULL, std::memory_order_relaxed);
#endif
        syncMonoOffset();
    }

    /* Called from open() and the non-RT control thread to keep cntvct -> CLOCK_MONOTONIC aligned. */
    void syncMonoOffset() noexcept {
#if defined(__aarch64__) && !defined(GAOKUN_SPKFX_HOST_TEST)
        const uint64_t ticks = readTicks();
        const int64_t monoNs = monoClockNs();
        const int64_t tickNs = ticksToRawNs(ticks);
        mMonoOffsetNs.store(monoNs - tickNs, std::memory_order_relaxed);
#endif
    }

    inline uint64_t readTicks() const noexcept {
#if defined(__aarch64__) && !defined(GAOKUN_SPKFX_HOST_TEST)
        uint64_t v = 0;
        asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
        return v;
#else
        return static_cast<uint64_t>(monoClockNs());
#endif
    }

    inline double ticksToUs(uint64_t deltaTicks) const noexcept {
#if defined(__aarch64__) && !defined(GAOKUN_SPKFX_HOST_TEST)
        const uint64_t freq = mFreq.load(std::memory_order_relaxed);
        return static_cast<double>(deltaTicks) * 1e6 / static_cast<double>(freq);
#else
        return static_cast<double>(deltaTicks) * 1e-3;
#endif
    }

    inline int64_t ticksToMonoNs(uint64_t ticks) const noexcept {
#if defined(__aarch64__) && !defined(GAOKUN_SPKFX_HOST_TEST)
        return ticksToRawNs(ticks) + mMonoOffsetNs.load(std::memory_order_relaxed);
#else
        return static_cast<int64_t>(ticks);
#endif
    }

  private:
#if defined(__aarch64__) && !defined(GAOKUN_SPKFX_HOST_TEST)
    inline int64_t ticksToRawNs(uint64_t ticks) const noexcept {
        const uint64_t freq = mFreq.load(std::memory_order_relaxed);
        /* Pure 64-bit hardware udiv (avoids compiler-rt __udivti3).
         * For realistic ARM generic timers (<= 1 GHz, 19.2 MHz on SC8280XP),
         * (ticks % freq) * 1e9 strictly fits in uint64_t (< 1e18 < 1.84e19). */
        const uint64_t sec = ticks / freq;
        const uint64_t rem = ticks % freq;
        if (freq <= 1000000000ULL) {
            return static_cast<int64_t>(sec * 1000000000ULL + (rem * 1000000000ULL) / freq);
        }
        return static_cast<int64_t>(sec * 1000000000ULL +
                                    static_cast<uint64_t>(static_cast<double>(rem) * 1e9 /
                                                          static_cast<double>(freq)));
    }
    std::atomic<uint64_t> mFreq{19200000ULL};
    std::atomic<int64_t> mMonoOffsetNs{0};
#endif
};

/* ---- Platform abstraction (Android real / Host test mock) ---------------- */

namespace platform {

void logLine(const char *msg) noexcept {
#ifdef GAOKUN_SPKFX_HOST_TEST
    if (auto *env = gTestEnv.load(std::memory_order_acquire)) {
        env->recordLog(msg);
    }
#else
    __android_log_write(ANDROID_LOG_INFO, kTag, msg);
#endif
}

int getProp(const char *name, char *buf, size_t bufLen) noexcept {
#ifdef GAOKUN_SPKFX_HOST_TEST
    if (auto *env = gTestEnv.load(std::memory_order_acquire)) {
        return env->getProp(name, buf, bufLen);
    }
    if (bufLen > 0) buf[0] = '\0';
    return 0;
#else
    (void)bufLen;
    return __system_property_get(name, buf);
#endif
}

int openCtl() noexcept {
#ifdef GAOKUN_SPKFX_HOST_TEST
    if (auto *env = gTestEnv.load(std::memory_order_acquire)) {
        return env->openCtl();
    }
    return -1;
#else
    const int fd = open(kCtlDevice, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd >= 0) {
        int subscribe = 1;
        /* Optional: if unsupported or denied, periodic poll still reads mixer. */
        (void)ioctl(fd, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &subscribe);
    }
    return fd;
#endif
}

void closeCtl(int fd) noexcept {
    if (fd < 0) return;
#ifdef GAOKUN_SPKFX_HOST_TEST
    if (auto *env = gTestEnv.load(std::memory_order_acquire)) {
        env->closeCtl(fd);
    }
#else
    close(fd);
#endif
}

int ctlPollFd(int fd) noexcept {
    if (fd < 0) return -1;
#ifdef GAOKUN_SPKFX_HOST_TEST
    if (auto *env = gTestEnv.load(std::memory_order_acquire)) {
        return env->ctlPollFd();
    }
    return -1;
#else
    return fd;
#endif
}

bool drainCtlEvents(int fd) noexcept {
    if (fd < 0) return false;
#ifdef GAOKUN_SPKFX_HOST_TEST
    if (auto *env = gTestEnv.load(std::memory_order_acquire)) {
        return env->drainCtlEvents();
    }
    return false;
#else
    snd_ctl_event ev{};
    bool any = false;
    while (read(fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev))) {
        if (ev.type == SNDRV_CTL_EVENT_ELEM) any = true;
    }
    return any;
#endif
}

#ifndef GAOKUN_SPKFX_HOST_TEST
bool digCtl(int fd, unsigned req, const char *name, long *value) noexcept {
    snd_ctl_elem_value v{};
    v.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
    std::strncpy(reinterpret_cast<char *>(v.id.name), name, sizeof(v.id.name) - 1);
    if (req == SNDRV_CTL_IOCTL_ELEM_WRITE) v.value.integer.value[0] = *value;
    if (ioctl(fd, req, &v) < 0) return false;
    if (req == SNDRV_CTL_IOCTL_ELEM_READ) *value = v.value.integer.value[0];
    return true;
}
#endif

int readDig(int fd) noexcept {
    if (fd < 0) return -1;
#ifdef GAOKUN_SPKFX_HOST_TEST
    if (auto *env = gTestEnv.load(std::memory_order_acquire)) {
        return env->readDig();
    }
    return -1;
#else
    long hi = -1;
    for (const char *name : kDigCtls) {
        long v = 0;
        if (!digCtl(fd, SNDRV_CTL_IOCTL_ELEM_READ, name, &v)) return -1;
        if (v > hi) hi = v;
    }
    return static_cast<int>(hi);
#endif
}

bool writeDig(int fd, int value) noexcept {
    if (fd < 0) return false;
#ifdef GAOKUN_SPKFX_HOST_TEST
    if (auto *env = gTestEnv.load(std::memory_order_acquire)) {
        return env->writeDig(value);
    }
    return false;
#else
    bool ok = true;
    for (const char *name : kDigCtls) {
        long v = value;
        ok = digCtl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, name, &v) && ok;
    }
    return ok;
#endif
}

}  // namespace platform

void logi(const char *fmt, ...) noexcept {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    platform::logLine(buf);
}

/* ---- Property helpers (control thread / open() only) --------------------- */

bool propIs(const char *name, const char *value) noexcept {
    char buf[kPropBufLen] = {0};
    if (platform::getProp(name, buf, sizeof(buf)) <= 0) return false;
    return std::strcmp(buf, value) == 0;
}

double propDouble(const char *name, double lo, double hi, double fallback) noexcept {
    char buf[kPropBufLen] = {0};
    if (platform::getProp(name, buf, sizeof(buf)) <= 0) return fallback;
    char *end = nullptr;
    const double v = std::strtod(buf, &end);
    if (end == buf || !(v == v) || v < lo || v > hi) return fallback;
    return v;
}

bool readWanted() noexcept {
#ifdef GAOKUN_SPKFX_MASTER_ONLY
    (void)kEngineProp;
    return !propIs(kMasterProp, "0");
#else
    return !propIs(kMasterProp, "0") && !propIs(kEngineProp, "histen");
#endif
}

double boostDbToGain(double boostDb) noexcept {
    return boostDb <= 0.0 ? 1.0 : std::pow(10.0, -boostDb / 20.0);
}

gaokun::BassParams readParams(double compBoostDb) noexcept {
    gaokun::BassParams p;
    p.reference = propIs(kRefProp, "1");
    p.lowBoostDb = propDouble(BASS_PROP("lowboost"), 0.0, 24.0, p.lowBoostDb);
    p.lowHpHz = propDouble(BASS_PROP("lowhp"), 0.0, 120.0, p.lowHpHz);
    if (p.lowHpHz > 0.0 && p.lowHpHz < 20.0) p.lowHpHz = 20.0;
    p.lowSubDb = propDouble(BASS_PROP("lowsub"), -99.0, 12.0, p.lowSubDb);
    p.baseTrimDb = propDouble(BASS_PROP("trim"), -12.0, 0.0, p.baseTrimDb);
    p.vbGainDb = propDouble(BASS_PROP("harm"), -99.0, 0.0, p.vbGainDb);
    p.lcSlope = propDouble(BASS_PROP("lc"), 0.0, 1.0, p.lcSlope);
    p.lcMaxDb = propDouble(BASS_PROP("lcmax"), 0.0, 18.0, p.lcMaxDb);
    p.mbcOn = !propIs(BASS_PROP("mbc"), "0");
    p.mbcExtraAlign = !propIs(BASS_PROP("mbcalign"), "0");
    p.xtcK = propDouble(BASS_PROP("xtc"), 0.0, 0.9, p.xtcK);
    p.xtcOuterBand = !propIs(BASS_PROP("xtcouter"), "0");
    p.xtcDistCm = propDouble(BASS_PROP("xtcdist"), 15.0, 200.0, p.xtcDistCm);
    p.xtcLoHz = propDouble(BASS_PROP("xtclo"), 100.0, 2000.0, p.xtcLoHz);
    p.extraHeadroomMarginDb = propDouble(BASS_PROP("margin"), 0.0, 6.0, p.extraHeadroomMarginDb);
    p.lowCeilingDb = propDouble(BASS_PROP("lowceil"), -18.0, 0.0, p.lowCeilingDb);
    p.makeupDb = propDouble(BASS_PROP("makeup"), -20.0, 12.0, p.makeupDb) - compBoostDb;
    return p;
}

bool sameKnobs(const gaokun::BassParams &a, const gaokun::BassParams &b) noexcept {
    return a.reference == b.reference && a.lowBoostDb == b.lowBoostDb &&
           a.lowHpHz == b.lowHpHz && a.lowSubDb == b.lowSubDb && a.baseTrimDb == b.baseTrimDb &&
           a.vbGainDb == b.vbGainDb && a.lcSlope == b.lcSlope &&
           a.lcMaxDb == b.lcMaxDb && a.mbcOn == b.mbcOn &&
           a.mbcExtraAlign == b.mbcExtraAlign && a.xtcK == b.xtcK &&
           a.xtcOuterBand == b.xtcOuterBand && a.xtcDistCm == b.xtcDistCm &&
           a.xtcLoHz == b.xtcLoHz && a.extraHeadroomMarginDb == b.extraHeadroomMarginDb &&
           a.lowCeilingDb == b.lowCeilingDb && a.makeupDb == b.makeupDb;
}

void logParams(const char *why, const gaokun::BassParams &p, double boostDb) noexcept {
    logi("%s: ref=%d lowboost=%.1f lowhp=%.0f lowsub=%.1f trim=%.1f harm=%.1f "
         "lc=%.2f/max%.0f mbc=%d mbcalign=%d xtc=%.2f@%.0fcm/%.0fHz xtcouter=%d margin=%.1f "
         "lowceil=%.1f makeup=%+.1fdB (boost %.0fdB taken off)",
         why, p.reference ? 1 : 0, p.lowBoostDb, p.lowHpHz, p.lowSubDb, p.baseTrimDb, p.vbGainDb,
         p.lcSlope, p.lcMaxDb, p.mbcOn ? 1 : 0, p.mbcExtraAlign ? 1 : 0,
         p.xtcK, p.xtcDistCm, p.xtcLoHz, p.xtcOuterBand ? 1 : 0, p.extraHeadroomMarginDb,
         p.lowCeilingDb, p.makeupDb, boostDb);
}

/* ---- EchoReference singleton --------------------------------------------- */

gaokun::echoref::EchoReference &echoReference() noexcept {
    static gaokun::echoref::EchoReference r;
    return r;
}

std::atomic<bool> gEchoTapBusy{false};

/* ---- Per-stream state ---------------------------------------------------- */

struct Stream {
    RtProcessor rt;
    StreamCoord coord;

    /* Protected by Controller::mStateMutex (never touched by audio thread). */
    Stream *next = nullptr;
    bool digRaised = false;
    uint64_t lastMeterSeq = 0;
};

/* ---- RAII lock helper (no exceptions) ------------------------------------ */

struct PthreadLock {
    pthread_mutex_t &mu;
    explicit PthreadLock(pthread_mutex_t &m) noexcept : mu(m) { pthread_mutex_lock(&mu); }
    ~PthreadLock() noexcept { pthread_mutex_unlock(&mu); }
    PthreadLock(const PthreadLock &) = delete;
    PthreadLock &operator=(const PthreadLock &) = delete;
};

bool makeNonBlockingPipe(int fds[2]) noexcept {
    if (pipe(fds) != 0) {
        fds[0] = fds[1] = -1;
        return false;
    }
    for (int i = 0; i < 2; i++) {
        const int fl = fcntl(fds[i], F_GETFL, 0);
        if (fl >= 0) fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    }
    return true;
}

/* ---- Shared non-RT controller (one per process, active while streams > 0) */

class Controller {
  public:
    RtClock &clock() noexcept { return mClock; }
    const AtomicSnapshot<ControlSnapshot> &snapshot() const noexcept { return mCtrlSnap; }

    Stream *openStream(int pcmFormat) noexcept {
        Stream *s = new (std::nothrow) Stream();
        if (s == nullptr) return nullptr;

        PthreadLock lifeLk(mLifecycleMu);

        bool firstStream = false;
        {
            PthreadLock stateLk(mStateMu);
            firstStream = (mStreams == nullptr);
        }

        if (firstStream) {
            mClock.init();
            resetSessionLocked();

            mDigBase = static_cast<int>(propDouble(kBaseProp, 0.0, kUnityDig, -1.0));
            const bool canBorrow = (mDigBase >= 0 && mDigBase < kUnityDig);
            if (canBorrow) {
                mCtlFd = platform::openCtl();
                if (mCtlFd < 0) {
                    logi("mixer: control device open failed (%s) -- not borrowing",
                         std::strerror(errno));
                } else {
                    mLastDig = platform::readDig(mCtlFd);
                }
            }

            const bool want = readWanted();
            mPrevWanted = want;

            if (mCtlFd >= 0 && canBorrow) {
                if (want) {
                    if (mLastDig != kUnityDig) {
                        const int prev = mLastDig;
                        if (platform::writeDig(mCtlFd, kUnityDig)) {
                            const int after = platform::readDig(mCtlFd);
                            mLastDig = (after >= 0) ? after : kUnityDig;
                            mMixerBorrowed = true;
                            s->digRaised = true;
                            mDigRaised = 1;
                            logi("mixer: WSA digital %d -> %d (base %d)", prev, mLastDig, mDigBase);
                        } else {
                            mBorrowBlocked = true;
                            mBorrowRetryAfterNs = monoClockNs() + kBorrowRetryCooldownNs;
                            const int after = platform::readDig(mCtlFd);
                            if (after >= 0) mLastDig = after;
                            logi("mixer: setting WSA digital %d failed: %s", kUnityDig,
                                 std::strerror(errno));
                        }
                    } else {
                        mMixerBorrowed = true;
                        s->digRaised = true;
                        mDigRaised = 1;
                    }
                }
                if (mLastDig >= 0) {
                    mHwBoostDb = (mLastDig > mDigBase) ? static_cast<double>(mLastDig - mDigBase)
                                                       : 0.0;
                }
            }

            ControlSnapshot initSnap;
            initSnap.epoch = ++mEpoch;
            initSnap.paramsGen = ++mParamsGen;
            initSnap.mixerPhase = MixerPhase::STEADY;
            initSnap.wanted = want ? 1u : 0u;
            initSnap.hwBoostDb = mHwBoostDb;
            initSnap.compBoostDb = mHwBoostDb;
            initSnap.passGain = boostDbToGain(mHwBoostDb);
            initSnap.params = readParams(mHwBoostDb);

            mCurSnap = initSnap;
            mCtrlSnap.publish(initSnap);
            const uint64_t seq = mCtrlSnap.seq();

            s->rt.init(pcmFormat, initSnap, seq);
            s->coord.seenEpoch.store(initSnap.epoch, std::memory_order_relaxed);
            s->coord.rtState.store(static_cast<int>(s->rt.state()), std::memory_order_relaxed);
            {
                PthreadLock stateLk(mStateMu);
                s->next = mStreams;
                mStreams = s;
                mOpenStreams = 1;
                mStopRequested = false;
            }

            logi("speaker stream open: format %d", pcmFormat);
            logi("%s (boost %.0f dB)", want ? "processing" : "passthrough", mHwBoostDb);
            if (want) logParams("knobs", initSnap.params, mHwBoostDb);

            startCtrlThread();
        } else {
            PthreadLock stateLk(mStateMu);
            const bool want = readWanted();
            const bool canBorrow = (mCtlFd >= 0 && mDigBase >= 0 && mDigBase < kUnityDig);
            if (want && canBorrow) {
                if (mLastDig >= kUnityDig && mMixerBorrowed) {
                    s->digRaised = true;
                    mDigRaised++;
                } else if (mLastDig < kUnityDig && !mBorrowBlocked) {
                    /* Another stream may already be playing at 78: let control thread
                     * coordinate a safe drained borrow across all open streams. */
                    mWantBorrowPending = true;
                }
            }
            const uint64_t seq = mCtrlSnap.seq();
            s->rt.init(pcmFormat, mCurSnap, seq);
            s->coord.seenEpoch.store(mCurSnap.epoch, std::memory_order_relaxed);
            s->coord.rtState.store(static_cast<int>(s->rt.state()), std::memory_order_relaxed);
            s->next = mStreams;
            mStreams = s;
            mOpenStreams++;
            logi("speaker stream open: format %d", pcmFormat);
            wakeCtrlThread();
        }
        return s;
    }

    void closeStream(Stream *s) noexcept {
        if (s == nullptr) return;
        logi("speaker stream close");

        PthreadLock lifeLk(mLifecycleMu);

        bool lastStream = false;
        {
            PthreadLock stateLk(mStateMu);
            Stream **pp = &mStreams;
            bool found = false;
            while (*pp != nullptr) {
                if (*pp == s) {
                    *pp = s->next;
                    s->next = nullptr;
                    found = true;
                    break;
                }
                pp = &(*pp)->next;
            }
            if (!found) return;
            if (mOpenStreams > 0) mOpenStreams--;
            if (s->digRaised) {
                s->digRaised = false;
                if (mDigRaised > 0) mDigRaised--;
            }
            if (mStreams == nullptr) {
                lastStream = true;
                mStopRequested = true;
            }
            wakeCtrlThread();
        }

        delete s;

        if (lastStream) {
            stopAndJoinCtrlThread();

            /* Safe: control thread is joined and mLifecycleMu prevents concurrent open(). */
            if (mCtlFd >= 0) {
                if (mMixerBorrowed && mDigBase >= 0) {
                    if (platform::writeDig(mCtlFd, mDigBase)) {
                        logi("mixer: WSA digital back to %d", mDigBase);
                    } else {
                        logi("mixer: restoring WSA digital %d failed: %s", mDigBase,
                             std::strerror(errno));
                    }
                    mMixerBorrowed = false;
                }
                platform::closeCtl(mCtlFd);
                mCtlFd = -1;
            }
            mDigRaised = 0;
            mOpenStreams = 0;
            mPhase = MixerPhase::STEADY;
        }
    }

#ifdef GAOKUN_SPKFX_HOST_TEST
    int debugDigRaised() noexcept {
        PthreadLock lk(mStateMu);
        return mDigRaised;
    }
    int debugOpenStreams() noexcept {
        PthreadLock lk(mStateMu);
        return mOpenStreams;
    }
    bool debugCtrlRunning() noexcept { return mCtrlRunning.load(std::memory_order_acquire); }
    bool debugMixerBorrowed() noexcept {
        PthreadLock lk(mStateMu);
        return mMixerBorrowed;
    }
    void debugWakeCtrl() noexcept {
        PthreadLock lk(mStateMu);
        wakeCtrlThread();
    }
#endif

  private:
    void resetSessionLocked() noexcept {
        mDigBase = -1;
        mCtlFd = -1;
        mLastDig = -1;
        mHwBoostDb = 0.0;
        mMixerBorrowed = false;
        mDigRaised = 0;
        mOpenStreams = 0;
        mPhase = MixerPhase::STEADY;
        mDrainStartEpoch = 0;
        mWantBorrowPending = false;
        mBorrowBlocked = false;
        mBorrowRetryAfterNs = 0;
        mPrevWanted = false;
    }

    void wakeCtrlThread() noexcept {
        const int wfd = mWakePipe[1];
        if (wfd >= 0) {
            const uint8_t b = 1;
            const ssize_t r = write(wfd, &b, 1);
            (void)r;
        }
    }

    void drainWakePipe() noexcept {
        if (mWakePipe[0] < 0) return;
        uint8_t buf[64];
        while (read(mWakePipe[0], buf, sizeof(buf)) > 0) {
        }
    }

    void startCtrlThread() noexcept {
        int pipeFds[2] = {-1, -1};
        if (!makeNonBlockingPipe(pipeFds)) return;
        {
            PthreadLock lk(mStateMu);
            mWakePipe[0] = pipeFds[0];
            mWakePipe[1] = pipeFds[1];
        }
        mCtrlRunning.store(true, std::memory_order_release);
        if (pthread_create(&mCtrlThread, nullptr, &Controller::ctrlThreadEntry, this) == 0) {
            mCtrlJoined = false;
        } else {
            mCtrlRunning.store(false, std::memory_order_release);
            PthreadLock lk(mStateMu);
            close(mWakePipe[0]);
            close(mWakePipe[1]);
            mWakePipe[0] = mWakePipe[1] = -1;
        }
    }

    void stopAndJoinCtrlThread() noexcept {
        {
            PthreadLock lk(mStateMu);
            wakeCtrlThread();
        }
        if (!mCtrlJoined) {
            pthread_join(mCtrlThread, nullptr);
            mCtrlJoined = true;
        }
        mCtrlRunning.store(false, std::memory_order_release);
        PthreadLock lk(mStateMu);
        if (mWakePipe[0] >= 0) {
            close(mWakePipe[0]);
            mWakePipe[0] = -1;
        }
        if (mWakePipe[1] >= 0) {
            close(mWakePipe[1]);
            mWakePipe[1] = -1;
        }
    }

    static void *ctrlThreadEntry(void *arg) noexcept {
        /* Drop inherited SCHED_FIFO priority from the HAL audio worker thread. */
        sched_param sp{};
        sp.sched_priority = 0;
        (void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
        (void)pthread_setname_np(pthread_self(), "spkfx_ctrl");
        static_cast<Controller *>(arg)->ctrlLoop();
        return nullptr;
    }

    int currentPollTimeoutMs() const noexcept {
        const bool fast = (mPhase == MixerPhase::DRAIN_FOR_RAISE);
#ifdef GAOKUN_SPKFX_HOST_TEST
        return fast ? gFastPollMs.load(std::memory_order_relaxed)
                    : gSteadyPollMs.load(std::memory_order_relaxed);
#else
        return fast ? kDefaultFastPollMs : kDefaultSteadyPollMs;
#endif
    }

    void ctrlLoop() noexcept {
        while (true) {
            pollfd pfds[2];
            nfds_t nfds = 0;
            pfds[nfds++] = pollfd{mWakePipe[0], POLLIN, 0};
            const int ctlPfd = platform::ctlPollFd(mCtlFd);
            int ctlIdx = -1;
            if (ctlPfd >= 0) {
                ctlIdx = static_cast<int>(nfds);
                pfds[nfds++] = pollfd{ctlPfd, POLLIN, 0};
            }

            const int timeoutMs = currentPollTimeoutMs();
            const int pr = poll(pfds, nfds, timeoutMs);
            if (pr > 0 && (pfds[0].revents & POLLIN)) {
                drainWakePipe();
            }

            bool ctlEvent = false;
            if (pr > 0 && ctlIdx >= 0 && (pfds[ctlIdx].revents & POLLIN)) {
                ctlEvent = platform::drainCtlEvents(mCtlFd);
            }

            {
                PthreadLock lk(mStateMu);
                if (mStopRequested) break;
            }

            ctrlStep(ctlEvent);
        }
        mCtrlRunning.store(false, std::memory_order_release);
    }

    /* Checks whether one stream's ALSA + ADSP pipeline is guaranteed silent.
     * Caller holds mStateMu. */
    static bool isStreamDrainedLocked(const Stream *s, int64_t nowNs, uint64_t requiredEpoch,
                                      uint64_t commitEpoch) noexcept {
        if (requiredEpoch != 0 &&
            s->coord.drainReadyEpoch.load(std::memory_order_acquire) >= requiredEpoch) {
            return true;
        }
        const bool busy = s->coord.inProcess.load(std::memory_order_seq_cst);
        const bool safeEpoch =
                (commitEpoch != 0 &&
                 s->coord.seenEpoch.load(std::memory_order_acquire) >= commitEpoch);
        if (!busy || safeEpoch) {
            if (!s->coord.everProducedAudio.load(std::memory_order_acquire)) return true;
            if (s->coord.silentOutFrames.load(std::memory_order_acquire) >= kPipeDrainFrames) {
                return true;
            }
            if (!busy) {
                const int64_t lastAudio = s->coord.lastNonSilentNs.load(std::memory_order_acquire);
                if (lastAudio > 0 && (nowNs - lastAudio) >= kIdleDrainNs) return true;
            }
        }
        return false;
    }

    bool allStreamsDrainedLocked(int64_t nowNs, uint64_t requiredEpoch,
                                 uint64_t commitEpoch = 0) const noexcept {
        if (mStreams == nullptr) return false;
        for (const Stream *s = mStreams; s != nullptr; s = s->next) {
            if (!isStreamDrainedLocked(s, nowNs, requiredEpoch, commitEpoch)) return false;
        }
        return true;
    }

    /* Dekker quiescence barrier: wait until every open stream is either outside
     * process() or has already observed snapshot >= targetEpoch. */
    bool waitStreamsQuiescent(uint64_t targetEpoch) noexcept {
        for (int iter = 0; iter < 250; iter++) {
            bool allReady = true;
            {
                PthreadLock lk(mStateMu);
                if (mStopRequested || mStreams == nullptr) return false;
                for (const Stream *s = mStreams; s != nullptr; s = s->next) {
                    const bool busy = s->coord.inProcess.load(std::memory_order_seq_cst);
                    const uint64_t seen = s->coord.seenEpoch.load(std::memory_order_acquire);
                    if (busy && seen < targetEpoch) {
                        allReady = false;
                        break;
                    }
                }
            }
            if (allReady) return true;
            timespec ts{0, 200000}; /* 200 us */
            nanosleep(&ts, nullptr);
        }
        return false;
    }

    void publishSnapshotLocked(MixerPhase phase, bool want, double hwBoostDb, double compBoostDb,
                               const gaokun::BassParams &params, bool paramsChanged) noexcept {
        ControlSnapshot snap = mCurSnap;
        snap.epoch = ++mEpoch;
        if (paramsChanged) snap.paramsGen = ++mParamsGen;
        snap.mixerPhase = phase;
        snap.wanted = want ? 1u : 0u;
        snap.hwBoostDb = hwBoostDb;
        snap.compBoostDb = compBoostDb;
        snap.passGain = boostDbToGain(compBoostDb);
        snap.params = params;
        mCurSnap = snap;
        mCtrlSnap.publish(snap);
    }

    void drainAndLogMeters() noexcept {
        struct PendingMeter {
            MeterReport rep;
        };
        PendingMeter batch[8];
        int count = 0;

        {
            PthreadLock lk(mStateMu);
            for (Stream *s = mStreams; s != nullptr && count < 8; s = s->next) {
                MeterReport rep{};
                if (s->coord.meter.tryLoad(s->lastMeterSeq, rep)) {
                    batch[count++].rep = rep;
                }
            }
        }

        const auto grDb = [](double g) { return -20.0 * std::log10(g > 1e-3 ? g : 1e-3); };
        for (int i = 0; i < count; i++) {
            const MeterReport &r = batch[i].rep;
            logi("meter: peak in %.3f out %.3f, lc %+.1f dB, bass-gr %.1f dB, gr %.1f dB, "
                 "boost %.0f dB, ref %u, %.0f us/block avg %.0f max (%.1f%% of real time)%s",
                 r.peakIn, r.peakOut, r.lcDb, grDb(r.minBassGain), grDb(r.minFullGain), r.boostDb,
                 r.reference, r.avgUs, r.maxUs, r.rtPercent, r.silenceSkipped ? " [idle-skip]" : "");
        }
    }

    /* 2-phase safe 78 -> 84 mixer borrow:
     *   Phase 1: publish COMMITTING_RAISE with pre-applied compBoostDb = targetBorrowBoost
     *            (streams hold silence in VALLEY_HOLD).
     *   Barrier: Dekker quiescence check + re-verify all streams still drained.
     *   Phase 2: writeDig(84), update gDigRaised, publish STEADY with wanted = true. */
    void executeSafeRaise(double targetBorrowBoost, int64_t nowNs) noexcept {
        uint64_t commitEpoch = 0;
        {
            PthreadLock lk(mStateMu);
            if (mStopRequested || mStreams == nullptr) return;
            const double preComp = std::fmax(mHwBoostDb, targetBorrowBoost);
            const gaokun::BassParams preParams = readParams(preComp);
            const bool pChanged = !sameKnobs(preParams, mCurSnap.params);
            mPhase = MixerPhase::COMMITTING_RAISE;
            publishSnapshotLocked(MixerPhase::COMMITTING_RAISE, /*want=*/false, mHwBoostDb, preComp,
                                  preParams, pChanged);
            commitEpoch = mCurSnap.epoch;
        }

        if (!waitStreamsQuiescent(commitEpoch)) {
            /* Stream stalled inside process(): abort raise without touching hardware. */
            PthreadLock lk(mStateMu);
            if (mStopRequested) return;
            mPhase = MixerPhase::DRAIN_FOR_RAISE;
            const gaokun::BassParams p = readParams(mHwBoostDb);
            publishSnapshotLocked(MixerPhase::DRAIN_FOR_RAISE, /*want=*/false, mHwBoostDb,
                                  mHwBoostDb, p, !sameKnobs(p, mCurSnap.params));
            mDrainStartEpoch = mCurSnap.epoch;
            return;
        }

        PthreadLock lk(mStateMu);
        if (mStopRequested || mStreams == nullptr) return;

        const bool wantNow = readWanted();
        if (!wantNow) {
            /* User switched off during commit: cancel cleanly without raising mixer. */
            mPhase = MixerPhase::STEADY;
            mPrevWanted = false;
            mWantBorrowPending = false;
            const gaokun::BassParams p = readParams(mHwBoostDb);
            publishSnapshotLocked(MixerPhase::STEADY, /*want=*/false, mHwBoostDb, mHwBoostDb, p,
                                  !sameKnobs(p, mCurSnap.params));
            return;
        }

        /* Re-verify EVERY stream is still drained (catches a paused stream that woke
         * up before seeing commitEpoch and emitted non-zero audio). */
        if (!allStreamsDrainedLocked(monoClockNs(), mDrainStartEpoch, commitEpoch)) {
            mPhase = MixerPhase::DRAIN_FOR_RAISE;
            const gaokun::BassParams p = readParams(mHwBoostDb);
            publishSnapshotLocked(MixerPhase::DRAIN_FOR_RAISE, /*want=*/false, mHwBoostDb,
                                  mHwBoostDb, p, !sameKnobs(p, mCurSnap.params));
            mDrainStartEpoch = mCurSnap.epoch;
            return;
        }

        const int prevDig = mLastDig;
        if (platform::writeDig(mCtlFd, kUnityDig)) {
            const int after = platform::readDig(mCtlFd);
            mLastDig = (after >= 0) ? after : kUnityDig;
            mHwBoostDb =
                    (mLastDig > mDigBase) ? static_cast<double>(mLastDig - mDigBase) : 0.0;
            mMixerBorrowed = true;
            mWantBorrowPending = false;
            for (Stream *s = mStreams; s != nullptr; s = s->next) {
                if (!s->digRaised) {
                    s->digRaised = true;
                    mDigRaised++;
                }
            }
            mPhase = MixerPhase::STEADY;
            const gaokun::BassParams p = readParams(mHwBoostDb);
            const bool pChanged = !sameKnobs(p, mCurSnap.params);
            publishSnapshotLocked(MixerPhase::STEADY, /*want=*/true, mHwBoostDb, mHwBoostDb, p,
                                  pChanged);
            logi("mixer: WSA digital %d -> %d (base %d, mid-stream)", prevDig, mLastDig, mDigBase);
            logi("processing (boost %.0f dB)", mHwBoostDb);
            logParams("knobs", p, mHwBoostDb);
        } else {
            mBorrowBlocked = true;
            mBorrowRetryAfterNs = nowNs + kBorrowRetryCooldownNs;
            mWantBorrowPending = false;
            const int after = platform::readDig(mCtlFd);
            if (after >= 0) {
                mLastDig = after;
                mHwBoostDb =
                        (mLastDig > mDigBase) ? static_cast<double>(mLastDig - mDigBase) : 0.0;
            }
            mPhase = MixerPhase::STEADY;
            const gaokun::BassParams p = readParams(mHwBoostDb);
            publishSnapshotLocked(MixerPhase::STEADY, /*want=*/true, mHwBoostDb, mHwBoostDb, p,
                                  !sameKnobs(p, mCurSnap.params));
            logi("mixer: setting WSA digital %d failed: %s (staying at boost %.0f dB)", kUnityDig,
                 std::strerror(errno), mHwBoostDb);
        }
    }

    /* 2-phase safe 84 -> 78 mixer return on natural silence >= 100 ms:
     *   Phase 1: publish COMMITTING_RETURN while KEEPING compBoostDb = mHwBoostDb (6 dB)
     *            so even if audio resumes mid-ioctl it is quieter, never +6 dB louder.
     *   Barrier: Dekker quiescence check + re-verify streams still silent & !wanted.
     *   Phase 2: writeDig(digBase), decrement gDigRaised, publish STEADY with boost=0. */
    void executeSafeReturn() noexcept {
        uint64_t commitEpoch = 0;
        {
            PthreadLock lk(mStateMu);
            if (mStopRequested || mStreams == nullptr) return;
            mPhase = MixerPhase::COMMITTING_RETURN;
            publishSnapshotLocked(MixerPhase::COMMITTING_RETURN, /*want=*/false, mHwBoostDb,
                                  mHwBoostDb, mCurSnap.params, /*paramsChanged=*/false);
            commitEpoch = mCurSnap.epoch;
        }

        if (!waitStreamsQuiescent(commitEpoch)) {
            PthreadLock lk(mStateMu);
            if (!mStopRequested) {
                mPhase = MixerPhase::STEADY;
                publishSnapshotLocked(MixerPhase::STEADY, /*want=*/false, mHwBoostDb, mHwBoostDb,
                                      mCurSnap.params, /*paramsChanged=*/false);
            }
            return;
        }

        PthreadLock lk(mStateMu);
        if (mStopRequested || mStreams == nullptr) return;

        const bool wantNow = readWanted();
        if (wantNow ||
            !allStreamsDrainedLocked(monoClockNs(), /*requiredEpoch=*/0, commitEpoch)) {
            mPhase = MixerPhase::STEADY;
            mPrevWanted = wantNow;
            publishSnapshotLocked(MixerPhase::STEADY, /*want=*/wantNow, mHwBoostDb, mHwBoostDb,
                                  mCurSnap.params, /*paramsChanged=*/false);
            return;
        }

        if (platform::writeDig(mCtlFd, mDigBase)) {
            const int after = platform::readDig(mCtlFd);
            mLastDig = (after >= 0) ? after : mDigBase;
            mHwBoostDb =
                    (mLastDig > mDigBase) ? static_cast<double>(mLastDig - mDigBase) : 0.0;
            mMixerBorrowed = false;
            for (Stream *s = mStreams; s != nullptr; s = s->next) {
                if (s->digRaised) {
                    s->digRaised = false;
                    if (mDigRaised > 0) mDigRaised--;
                }
            }
            mPhase = MixerPhase::STEADY;
            const gaokun::BassParams p = readParams(mHwBoostDb);
            publishSnapshotLocked(MixerPhase::STEADY, /*want=*/false, mHwBoostDb, mHwBoostDb, p,
                                  !sameKnobs(p, mCurSnap.params));
            logi("mixer: WSA digital back to %d (silence)", mDigBase);
        } else {
            /* Keep compBoostDb at mHwBoostDb so speakers are never left 6 dB loud. */
            mPhase = MixerPhase::STEADY;
            publishSnapshotLocked(MixerPhase::STEADY, /*want=*/false, mHwBoostDb, mHwBoostDb,
                                  mCurSnap.params, /*paramsChanged=*/false);
            logi("mixer: restoring WSA digital %d failed: %s", mDigBase, std::strerror(errno));
        }
    }

    void ctrlStep(bool ctlEvent) noexcept {
        mClock.syncMonoOffset();
        drainAndLogMeters();

        const int64_t nowNs = monoClockNs();

        bool needSafeRaise = false;
        bool needSafeReturn = false;
        double targetBorrowBoost = 0.0;

        {
            PthreadLock lk(mStateMu);
            if (mStopRequested || mStreams == nullptr) return;

            const bool canBorrow = (mCtlFd >= 0 && mDigBase >= 0 && mDigBase < kUnityDig);
            targetBorrowBoost = canBorrow ? static_cast<double>(kUnityDig - mDigBase) : 0.0;

            if (ctlEvent && mBorrowBlocked) {
                mBorrowBlocked = false;
            }
            if (mBorrowBlocked && nowNs >= mBorrowRetryAfterNs) {
                mBorrowBlocked = false;
            }

            /* 1. Read back real ALSA mixer level (on error keep conservative previous value). */
            bool hwChanged = false;
            if (mCtlFd >= 0 && mDigBase >= 0) {
                const int dig = platform::readDig(mCtlFd);
                if (dig >= 0) {
                    const double newBoost =
                            (dig > mDigBase) ? static_cast<double>(dig - mDigBase) : 0.0;
                    if (dig != mLastDig || newBoost != mHwBoostDb) {
                        mLastDig = dig;
                        mHwBoostDb = newBoost;
                        hwChanged = true;
                    }
                    if (dig >= kUnityDig) mBorrowBlocked = false;
                }
            }

            /* 2. Check master switch / engine mode. */
            const bool want = readWanted();
            const bool wantFlipped = (want != mPrevWanted);
            if (wantFlipped) {
                mPrevWanted = want;
                if (want) {
                    if (canBorrow && mLastDig >= 0 && mLastDig < kUnityDig && !mBorrowBlocked) {
                        mWantBorrowPending = true;
                    }
                } else {
                    mWantBorrowPending = false;
                }
            }

            /* 3. Handle ongoing DRAIN_FOR_RAISE. */
            if (mPhase == MixerPhase::DRAIN_FOR_RAISE) {
                if (!want || mBorrowBlocked || !canBorrow) {
                    mPhase = MixerPhase::STEADY;
                    mWantBorrowPending = false;
                    const gaokun::BassParams p = readParams(mHwBoostDb);
                    publishSnapshotLocked(MixerPhase::STEADY, want, mHwBoostDb, mHwBoostDb, p,
                                          !sameKnobs(p, mCurSnap.params));
                    logi("%s (boost %.0f dB)", want ? "processing" : "passthrough", mHwBoostDb);
                    return;
                }
                if (mLastDig >= kUnityDig) {
                    /* External tool raised mixer to unity while we were draining. */
                    mPhase = MixerPhase::STEADY;
                    mWantBorrowPending = false;
                    const gaokun::BassParams p = readParams(mHwBoostDb);
                    publishSnapshotLocked(MixerPhase::STEADY, /*want=*/true, mHwBoostDb, mHwBoostDb,
                                          p, !sameKnobs(p, mCurSnap.params));
                    logi("processing (boost %.0f dB)", mHwBoostDb);
                    return;
                }
                if (allStreamsDrainedLocked(nowNs, mDrainStartEpoch)) {
                    needSafeRaise = true;
                } else if (hwChanged) {
                    const gaokun::BassParams p = readParams(mHwBoostDb);
                    publishSnapshotLocked(MixerPhase::DRAIN_FOR_RAISE, /*want=*/false, mHwBoostDb,
                                          mHwBoostDb, p, !sameKnobs(p, mCurSnap.params));
                }
            } else {
                /* STEADY phase. */
                if (want && mWantBorrowPending && canBorrow && mLastDig >= 0 &&
                    mLastDig < kUnityDig && !mBorrowBlocked) {
                    if (allStreamsDrainedLocked(nowNs, /*requiredEpoch=*/0)) {
                        /* Already silent >= 100 ms or never played: borrow immediately! */
                        mDrainStartEpoch = 0;
                        needSafeRaise = true;
                    } else {
                        /* Actively playing: initiate smooth fade-out -> 100 ms valley. */
                        mPhase = MixerPhase::DRAIN_FOR_RAISE;
                        const gaokun::BassParams p = readParams(mHwBoostDb);
                        publishSnapshotLocked(MixerPhase::DRAIN_FOR_RAISE, /*want=*/false,
                                              mHwBoostDb, mHwBoostDb, p,
                                              !sameKnobs(p, mCurSnap.params));
                        mDrainStartEpoch = mCurSnap.epoch;
                        return;
                    }
                } else if (!want && mMixerBorrowed && canBorrow &&
                           allStreamsDrainedLocked(nowNs, /*requiredEpoch=*/0)) {
                    /* Naturally silent >= 100 ms while off: return 84 -> 78 cleanly. */
                    needSafeReturn = true;
                } else {
                    /* Normal steady-state snapshot refresh (switch, knobs, external mixer). */
                    const gaokun::BassParams p = readParams(mHwBoostDb);
                    const bool pChanged = !sameKnobs(p, mCurSnap.params);
                    const bool activeChanged = (want != (mCurSnap.wanted != 0));
                    const bool boostChanged = (mHwBoostDb != mCurSnap.compBoostDb);
                    if (activeChanged || pChanged || boostChanged) {
                        publishSnapshotLocked(MixerPhase::STEADY, want, mHwBoostDb, mHwBoostDb, p,
                                              pChanged);
                        if (activeChanged) {
                            logi("%s (boost %.0f dB)", want ? "processing" : "passthrough",
                                 mHwBoostDb);
                            if (want) logParams("knobs", p, mHwBoostDb);
                        } else if (want && pChanged) {
                            logParams("knobs changed", p, mHwBoostDb);
                        }
                    }
                }
            }
        }

        if (needSafeRaise) {
            executeSafeRaise(targetBorrowBoost, nowNs);
        } else if (needSafeReturn) {
            executeSafeReturn();
        }
    }

    /* Lock order: ALWAYS mLifecycleMu -> mStateMu. Control thread locks ONLY mStateMu.
     * Audio thread (playback_hook_process) NEVER acquires either lock. */
    pthread_mutex_t mLifecycleMu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t mStateMu = PTHREAD_MUTEX_INITIALIZER;

    RtClock mClock;
    AtomicSnapshot<ControlSnapshot> mCtrlSnap;
    ControlSnapshot mCurSnap{};

    Stream *mStreams = nullptr;
    int mOpenStreams = 0;
    int mDigRaised = 0;
    bool mStopRequested = false;

    int mDigBase = -1;
    int mCtlFd = -1;
    int mLastDig = -1;
    double mHwBoostDb = 0.0;
    bool mMixerBorrowed = false;

    MixerPhase mPhase = MixerPhase::STEADY;
    uint64_t mEpoch = 0;
    uint64_t mParamsGen = 0;
    uint64_t mDrainStartEpoch = 0;
    bool mWantBorrowPending = false;
    bool mBorrowBlocked = false;
    int64_t mBorrowRetryAfterNs = 0;
    bool mPrevWanted = false;

    int mWakePipe[2] = {-1, -1};
    pthread_t mCtrlThread{};
    bool mCtrlJoined = true;
    std::atomic<bool> mCtrlRunning{false};
};

Controller &controller() noexcept {
    static Controller c;
    return c;
}

}  // namespace

extern "C" __attribute__((visibility("default"))) void *playback_hook_open(
        int card, int device, int sampleRate, int channelCount, int pcmFormat) {
    if (card != kSpeakerCard || device != kSpeakerDevice) return nullptr;
    if (sampleRate != 48000 || channelCount != 2 ||
        (pcmFormat != kFormatS16 && pcmFormat != kFormatS32)) {
        logi("speaker stream %d Hz, %d ch, format %d: not processed (48 kHz stereo S16/S32 only)",
             sampleRate, channelCount, pcmFormat);
        return nullptr;
    }
    return controller().openStream(pcmFormat);
}

extern "C" __attribute__((visibility("default"))) void playback_hook_process(void *handle,
                                                                             void *buffer,
                                                                             size_t frames) {
    if (handle == nullptr || buffer == nullptr || frames == 0) return;
    Stream *s = static_cast<Stream *>(handle);
    Controller &ctrl = controller();
    int64_t endNowNs = 0;
    const bool outAllZero =
            s->rt.processBlock(buffer, frames, ctrl.snapshot(), s->coord, ctrl.clock(), endNowNs);
    gaokun::spkfx::tapEchoReference(echoReference(), gEchoTapBusy, s->rt.format(), s->rt.scale(),
                                    buffer, frames, outAllZero, endNowNs);
}

extern "C" __attribute__((visibility("default"))) gaokun::echoref::EchoReference *
playback_hook_echo_reference(void) {
    return &echoReference();
}

extern "C" __attribute__((visibility("default"))) uint32_t
playback_hook_latency_frames(void *handle) {
    if (handle == nullptr) return 0;
    return static_cast<const Stream *>(handle)->rt.reportedLatencyFrames();
}

extern "C" __attribute__((visibility("default"))) void playback_hook_close(void *handle) {
    if (handle == nullptr) return;
    controller().closeStream(static_cast<Stream *>(handle));
}

#ifdef GAOKUN_SPKFX_HOST_TEST
extern "C" {

void gaokun_spkfx_test_set_env(gaokun::spkfx::test::HostTestEnv *env) {
    gTestEnv.store(env, std::memory_order_release);
}

int gaokun_spkfx_test_dig_raised(void) {
    return controller().debugDigRaised();
}

int gaokun_spkfx_test_open_streams(void) {
    return controller().debugOpenStreams();
}

int gaokun_spkfx_test_ctrl_running(void) {
    return controller().debugCtrlRunning() ? 1 : 0;
}

int gaokun_spkfx_test_mixer_borrowed(void) {
    return controller().debugMixerBorrowed() ? 1 : 0;
}

int gaokun_spkfx_test_silence_skipped(void *handle) {
    if (handle == nullptr) return 0;
    return static_cast<Stream *>(handle)->coord.silenceSkipped.load(std::memory_order_relaxed) ? 1
                                                                                               : 0;
}

int gaokun_spkfx_test_rt_state(void *handle) {
    if (handle == nullptr) return -1;
    return static_cast<Stream *>(handle)->coord.rtState.load(std::memory_order_relaxed);
}

void gaokun_spkfx_test_wake_ctrl(void) {
    controller().debugWakeCtrl();
}

void gaokun_spkfx_test_set_poll_ms(int steadyMs, int fastMs) {
    gSteadyPollMs.store(steadyMs > 0 ? steadyMs : 1, std::memory_order_relaxed);
    gFastPollMs.store(fastMs > 0 ? fastMs : 1, std::memory_order_relaxed);
}

}  // extern "C"
#endif
