/*
 * vendor.lineage.health IChargingControl（gaokun3）。
 *
 * 声明LIMIT与DEADLINE两种模式，LineageOS充电控制（ChargingControlController）据此选择实现：
 *   - “限制”由Limit处理：重置时（禁用、修改设置及开机时）若getChargingLimit()的上限不是100，调用
 *     setChargingLimit({0, 100})；未声明BYPASS时Limit不随拔电重置。启用时按目标上限与回充余量
 *     （config_chargingControlBatteryRechargeMargin）调用setChargingLimit({min, max})，同样先经
 *     getChargingLimit()查重。
 *   - “自动”与“自定义时间表”由Deadline处理：已启用、已接通电源且有目标时间时调用
 *     setChargingDeadline(距目标时间的秒数)，目标时间变化时再次调用；禁用、拔电或重置时传入-1。
 *     Deadline只使用目标时间，不使用自定义时间表的开始时间，保持从接通电源时开始。
 * 必须声明DEADLINE：只声明LIMIT时，框架会把两种按时间的模式也交给Limit，而lineage-sdk的Limit
 * 没有实现这两种模式，基类直接抛出异常，system_server随之崩溃，且每次开机完成后重复崩溃。
 *
 * EC没有按截止时间充电的功能（smart_charge_delay是接通电源若干小时后才按阈值限充，与此相反），
 * DEADLINE由本进程实现：先把电量保持在宽1%的区间{L-1, L}，在截止时间前kReleaseLeadSeconds解除保持，
 * 以便在截止时间前充满。保持期间EC只在电量低于起始阈值时恢复充电，区间因此只宽1%：电量一旦低于L-1
 * 即充回L，保持并不减慢充电，只需预留从L充满的时间。L取kHoldLevel与开始保持时电量中的较高者：电量
 * 高于上限时EC会在接通电源的情况下放电，而过了目标时间框架会立即给出次日的截止时间，若一律保持在
 * kHoldLevel，刚充满的电池会被放电。已充满时不保持，按正常方式充电：{99, 100}会在电量每次低于99%时
 * 补充，解除后的{95, 100}则允许电量回落到95%。
 * 解除时间由唤醒定时器（CLOCK_BOOTTIME_ALARM，休眠中到时会唤醒设备）触发，定时器经EPOLLWAKEUP
 * 登记，处理完成前系统不会再次休眠（与AOSP health HAL的HealthLoop相同）。框架传入-1失败后不会
 * 再次调用，因此本进程写入过保持时，解除失败后自行重试，间隔从kRetrySeconds起逐次加倍。
 * EC在重启后保留阈值，保持若未解除会延续到Windows中：正常关机与重启时init先向服务发送SIGTERM，
 * 本进程收到后解除保持再退出；崩溃等其他原因退出时，由下一个实例在启动时读到保持区间后解除
 * （mode 1下宽1%、上限不低于kHoldLevel的区间；框架的LIMIT方式不会写入，见kHoldLevel，本进程中断的
 * 写入可能留下，解除它无害）。重新进入Android时框架也会先解除（Deadline传入-1，Limit在读到的上限不是
 * 100时传入{0, 100}）。
 *
 * EC只有一组阈值，两种方式以最后一次调用为准：setChargingLimit会取消待定的截止时间，
 * setChargingDeadline(-1)也会解除LIMIT方式写入的上限。框架切换模式时不会撤销上一种方式的设置，
 * 新模式的实现在重置时调用其中之一，旧设置随之清除。
 *
 * 未使用通用实现的原因：huawei-gaokun-battery驱动导出4个节点（起止阈值、
 * battery_adaptive_charge、smart_charge_delay），对应EC的两条命令：
 *   - 智能充电模式（起止阈值与smart_charge_delay）：smart_charge_delay=0为mode 1，接通电源即按阈值
 *     充电；非0为mode 4，接通电源超过该小时数后才按阈值限充。EC断电重置后为mode 4、72小时、
 *     {40, 70}；Windows的华为电脑管家开启“智能充电模式”时写入mode 4、{65, 70}，关闭时写入mode 1、
 *     {上限-5, 上限}，未设置上限时为{95, 100}。
 *   - battery_adaptive_charge：电脑管家称为“恢复充电标志”，只在智能充电模式的提示中点击“恢复充电”
 *     时写1，从不写0。EC不接受写入0（写入不报错，但读回仍为1），只有断电重置后为0，不能用来解除上限。
 * 本HAL的处理（EC在重启后保留设置，关机并断电后恢复默认）：
 *   - 设限：依次写入smart_charge_delay=0、起止阈值（顺序见下）与battery_adaptive_charge=1，并读回校验
 *     （写1沿用原实现：mode 1的阈值是否依赖该标志尚未实测，断电重置后它为0）；
 *   - 解除：mode 1且未处于{95, 100}时改为{95, 100}，即电脑管家关闭智能充电时的阈值，并读回校验。
 *     mode 4是EC的默认值或Windows中的设置，只在长时间接通电源后才限充：HAL不改动它，以免框架开机时的
 *     解除改掉这些设置，代价是Android中关闭充电控制时它仍会生效；
 *   - 读取：mode 4按无上限报告（框架因此不会尝试解除它），end>=100时也返回{0, 100}，否则返回起止阈值。
 * EC约束：end!=0、start<=end<=100，且start==end不可靠（见驱动注释），因此强制start<end。驱动每次只改
 * 一侧，在start>end时把end改为start+1、在end<start时把start改为end-1，两者相等时原样发给EC，两个阈值
 * 因此按不会出现start==end的顺序先后写入（WriteThresholds）：设限时优先先写end，以免end被顶高；解除时
 * 优先先写start，若之后写end失败，残留的上限仍低于100，下次解除时补全。
 *
 * class hal可能早于vendor on boot的chown启动，节点此时对system只读：进程启动时只检查一次残留的保持，
 * 之后每次调用按需开关节点，相同值跳过写入。
 */
