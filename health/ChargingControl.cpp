/*
 * vendor.lineage.health IChargingControl（gaokun3）。
 *
 * 仅声明LIMIT模式，对接LineageOS充电控制（ChargingControlController -> Limit）：
 *   - 重置时（禁用、修改设置及开机时）若getChargingLimit()的上限不是100，框架调用
 *     setChargingLimit({0, 100})；未声明BYPASS时Limit不随拔电重置；
 *   - 启用时框架按目标上限与回充余量（config_chargingControlBatteryRechargeMargin）
 *     调用setChargingLimit({min, max})，同样先经getChargingLimit()查重。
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
 *   - 解除（max>=100）：mode 1且未处于{95, 100}时改为{95, 100}，即电脑管家关闭智能充电时的阈值，
 *     并读回校验。mode 4是EC的默认值或Windows中的设置，只在长时间接通电源后才限充：HAL不改动它，
 *     以免框架开机时的解除改掉这些设置，代价是Android中关闭充电控制时它仍会生效；
 *   - 读取：mode 4按无上限报告（框架因此不会尝试解除它），end>=100时也返回{0, 100}，否则返回起止阈值。
 * EC约束：end!=0、start<=end<=100，且start==end不可靠（见驱动注释），因此强制start<end。驱动每次只改
 * 一侧，在start>end时把end改为start+1、在end<start时把start改为end-1，两者相等时原样发给EC，两个阈值
 * 因此按不会出现start==end的顺序先后写入（WriteThresholds）：设限时优先先写end，以免end被顶高；解除时
 * 优先先写start，若之后写end失败，残留的上限仍低于100，下次解除时补全。
 *
 * 进程启动时不探测EC节点（class hal可能早于vendor on boot的chown启动），每次调用按需开关节点，
 * 相同值跳过写入。
 */
#define LOG_TAG "gaokun3-health"

#include "ChargingControl.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <aidl/vendor/lineage/health/ChargingControlSupportedMode.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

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

// 解除上限时写入的阈值（原因见文件开头）。
constexpr int kNoLimitStart = 95;
constexpr int kNoLimitEnd = 100;

bool ReadInt(const std::string& path, int* out) {
    std::string s;
    if (!::android::base::ReadFileToString(path, &s, /*follow_symlinks=*/true)) {
        PLOG(ERROR) << "读 " << path << " 失败";
        return false;
    }
    s = ::android::base::Trim(s);
    if (!::android::base::ParseInt(s, out)) {
        LOG(ERROR) << path << " 的内容不是整数: '" << s << "'";
        return false;
    }
    return true;
}

bool WriteInt(const std::string& path, int v) {
    if (!::android::base::WriteStringToFile(std::to_string(v), path, /*follow_symlinks=*/true)) {
        // libbase在失败路径上会保留原始errno，且对sysfs节点尝试unlink无副作用。
        PLOG(ERROR) << "写 " << path << " = " << v << " 失败";
        return false;
    }
    return true;
}

// 写入起止阈值。start<end须由调用者保证，curStart、curEnd须为读到的当前值（写入顺序由它们决定）；与当前
// 值相同的一侧跳过。按startFirst的顺序写入，该顺序的第一步会使start==end时改用另一顺序：两种顺序同时出现
// 相等需要start==curEnd且end==curStart，与start<end、curStart<=curEnd矛盾。第一步写入后驱动可能已调整
// 另一侧，此时第二步照常写入。
bool WriteThresholds(int start, int end, int curStart, int curEnd, bool startFirst) {
    if (startFirst ? start == curEnd : end == curStart) startFirst = !startFirst;
    const std::string& firstPath = startFirst ? kStart : kEnd;
    const std::string& secondPath = startFirst ? kEnd : kStart;
    const int firstValue = startFirst ? start : end;
    const int secondValue = startFirst ? end : start;
    const bool writeFirst = (startFirst ? curStart : curEnd) != firstValue;
    if (writeFirst && !WriteInt(firstPath, firstValue)) return false;
    if ((writeFirst || (startFirst ? curEnd : curStart) != secondValue) &&
        !WriteInt(secondPath, secondValue)) {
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
    if (!WriteThresholds(kNoLimitStart, kNoLimitEnd, start, end, /*startFirst=*/true)) return false;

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

ndk::ScopedAStatus Unsupported() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus IllegalState() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
}

}  // namespace

ndk::ScopedAStatus ChargingControl::getChargingEnabled(bool* /* _aidl_return */) {
    return Unsupported();
}

