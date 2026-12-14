/*
 * 经Boot Loader Interface变量与外层启动管理器交互（说明见Bli.h）。
 *
 * 外层在每次开机时写入易失变量LoaderEntrySelected（这次启动的条目ID）、LoaderEntries（全部条目ID）与LoaderFeatures
 * （支持的功能位）。外层没有导出LoaderEntrySelected时（不支持BLI，或efivarfs不可用），这里的功能全部隐藏，
 * 只导出当前的LoaderEntryDefault，启动Android不受影响。
 *
 * 回到Android的重启：重启（关机钩子--gk3-shutdown）时只在必须交给gk3boot的情况下把LoaderEntryOneShot写成
 * LoaderEntrySelected的值：misc里有待执行的BCB（init在关机之前为recovery、bootloader、sideload、fastboot写好），
 * 当前槽还没有标记为启动成功（OTA的新槽正在验证），或下次开机要启动另一槽（OTA装好了等着启动）。其余的重启与
 * 关机后再开机都进外层的默认项（用户12-13：每次都回Android，外层的默认项就失去意义了）。
 * 还在验证的开机（扣了tries的新槽、第一级的试启动）由gk3boot在开机一开始写同样的值，开机过程中崩溃时外层仍回到
 * gk3boot；开机完成时BliDropOneShotIfSelf删掉它（下一次重启仍必须交给gk3boot时保留），之后的普通重启进外层的默认项。
 * 删除与关机钩子在misc的flock下串行（LockMiscForOneShot）。
 * 旧布局迁移后的第一个会话里，systemd-boot记下的LoaderEntrySelected是gk3boot-android-<x>.conf，开机完成时的迁移清理
 * 把它删了，外层下次开机认不得这个ID、会进默认项。这时BliSelfRemovedIf记下gk3-android.conf在LoaderEntries里的ID，
 * 回到Android的三处（关机钩子、开机完成时保留的OneShot、default_android）都改用它（AndroidId）。关机钩子是另一个
 * 进程，所以这个ID还导出为android属性。
 *
 * Parts的请求：Parts写sys.gaokun3.bootreq，rc按字面值转写到vendor.gaokun3.bootentry.request并置ring=1，
 * 请求线程处理后写ack=<请求>:<ok|error:原因>:<pid>-<序号>。重启由Parts执行，这里只写变量。
 *   menu             LoaderConfigTimeoutOneShot=menu-force（下次开机显示外层的菜单、不倒计时）；需要功能位1
 *   oneshot_<i>      LoaderEntryOneShot=entry.<i>（只启动一次）；需要功能位3；Android有待办时拒绝
 *   default_<i>      LoaderEntryDefault=entry.<i>；需要功能位2
 *   default_android  LoaderEntryDefault=LoaderEntrySelected的值（迁移清理删掉了它时为BliSelfRemovedIf记下的gk3-android的ID）；需要功能位2
 *   default_clear    删除LoaderEntryDefault，默认项由外层自己的配置决定；需要功能位2
 * 错误原因：no-bli、feature、index、android-pending、efivars、unknown-request。
 * Android有待办：BCB的command非空（恢复出厂、进recovery等），或当前槽还没有标记为启动成功（OTA的新槽正在验证），
 * 这时去别的系统会打断它。
 *
 * Copyright 2026 The gaokun-android contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "Bli.h"

#include <ctype.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <ios>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

#include <gk3core.h>

#include "EfiVars.h"
#include "Gk3Boot.h"

namespace gaokun3 {
namespace {

using android::base::GetProperty;
using android::base::SetProperty;
using android::base::StartsWith;

constexpr char kOutPrefix[] = "vendor.gaokun3.bootentry.";
constexpr char kAndroidProp[] = "vendor.gaokun3.bootentry.android";
constexpr char kReqProp[] = "vendor.gaokun3.bootentry.request";
constexpr char kRingProp[] = "vendor.gaokun3.bootentry.ring";
constexpr size_t kPropMax = 91;     // PROP_VALUE_MAX - 1
constexpr size_t kMaxEntries = 16;  // 与rc里oneshot_<i>、default_<i>的触发器数目相同
// LoaderFeatures的功能位（systemd的EFI_LOADER_FEATURE_*，Visor相同）
constexpr uint64_t kFeatMenu = 1u << 1;     // CONFIG_TIMEOUT_ONE_SHOT
constexpr uint64_t kFeatDefault = 1u << 2;  // ENTRY_DEFAULT
constexpr uint64_t kFeatOneShot = 1u << 3;  // ENTRY_ONESHOT

void Out(const std::string& key, const std::string& value) {
    std::string v = value.substr(0, kPropMax);
    if (!SetProperty(kOutPrefix + key, v)) LOG(WARNING) << "bli: setprop " << kOutPrefix << key << "=" << v << " failed";
}

struct State {
    bool started = false;
    bool ready = false;    // 启动时的读取与导出已完成
    bool efivars = false;  // efivarfs已挂载
    bool bli = false;      // 读到了LoaderEntrySelected
    std::u16string self;
    std::u16string android;  // 迁移清理删掉了self指的条目时为gk3-android的ID（BliSelfRemovedIf），否则为空
    uint64_t features = 0;
    std::vector<std::u16string> entries;  // 导出的条目（按原顺序，最多16个，跳过超过91字节的ID）
    bool listed_ok = false;               // 读到了LoaderEntries
    std::vector<std::string> listed;      // LoaderEntries的全部ID（转小写，不受导出上限限制）
    std::string error;
};

// 变量的读写与default属性都在这把锁下进行（请求线程与开机完成线程）。
std::mutex& Mu() {
    static std::mutex m;
    return m;
}
std::condition_variable& Ready() {
    static std::condition_variable cv;
    return cv;
}
State& St() {
    static State s;
    return s;
}

std::string Utf8(const std::u16string& s) {
    return efivars::ToUtf8(s);
}

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return s;
}

// 外层的条目ID不分大小写（systemd-boot读入时转小写）。
bool SameId(const std::u16string& a, const std::u16string& b) {
    return Lower(Utf8(a)) == Lower(Utf8(b));
}

// 回到Android时写进变量的条目ID。
const std::u16string& AndroidId(const State& s) {
    return s.android.empty() ? s.self : s.android;
}

// 导出default与default_index：LoaderEntryDefault的值，不存在为空；它在entry.*里的序号，不在为-1。
void ExportDefault(const State& s) {
    std::u16string d;
    const bool have = s.efivars && efivars::ReadString("LoaderEntryDefault", &d);
    int index = -1;
    for (size_t i = 0; have && s.bli && i < s.entries.size(); i++) {
        if (SameId(s.entries[i], d)) {
            index = static_cast<int>(i);
            break;
        }
    }
    Out("default", have ? Utf8(d) : "");
    Out("default_index", std::to_string(index));
}

void Init() {
    std::lock_guard<std::mutex> g(Mu());
    State& s = St();
    s.efivars = efivars::Mounted();
    if (!s.efivars) {
        LOG(ERROR) << "bli: efivarfs is not mounted at " << kEfiVarsDir
                   << "; the boot manager options are unavailable (Android itself boots normally)";
        s.error = "efivars";
    } else {
        s.bli = efivars::ReadString("LoaderEntrySelected", &s.self);
        if (!efivars::ReadU64("LoaderFeatures", &s.features)) s.features = 0;
        std::vector<std::u16string> all;
        if (s.bli && efivars::ReadStringList("LoaderEntries", &all)) {
            s.listed_ok = true;
            for (const auto& id : all) s.listed.push_back(Lower(Utf8(id)));
            for (const auto& id : all) {
                if (s.entries.size() >= kMaxEntries) break;
                if (Utf8(id).size() > kPropMax) {
                    LOG(WARNING) << "bli: skipping a boot entry whose id is longer than " << kPropMax
                                 << " bytes: " << Utf8(id);
                    continue;
                }
                s.entries.push_back(id);
            }
        }
        // HAL在同一次开机里重启过：开机完成线程不再运行（done已在），迁移清理时记下的gk3-android的ID从属性取回
        const std::string android = GetProperty(kAndroidProp, "");
        if (s.bli && !android.empty()) {
            s.android = efivars::FromAscii(android);
            LOG(INFO) << "bli: returning to Android uses " << android << " (recorded earlier in this boot)";
        }
        if (s.bli)
            LOG(INFO) << "bli: LoaderEntrySelected=" << Utf8(s.self) << " LoaderFeatures=0x" << std::hex << s.features
                      << std::dec << " entries=" << all.size() << " (exported " << s.entries.size() << ")";
        else
            LOG(WARNING) << "bli: the boot manager did not set LoaderEntrySelected (no Boot Loader Interface); "
                         << "the boot manager options are unavailable";
    }
    Out("self", s.bli ? Utf8(s.self) : "");
    Out("entries", std::to_string(s.entries.size()));
    for (size_t i = 0; i < s.entries.size(); i++) Out("entry." + std::to_string(i), Utf8(s.entries[i]));
    Out("menu_ok", s.bli && (s.features & kFeatMenu) ? "1" : "0");
    Out("oneshot_ok", s.bli && (s.features & kFeatOneShot) ? "1" : "0");
    Out("default_ok", s.bli && (s.features & kFeatDefault) ? "1" : "0");
    ExportDefault(s);
    if (!s.error.empty()) Out("error", s.error);
    Out("bli", s.bli ? "1" : "0");  // 最后写：读到它就说明上面的属性都已导出
    s.ready = true;
    Ready().notify_all();
}

// 等启动时的读取完成，返回持有Mu()的锁。
std::unique_lock<std::mutex> LockReady() {
    std::unique_lock<std::mutex> lk(Mu());
    Ready().wait(lk, [] { return St().ready || !St().started; });
    return lk;
}

// "0"–"15"，不带前导零。
bool ParseIndex(const std::string& s, size_t* i) {
    if (s.empty() || s.size() > 2 || (s.size() == 2 && s[0] == '0')) return false;
    if (!std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    *i = static_cast<size_t>(std::stoul(s));
    return *i < kMaxEntries;
}

// Android有待办时返回true并给出原因（BCB的command非空，或当前槽未标记启动成功）。读不了misc时同样按有待办处理。
bool AndroidPending(std::string* why) {
    uint8_t head[GK3_MISC_INIT_HEAD_SIZE];
    std::string err;
    if (!ReadMiscHead(head, sizeof(head), &err)) {
        *why = "cannot read misc (" + err + ")";
        return true;
    }
    if (head[GK3_MISC_BCB_OFF + GK3_BCB_COMMAND_OFF] != 0) {
        *why = "a bootloader message is waiting in misc";
        return true;
    }
    const uint8_t* bc = head + GK3_MISC_BCAB_OFF;
    if (gk3_bcab_validate(bc) != GK3_OK) {
        *why = "the bootloader_control block in misc is invalid";
        return true;
    }
    const std::string suffix = GetProperty("ro.boot.slot_suffix", "");
    if (suffix != "_a" && suffix != "_b") {
        *why = "the current slot is unknown";
        return true;
    }
    gk3_slot_info si;
    gk3_bcab_get_slot(bc, suffix == "_a" ? 0 : 1, &si);
    if (!si.successful) {
        *why = "slot " + suffix + " is not marked successful yet (an update is being verified)";
        return true;
    }
    return false;
}

// 重启之后必须交给gk3boot的情况：AndroidPending，或下次开机gk3boot要启动的不是当前槽（OTA装好了、新槽等着启动；
// 按第二级自己的选槽规则gk3_select_slot算，在拷贝上算，不写misc）。读不了misc时同样按需要处理。
bool RebootNeedsAndroid(std::string* why) {
    if (AndroidPending(why)) return true;
    uint8_t head[GK3_MISC_INIT_HEAD_SIZE];
    std::string err;
    if (!ReadMiscHead(head, sizeof(head), &err)) {
        *why = "cannot read misc (" + err + ")";
        return true;
    }
    const unsigned cur = GetProperty("ro.boot.slot_suffix", "") == "_b" ? 1 : 0;
    uint8_t bc[32];
    memcpy(bc, head + GK3_MISC_BCAB_OFF, sizeof(bc));
    gk3_sel sel;
    gk3_select_slot(bc, cur, GK3_MERGE_NONE, &sel);
    if (sel.kind != GK3_SEL_BOOT || sel.slot != cur) {
        *why = sel.kind == GK3_SEL_BOOT ? std::string("the next boot starts slot _") + (sel.slot ? "b" : "a") +
                                              " (an update is waiting)"
                                        : "gk3boot has to choose a slot at the next boot";
        return true;
    }
    return false;
}

std::string Handle(const std::string& req) {
    enum Kind { kMenu, kOneShot, kDefault, kDefaultAndroid, kDefaultClear } k;
    size_t index = 0;
    if (req == "menu") k = kMenu;
    else if (req == "default_android") k = kDefaultAndroid;
    else if (req == "default_clear") k = kDefaultClear;
    else if (StartsWith(req, "oneshot_") && ParseIndex(req.substr(8), &index)) k = kOneShot;
    else if (StartsWith(req, "default_") && ParseIndex(req.substr(8), &index)) k = kDefault;
    else return "error:unknown-request";

    auto lk = LockReady();
    State& s = St();
    if (!s.bli) return "error:no-bli";
    const uint64_t need = k == kMenu ? kFeatMenu : k == kOneShot ? kFeatOneShot : kFeatDefault;
    if (!(s.features & need)) return "error:feature";
    if ((k == kOneShot || k == kDefault) && index >= s.entries.size()) return "error:index";
    if (k == kOneShot) {
        std::string why;
        if (AndroidPending(&why)) {
            LOG(WARNING) << "bli: not leaving Android once: " << why;
            return "error:android-pending";
        }
    }
    bool ok = false;
    switch (k) {
        case kMenu:
            ok = efivars::WriteString("LoaderConfigTimeoutOneShot", efivars::FromAscii("menu-force"));
            break;
        case kOneShot:
            ok = efivars::WriteString("LoaderEntryOneShot", s.entries[index]);
            break;
        case kDefault:
            ok = efivars::WriteString("LoaderEntryDefault", s.entries[index]);
            break;
        case kDefaultAndroid:
            ok = efivars::WriteString("LoaderEntryDefault", AndroidId(s));
            break;
        case kDefaultClear:
            ok = efivars::Delete("LoaderEntryDefault");
            break;
    }
    if (k == kDefault || k == kDefaultAndroid || k == kDefaultClear) ExportDefault(s);
    return ok ? "ok" : "error:efivars";
}

void Thread() {
    Init();
    unsigned n = 0;
    for (;;) {
        android::base::WaitForProperty(kRingProp, "1");
        SetProperty(kRingProp, "0");
        const std::string req = GetProperty(kReqProp, "");
        const std::string res = Handle(req);
        LOG(INFO) << "bli: request " << req << ": " << res;
        Out("ack", req + ":" + res + ":" + std::to_string(getpid()) + "-" + std::to_string(++n));
    }
}

}  // namespace

void StartBli() {
    {
        std::lock_guard<std::mutex> g(Mu());
        St().started = true;
    }
    std::thread(Thread).detach();
}

std::string BliError() {
    auto lk = LockReady();
    return St().error;
}

void BliSelfRemovedIf(const std::function<bool(const std::string&)>& pred) {
    auto lk = LockReady();
    State& s = St();
    if (!s.bli || !pred(Lower(Utf8(s.self)))) return;
    for (const auto& id : s.entries) {
        const std::string l = Lower(Utf8(id));
        if (l != "gk3-android.conf" && l != "gk3-android") continue;  // systemd-boot与Visor给的ID
        s.android = id;
        Out("android", Utf8(id));
        LOG(INFO) << "bli: the entry of this boot (" << Utf8(s.self)
                  << ") belonged to the old boot layout and is gone; returning to Android uses " << Utf8(id);
        return;
    }
    LOG(WARNING) << "bli: the entry of this boot (" << Utf8(s.self)
                 << ") belonged to the old boot layout and is gone, but the boot manager lists no gk3-android entry";
}

std::string BliDropOneShotIfSelf() {
    auto lk = LockReady();
    State& s = St();
    if (!s.efivars || !s.bli) return "";
    // 与关机钩子互斥：钩子看到值已在就保留并退出，这之后再删掉的话，这次必须交给gk3boot的重启就进了外层的默认项
    const android::base::unique_fd ml = LockMiscForOneShot();
    std::u16string o;
    if (!efivars::ReadString("LoaderEntryOneShot", &o)) return "";
    if (!SameId(o, s.self)) {
        LOG(INFO) << "bli: boot completed; LoaderEntryOneShot=" << Utf8(o) << " is for another entry, keeping it";
        return "";
    }
    // 这时下一次重启仍必须交给gk3boot（关机已开始、init写好了BCB，或开机完成前装好了OTA）：保留，同关机钩子；
    // 迁移清理刚删掉了它指的条目时改写成gk3-android
    std::string why;
    if (RebootNeedsAndroid(&why)) {
        if (SameId(o, AndroidId(s))) {
            LOG(INFO) << "bli: boot completed, but " << why << "; keeping LoaderEntryOneShot=" << Utf8(o);
            return "";
        }
        if (efivars::WriteString("LoaderEntryOneShot", AndroidId(s))) {
            LOG(INFO) << "bli: boot completed, but " << why << "; LoaderEntryOneShot " << Utf8(o) << " -> "
                      << Utf8(AndroidId(s));
            return "";
        }
        LOG(ERROR) << "bli: boot completed, but " << why << "; LoaderEntryOneShot=" << Utf8(o)
                   << " could not be rewritten";
        return "efivars";
    }
    // gk3boot写下的（这次开机还在验证），开机已经完成：之后的普通重启进外层的默认项
    if (efivars::Delete("LoaderEntryOneShot")) {
        LOG(INFO) << "bli: boot completed; deleted LoaderEntryOneShot=" << Utf8(o)
                  << ", a reboot now starts the boot manager's default";
        return "";
    }
    LOG(ERROR) << "bli: boot completed, but LoaderEntryOneShot=" << Utf8(o) << " could not be deleted";
    return "efivars";
}

std::string BliDropDefaultIf(const std::function<bool(const std::string&)>& old,
                             const std::function<bool(const std::string&)>& gone) {
    auto lk = LockReady();
    State& s = St();
    std::u16string d;
    if (!s.efivars || !efivars::ReadString("LoaderEntryDefault", &d)) return "";
    const std::string id = Lower(Utf8(d));
    if (!old(id)) return "";
    if (s.listed_ok && std::find(s.listed.begin(), s.listed.end(), id) != s.listed.end() && !gone(id)) {
        LOG(INFO) << "bli: LoaderEntryDefault=" << id
                  << " looks like an entry of the old boot layout, but the boot manager still lists it; keeping it";
        return "";
    }
    LOG(INFO) << "bli: LoaderEntryDefault=" << id << " names an entry of the old boot layout; deleting it";
    const bool ok = efivars::Delete("LoaderEntryDefault");
    ExportDefault(s);
    return ok ? "" : "efivars";
}

int ShutdownMain() {
    alarm(5);  // 超时5秒强制退出，避免阻塞init关机流程
    // init不把sys.powerctl的值写进属性区（system/core/init/property_service.cpp的PropertySet只通知主线程），这里读到的
    // 总是空串。经框架关机或重启时ShutdownThread先写sys.shutdown.requested：重启为"1"加原因，关机为"0"加原因；直接
    // 设置sys.powerctl的（adb reboot、reboot命令）没有这个属性，按重启处理。这个属性记的是框架的第一个请求：关机进行
    // 中又来了重启请求（ShutdownThread的请求字段是静态的，init只执行第一个sys.powerctl）这类少见的竞争下，它可能与
    // init最终执行的不同，影响只是这一次重启进外层的默认项，或多写一次OneShot。
    const std::string req = GetProperty("sys.shutdown.requested", "");
    if (StartsWith(req, "0")) {
        LOG(INFO) << "bli: sys.shutdown.requested=" << req
                  << ": power off; the next power-on starts the boot manager's default";
        return 0;
    }
    std::string why;
    if (!RebootNeedsAndroid(&why)) {
        LOG(INFO) << "bli: reboot (sys.shutdown.requested=" << req
                  << "): nothing in Android is waiting; the boot manager starts its default";
        return 0;
    }
    if (!efivars::Mounted()) {
        LOG(WARNING) << "bli: reboot: " << why << ", but efivarfs is not mounted; the boot manager starts its default";
        return 0;
    }
    // 与开机完成线程的BliDropOneShotIfSelf互斥（见那里）；alarm(5)照样兜底
    const android::base::unique_fd ml = LockMiscForOneShot();
    std::u16string self, oneshot;
    uint64_t features = 0;
    if (!efivars::ReadString("LoaderEntrySelected", &self) || self.empty() ||
        !efivars::ReadU64("LoaderFeatures", &features) || !(features & kFeatOneShot)) {
        LOG(INFO) << "bli: reboot: " << why << ", but the boot manager does not take LoaderEntryOneShot";
        return 0;
    }
    if (efivars::ReadString("LoaderEntryOneShot", &oneshot)) {
        LOG(INFO) << "bli: reboot: " << why << "; LoaderEntryOneShot=" << Utf8(oneshot) << " is already set, keeping it";
        return 0;
    }
    const std::string android = GetProperty(kAndroidProp, "");  // 见文件头：迁移清理删掉了self指的条目
    const std::u16string target = android.empty() ? self : efivars::FromAscii(android);
    if (efivars::WriteString("LoaderEntryOneShot", target))
        LOG(INFO) << "bli: reboot: " << why << "; LoaderEntryOneShot=" << Utf8(target)
                  << ", the reboot returns to Android";
    else
        LOG(ERROR) << "bli: reboot: " << why << ", but LoaderEntryOneShot could not be written; the boot manager starts "
                   << "its default";
    return 0;
}

}  // namespace gaokun3