#define LOG_TAG "gaokun3-health"

#include "ChargingControl.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <aidl/vendor/lineage/health/ChargingControlSupportedMode.h>

#include <signal.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace aidl::vendor::lineage::health {

namespace {

constexpr char kBatDir[] = "/sys/class/power_supply/gaokun-ec-battery/";

std::string Node(const char* name) {
    return std::string(kBatDir) + name;
}

const std::string kStart = Node("charge_control_start_threshold");
const std::string kEnd = Node("charge_control_end_threshold");
const std::string kEnable = Node("battery_adaptive_charge");
const std::string kDelay = Node("smart_charge_delay");
const std::string kCapacity = Node("capacity");

// 解除上限时写入的阈值（原因见文件开头）。
constexpr int kNoLimitStart = 95;
constexpr int kNoLimitEnd = 100;

// 截止时间方式保持的最低电量（原因见文件开头）。保持区间宽1%，而框架LIMIT方式的区间宽为回充余量
// （config_chargingControlBatteryRechargeMargin，默认10%；声明BYPASS时为1%），本HAL不声明BYPASS、
// 设备也未把余量改为1，因此LIMIT方式不会写入宽1%的区间，启动时据此识别残留的保持。
constexpr int kHoldLevel = 80;
// 截止时间前解除保持的提前量：从kHoldLevel充满所需时间（常用充电器下不超过约1小时40分钟）加余量。
constexpr int64_t kReleaseLeadSeconds = 2 * 60 * 60;
// 解除保持写入EC失败后的首次重试间隔与最长间隔。
constexpr int64_t kRetrySeconds = 60;
constexpr int64_t kMaxRetrySeconds = 60 * 60;
// 截止时间的上限，仅用于避免换算为纳秒时溢出。
constexpr int64_t kMaxDeadlineSeconds = 366LL * 24 * 60 * 60;
constexpr int64_t kNsPerSecond = 1000000000LL;

int64_t BoottimeNs() {
    timespec ts = {};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * kNsPerSecond + ts.tv_nsec;
}

bool ReadInt(const std::string& path, int* out) {
    std::string s;
    if (!::android::base::ReadFileToString(path, &s, /*follow_symlinks=*/true)) {
        PLOG(ERROR) << "Failed to read " << path;
        return false;
    }
    s = ::android::base::Trim(s);
    if (!::android::base::ParseInt(s, out)) {
        LOG(ERROR) << path << " does not contain an integer: '" << s << "'";
        return false;
    }
    return true;
}

// 不记录日志的读取：启动时的残留检查不把读取失败当作错误。
bool ReadIntQuiet(const std::string& path, int* out) {
    std::string s;
    return ::android::base::ReadFileToString(path, &s, /*follow_symlinks=*/true) &&
           ::android::base::ParseInt(::android::base::Trim(s), out);
}

bool WriteInt(const std::string& path, int v) {
    if (!::android::base::WriteStringToFile(std::to_string(v), path, /*follow_symlinks=*/true)) {
        // libbase在失败路径上会保留原始errno，且对sysfs节点尝试unlink无副作用。
        PLOG(ERROR) << "Failed to write " << v << " to " << path;
        return false;
    }
    return true;
}

// 写入起止阈值。start<end须由调用者保证，curStart、curEnd须为读到的当前值（写入顺序由它们决定）；与当前
// 值相同的一侧跳过。按startFirst的顺序写入，该顺序的第一步会使start==end时改用另一顺序：两种顺序同时出现
// 相等需要start==curEnd且end==curStart，与start<end、curStart<=curEnd矛盾。第一步写入后驱动可能已调整
// 另一侧，此时第二步照常写入。
template <typename Write>
bool WriteThresholds(int start, int end, int curStart, int curEnd, bool startFirst, Write&& write) {
    if (startFirst ? start == curEnd : end == curStart) startFirst = !startFirst;
    const std::string& firstPath = startFirst ? kStart : kEnd;
    const std::string& secondPath = startFirst ? kEnd : kStart;
    const int firstValue = startFirst ? start : end;
    const int secondValue = startFirst ? end : start;
    const bool writeFirst = (startFirst ? curStart : curEnd) != firstValue;
    if (writeFirst && !write(firstPath, firstValue)) return false;
    if ((writeFirst || (startFirst ? curEnd : curStart) != secondValue) &&
        !write(secondPath, secondValue)) {
        return false;
    }
    return true;
}

// 解除充电上限：mode 1下改为{kNoLimitStart, kNoLimitEnd}并读回校验，mode 4保持不变（见文件开头）。
// 无法读取smart_charge_delay时按mode 1处理；无法读取起止阈值时不写入，返回失败。调用者须持有mLock。
bool ReleaseLimit() {
    int delay = -1, start = -1, end = -1;
    if (ReadInt(kDelay, &delay) && delay != 0) return true;
    if (!ReadInt(kStart, &start) || !ReadInt(kEnd, &end)) return false;
    if (start == kNoLimitStart && end == kNoLimitEnd) return true;

    LOG(INFO) << "Releasing the charging limit (" << start << "-" << end << "% -> "
              << kNoLimitStart << "-" << kNoLimitEnd << "%)";
    if (!WriteThresholds(kNoLimitStart, kNoLimitEnd, start, end, /*startFirst=*/true, WriteInt)) {
        return false;
    }

    int gotStart = -1, gotEnd = -1;
    if (!ReadInt(kStart, &gotStart) || !ReadInt(kEnd, &gotEnd) || gotStart != kNoLimitStart ||
        gotEnd != kNoLimitEnd) {
        LOG(ERROR) << "Charging limit release read back does not match: requested {"
                   << kNoLimitStart << ", " << kNoLimitEnd << "}, read {" << gotStart << ", "
                   << gotEnd << "}";
        return false;
    }
    return true;
}

// 设置充电上限并读回校验，start<end须由调用者保证；尝试过写入时置*wrote（可为nullptr）。
// 调用者须持有mLock。
bool ApplyLimit(int start, int end, bool* wrote = nullptr) {
    int enabled = 0;
    if (!ReadInt(kEnable, &enabled)) return false;
    auto write = [wrote](const std::string& path, int v) {
        if (wrote != nullptr) *wrote = true;
        return WriteInt(path, v);
    };

    // 无法读取起止阈值时在任何写入之前返回：写入顺序取决于当前值，且先写smart_charge_delay=0会使旧阈值
    // 立即生效。无法读取smart_charge_delay时照常写入0。
    int curStart = -1, curEnd = -1, curDelay = -1;
    if (!ReadInt(kStart, &curStart) || !ReadInt(kEnd, &curEnd)) return false;
    ReadInt(kDelay, &curDelay);

    // smart_charge_delay=0对应NO_DELAY_MODE，插入电源后立即生效。
    if (curDelay != 0 && !write(kDelay, 0)) return false;
    if (!WriteThresholds(start, end, curStart, curEnd, /*startFirst=*/false, write)) return false;
    if (enabled != 1 && !write(kEnable, 1)) return false;

    // 读回校验：驱动可能调整单侧阈值，EC也可能拒绝写入。
    int gotStart = -1, gotEnd = -1, gotEnable = -1;
    if (!ReadInt(kStart, &gotStart) || !ReadInt(kEnd, &gotEnd) || !ReadInt(kEnable, &gotEnable) ||
        gotStart != start || gotEnd != end || gotEnable != 1) {
        LOG(ERROR) << "Charging limit read back does not match: requested {" << start << ", "
                   << end << ", enabled 1}, read {" << gotStart << ", " << gotEnd << ", enabled "
                   << gotEnable << "}";
        return false;
    }
    LOG(INFO) << "Charging limit set to " << start << "-" << end << "%";
    return true;
}

ndk::ScopedAStatus StatusOf(bool ok) {
    return ok ? ndk::ScopedAStatus::ok() : ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
}

ndk::ScopedAStatus Unsupported() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace

void ChargingControl::StartTimer() {
    mRetrySeconds = kRetrySeconds;

    // 上一个实例未经SIGTERM退出时，框架已无法调用本实例（它只在启动时获取一次binder），
    // 残留的保持只能在此解除。开机时节点可能尚未授权给system而写入失败，此时按本进程写入的保持处理：
    // 定时器就绪后重试，关机时也会解除。
    int d = -1, st = -1, e = -1;
    bool staleHold = false;
    if (ReadIntQuiet(kDelay, &d) && d == 0 && ReadIntQuiet(kStart, &st) &&
        ReadIntQuiet(kEnd, &e) && e - st == 1 && e >= kHoldLevel) {
        LOG(INFO) << "Releasing a charge hold left by a previous instance";
        staleHold = !ReleaseLimit();
    }
    mHoldSet = staleHold;
    mHoldLevel = staleHold ? e : -1;

    // CLOCK_BOOTTIME_ALARM需要CAP_WAKE_ALARM，EPOLLWAKEUP需要CAP_BLOCK_SUSPEND（缺少时内核静默忽略），
    // 两者由rc的capabilities授予。
    mTimerFd.reset(timerfd_create(CLOCK_BOOTTIME_ALARM, TFD_NONBLOCK | TFD_CLOEXEC));
    if (mTimerFd < 0) {
        PLOG(ERROR) << "timerfd_create(CLOCK_BOOTTIME_ALARM) failed, charging deadlines will be "
                       "ignored";
        return;
    }
    mEpollFd.reset(epoll_create1(EPOLL_CLOEXEC));
    epoll_event ev = {};
    ev.events = EPOLLIN | EPOLLWAKEUP;
    ev.data.fd = mTimerFd.get();
    if (mEpollFd < 0 || epoll_ctl(mEpollFd.get(), EPOLL_CTL_ADD, mTimerFd.get(), &ev) != 0) {
        PLOG(ERROR) << "Failed to set up epoll for the charging deadline timer, charging "
                       "deadlines will be ignored";
        mTimerFd.reset();
        mEpollFd.reset();
        return;
    }
    if (staleHold) {
        mReleaseNs = BoottimeNs() + kRetrySeconds * kNsPerSecond;
        ArmTimerLocked(mReleaseNs);
    }

    // SIGTERM经signalfd交给TimerLoop处理。屏蔽在最后一步进行，之前任何一步失败都保持默认处理；
    // 此时尚未创建其他线程，之后创建的线程继承屏蔽字。
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    mSignalFd.reset(signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC));
    epoll_event sev = {};
    sev.events = EPOLLIN;
    sev.data.fd = mSignalFd.get();
    if (mSignalFd < 0 || epoll_ctl(mEpollFd.get(), EPOLL_CTL_ADD, mSignalFd.get(), &sev) != 0) {
        PLOG(ERROR) << "Failed to set up SIGTERM handling, a charge hold will not be released on "
                       "shutdown";
        mSignalFd.reset();
    } else if (const int err = pthread_sigmask(SIG_BLOCK, &mask, nullptr); err != 0) {
        LOG(ERROR) << "pthread_sigmask failed: " << strerror(err)
                   << ", a charge hold will not be released on shutdown";
        mSignalFd.reset();
    }