ndk::ScopedAStatus ChargingControl::setChargingEnabled(bool /* enabled */) {
    return Unsupported();
}

ndk::ScopedAStatus ChargingControl::setChargingDeadline(int64_t /* deadline */) {
    return Unsupported();
}

ndk::ScopedAStatus ChargingControl::getChargingDeadline(int64_t* /* _aidl_return */) {
    return Unsupported();
}

ndk::ScopedAStatus ChargingControl::getSupportedMode(int* _aidl_return) {
    // 仅声明LIMIT：EC不支持即时停充（TOGGLE）及旁路供电（BYPASS），不声明BYPASS以便框架保留回充余量。
    *_aidl_return = static_cast<int>(ChargingControlSupportedMode::LIMIT);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ChargingControl::getChargingLimit(ChargingLimitInfo* _aidl_return) {
    std::lock_guard<std::mutex> lock(mLock);
    int delay = 0, start = 0, end = 0;
    if (!ReadInt(kDelay, &delay) || !ReadInt(kStart, &start) || !ReadInt(kEnd, &end)) {
        return IllegalState();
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

    // 框架reset时传入{0, 100}以解除充电上限。
    if (limit.max >= 100) {
        return ReleaseLimit() ? ndk::ScopedAStatus::ok() : IllegalState();
    }

    // EC要求end在[1, 100]、start<=end且start==end不可靠，钳位至end∈[1, 99]、start∈[0, end-1]。
    const int end = std::clamp(limit.max, 1, 99);
    const int start = std::clamp(limit.min, 0, end - 1);
    if (end != limit.max || start != limit.min) {
        LOG(WARNING) << "请求 {" << limit.min << ", " << limit.max << "} 超出 EC 能接受的范围，改为 {"
                     << start << ", " << end << "}";
    }

    int enabled = 0;
    if (!ReadInt(kEnable, &enabled)) return IllegalState();
    // 无法读取起止阈值时在任何写入之前返回：写入顺序取决于当前值，且先写smart_charge_delay=0会使旧阈值
    // 立即生效。无法读取smart_charge_delay时照常写入0。
    int curStart = -1, curEnd = -1, curDelay = -1;
    if (!ReadInt(kStart, &curStart) || !ReadInt(kEnd, &curEnd)) return IllegalState();
    ReadInt(kDelay, &curDelay);

    // smart_charge_delay=0对应NO_DELAY_MODE，插入电源后立即生效。
    if (curDelay != 0 && !WriteInt(kDelay, 0)) return IllegalState();
    if (!WriteThresholds(start, end, curStart, curEnd, /*startFirst=*/false)) return IllegalState();
    if (enabled != 1 && !WriteInt(kEnable, 1)) return IllegalState();

    // 读回校验：驱动可能调整单侧阈值，EC也可能拒绝写入。
    int gotStart = -1, gotEnd = -1, gotEnable = -1;
    if (!ReadInt(kStart, &gotStart) || !ReadInt(kEnd, &gotEnd) || !ReadInt(kEnable, &gotEnable) ||
        gotStart != start || gotEnd != end || gotEnable != 1) {
        LOG(ERROR) << "设充电上限后读回不一致：请求 {" << start << ", " << end << ", 使能 1}，读回 {"
                   << gotStart << ", " << gotEnd << ", 使能 " << gotEnable << "}";
        return IllegalState();
    }
    LOG(INFO) << "充电上限 = " << start << "–" << end << "%";
    return ndk::ScopedAStatus::ok();
}

binder_status_t ChargingControl::dump(int fd, const char** /* args */, uint32_t /* numArgs */) {
    std::lock_guard<std::mutex> lock(mLock);
    int s = -1, e = -1, en = -1, d = -1;
    ReadInt(kStart, &s);
    ReadInt(kEnd, &e);
    ReadInt(kEnable, &en);
    ReadInt(kDelay, &d);
    dprintf(fd, "gaokun3 charging control (EC smart charge), mode LIMIT\n");
    dprintf(fd, "  %s = %d\n", kEnable.c_str(), en);
    dprintf(fd, "  %s = %d\n", kStart.c_str(), s);
    dprintf(fd, "  %s = %d\n", kEnd.c_str(), e);
    dprintf(fd, "  %s = %d\n", kDelay.c_str(), d);
    return STATUS_OK;
}

}  // namespace aidl::vendor::lineage::health