    // 对象由main持有至进程结束，线程无需回收。
    std::thread([this] { TimerLoop(); }).detach();
}

void ChargingControl::TimerLoop() {
    while (true) {
        epoll_event ev;
        const int n = TEMP_FAILURE_RETRY(epoll_wait(mEpollFd.get(), &ev, 1, -1));
        std::lock_guard<std::mutex> lock(mLock);
        if (n < 0) {
            // 仅在文件描述符无效等编程错误时发生：先解除保持，避免电量停留在保持区间。
            PLOG(ERROR) << "epoll_wait failed on the charging deadline timer";
            CancelDeadlineLocked();
            ReleaseLimit();
            LOG(FATAL) << "Charging deadline timer stopped";
        }
        if (mSignalFd >= 0 && ev.data.fd == mSignalFd.get()) {
            // 关机或重启：解除保持后退出（持锁退出，binder线程不会再写入EC）。
            if (mHoldSet) {
                LOG(INFO) << "Terminating, releasing the charge hold";
                ReleaseLimit();
            }
            _exit(EXIT_SUCCESS);
        }
        // 非阻塞读取：等待锁期间定时器可能已被重设或取消，此时没有到期计数，读取返回EAGAIN。
        uint64_t expirations = 0;
        if (TEMP_FAILURE_RETRY(read(mTimerFd.get(), &expirations, sizeof(expirations))) < 0 &&
            errno != EAGAIN) {
            PLOG(ERROR) << "Failed to read the charging deadline timer";
        }
        if (mReleaseNs < 0 || BoottimeNs() < mReleaseNs) continue;

        LOG(INFO) << "Releasing the charge hold for the charging deadline";
        ReleaseHoldLocked();
    }
}

bool ChargingControl::ArmTimerLocked(int64_t atNs) {
    itimerspec spec = {};
    spec.it_value.tv_sec = atNs / kNsPerSecond;
    spec.it_value.tv_nsec = atNs % kNsPerSecond;
    if (timerfd_settime(mTimerFd.get(), TFD_TIMER_ABSTIME, &spec, nullptr) != 0) {
        PLOG(ERROR) << "Failed to arm the charging deadline timer";
        return false;
    }
    return true;
}

void ChargingControl::CancelDeadlineLocked() {
    if (mTimerFd >= 0) {
        const itimerspec disarm = {};
        if (timerfd_settime(mTimerFd.get(), 0, &disarm, nullptr) != 0) {
            PLOG(ERROR) << "Failed to disarm the charging deadline timer";
        }
    }
    mDeadlineNs = -1;
    mReleaseNs = -1;
}

// 解除截止时间方式的保持（同时解除LIMIT方式写入的上限）。调用者须持有mLock，且已取消或不再需要原定时。
// 失败且本进程写入过保持时设定重试，由TimerLoop执行。没有写入过保持时不重试：开机、插拔电源时
// 框架都会传入-1，节点持续无法访问时不应反复唤醒设备。截止时间之前的解除按固定间隔重试，
// 以免推迟解除；其余情形间隔逐次加倍。
bool ChargingControl::ReleaseHoldLocked() {
    if (ReleaseLimit()) {
        mHoldSet = false;
        mReleaseNs = -1;
        mRetrySeconds = kRetrySeconds;
        return true;
    }
    if (mHoldSet && mTimerFd >= 0) {
        const int64_t now = BoottimeNs();
        if (mDeadlineNs >= 0 && now < mDeadlineNs) {
            mReleaseNs = now + kRetrySeconds * kNsPerSecond;
        } else {
            mReleaseNs = now + mRetrySeconds * kNsPerSecond;
            mRetrySeconds = std::min(mRetrySeconds * 2, kMaxRetrySeconds);
        }
        ArmTimerLocked(mReleaseNs);
    }
    return false;
}

ndk::ScopedAStatus ChargingControl::getChargingEnabled(bool* /* _aidl_return */) {
    return Unsupported();
}

ndk::ScopedAStatus ChargingControl::setChargingEnabled(bool /* enabled */) {
    return Unsupported();
}

ndk::ScopedAStatus ChargingControl::setChargingDeadline(int64_t deadline) {
    std::lock_guard<std::mutex> lock(mLock);
    CancelDeadlineLocked();

    // 框架在禁用、拔电或重置时传入-1。
    if (deadline <= 0) {
        return StatusOf(ReleaseHoldLocked());
    }

    const int64_t now = BoottimeNs();
    const int64_t seconds = std::min(deadline, kMaxDeadlineSeconds);
    const int64_t holdSeconds = seconds - kReleaseLeadSeconds;
    if (holdSeconds <= 0 || mTimerFd < 0) {
        if (mTimerFd < 0) {
            // 无法按时解除保持，按正常方式充电，原因已在StartTimer中记录。
            LOG(WARNING) << "No charging deadline timer, charging normally";
        } else {
            LOG(INFO) << "Charging deadline in " << seconds << " s leaves no time to hold, "
                      << "charging normally";
        }
        mDeadlineNs = now + seconds * kNsPerSecond;
        return StatusOf(ReleaseHoldLocked());
    }

    // 保持在kHoldLevel与当前电量中的较高者（原因见文件开头）。无法读取电量时按正常方式充电，
    // 返回错误让框架在下次电量变化时重试。
    int capacity = -1;
    if (!ReadInt(kCapacity, &capacity)) {
        ReleaseHoldLocked();
        return StatusOf(false);
    }
    const int level = std::clamp(capacity, kHoldLevel, 100);
    if (level >= 100) {
        LOG(INFO) << "Battery is full, charging normally until the deadline in " << seconds << " s";
        mDeadlineNs = now + seconds * kNsPerSecond;
        return StatusOf(ReleaseHoldLocked());
    }

    // 先设定时器再写EC：定时器设定失败时不写入保持。
    const int64_t releaseNs = now + holdSeconds * kNsPerSecond;
    if (!ArmTimerLocked(releaseNs)) {
        ReleaseHoldLocked();
        return StatusOf(false);
    }
    mReleaseNs = releaseNs;
    // 写入失败时可能已写入一部分，dump按本次的区间显示待重试的解除。
    mHoldLevel = level;
    bool wrote = false;
    if (!ApplyLimit(level - 1, level, &wrote)) {
        // 可能已写入一部分阈值，按已写入保持处理并解除；返回错误让框架在下次电量变化时重试。
        mHoldSet = mHoldSet || wrote;
        CancelDeadlineLocked();
        ReleaseHoldLocked();
        return StatusOf(false);
    }
    mHoldSet = true;
    mRetrySeconds = kRetrySeconds;
    mDeadlineNs = now + seconds * kNsPerSecond;
    LOG(INFO) << "Holding charge at " << level - 1 << "-" << level << "% for " << holdSeconds
              << " s, charging deadline in " << seconds << " s";
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ChargingControl::getChargingDeadline(int64_t* _aidl_return) {
    std::lock_guard<std::mutex> lock(mLock);
    if (mDeadlineNs < 0) {
        *_aidl_return = -1;
    } else {
        *_aidl_return = std::max<int64_t>(0, (mDeadlineNs - BoottimeNs()) / kNsPerSecond);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ChargingControl::getSupportedMode(int* _aidl_return) {
    // 不声明TOGGLE与BYPASS：EC不支持即时停充，也不支持旁路供电；不声明BYPASS以便框架保留回充余量。
    // DEADLINE必须声明，原因见文件开头。
    *_aidl_return = static_cast<int>(ChargingControlSupportedMode::LIMIT) |
                    static_cast<int>(ChargingControlSupportedMode::DEADLINE);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ChargingControl::getChargingLimit(ChargingLimitInfo* _aidl_return) {
    std::lock_guard<std::mutex> lock(mLock);
    int delay = 0, start = 0, end = 0;
    if (!ReadInt(kDelay, &delay) || !ReadInt(kStart, &start) || !ReadInt(kEnd, &end)) {
        return StatusOf(false);
    }
    // mode 4由EC或Windows设置，HAL不改动，与end>=100一样按无上限报告（见文件开头）。
    if (delay != 0 || end >= 100) {
        _aidl_return->min = 0;
        _aidl_return->max = 100;
        return ndk::ScopedAStatus::ok();
    }
    _aidl_return->min = start;
    _aidl_return->max = end;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ChargingControl::setChargingLimit(const ChargingLimitInfo& limit) {
    std::lock_guard<std::mutex> lock(mLock);
    // LIMIT方式接管EC阈值：此后的上限由框架维护，关机时不解除。
    CancelDeadlineLocked();
    mHoldSet = false;

    // 框架reset时传入{0, 100}以解除充电上限。
    if (limit.max >= 100) {
        return StatusOf(ReleaseLimit());
    }

    // EC要求end在[1, 100]、start<=end且start==end不可靠，钳位至end∈[1, 99]、start∈[0, end-1]。
    const int end = std::clamp(limit.max, 1, 99);
    const int start = std::clamp(limit.min, 0, end - 1);
    if (end != limit.max || start != limit.min) {
        LOG(WARNING) << "Requested limit {" << limit.min << ", " << limit.max
                     << "} is outside the range the EC accepts, using {" << start << ", " << end
                     << "}";
    }
    return StatusOf(ApplyLimit(start, end));
}

binder_status_t ChargingControl::dump(int fd, const char** /* args */, uint32_t /* numArgs */) {
    std::lock_guard<std::mutex> lock(mLock);
    int s = -1, e = -1, en = -1, d = -1;
    ReadInt(kStart, &s);
    ReadInt(kEnd, &e);
    ReadInt(kEnable, &en);
    ReadInt(kDelay, &d);
    const int64_t now = BoottimeNs();
    dprintf(fd, "gaokun3 charging control (EC smart charge), modes LIMIT | DEADLINE\n");
    dprintf(fd, "  %s = %d\n", kEnable.c_str(), en);
    dprintf(fd, "  %s = %d\n", kStart.c_str(), s);
    dprintf(fd, "  %s = %d\n", kEnd.c_str(), e);
    dprintf(fd, "  %s = %d\n", kDelay.c_str(), d);
    dprintf(fd, "  deadline timer: %s\n", mTimerFd >= 0 ? "wake alarm" : "unavailable");
    if (mDeadlineNs < 0) {
        dprintf(fd, "  deadline: none\n");
    } else {
        dprintf(fd, "  deadline: in %" PRId64 " s\n", (mDeadlineNs - now) / kNsPerSecond);
    }
    if (mReleaseNs < 0) {
        dprintf(fd, "  hold release: none\n");
    } else {
        dprintf(fd, "  hold release: in %" PRId64 " s (hold %d-%d%%)\n",
                (mReleaseNs - now) / kNsPerSecond, mHoldLevel - 1, mHoldLevel);
    }
    return STATUS_OK;
}

}  // namespace aidl::vendor::lineage::health
