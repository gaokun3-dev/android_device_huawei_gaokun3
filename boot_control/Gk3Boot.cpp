/*
 * gk3boot（统一启动入口）的Android侧：开机完成时维护misc里的GK3记录与ESP上gk3boot的文件。
 * 设计见gk3boot仓库README.md。
 *
 * 本逻辑作为boot_control HAL的后台线程运行，复用HAL已具备的ESP挂载与misc读写权限（hal_bootctl_default）。
 *
 * ESP上的gk3boot：EFI/gk3boot/gk3boot.efi是第一级（固定路径，由安装器写入，从旧布局迁移时由OTA的postinstall写入），
 * EFI/gk3boot/<版本>/是版本目录（第二级gk3boot.efi与执行端fastboot.img），EFI/gk3boot/current是指针文件（已知可用的
 * 版本），EFI/gk3boot/trial是OTA的postinstall写的登记文件。第一级把登记采纳进GK3记录的第二级版本块，按记录试启动
 * 新版本并扣减次数；第二级把加载它的第一级与版本目录经cmdline交给Android（ro.boot.gk3boot.s1、.dir、.trial）。
 *
 * 开机完成线程（Worker）：rc把sys.boot_completed=1中转为vendor.gaokun3.boot.done=1（HAL无权读取boot_status_prop），
 * 每次开机只做一次；HAL重启时vendor.gaokun3.bootentry.done已有值则跳过。
 *   1. 读改写misc+8KiB的GK3记录（记录无效时只读，不创建记录）：
 *      a. 版本块（Decide）：经第一级试启动的版本走到了开机完成，且版本与槽都与登记相符时提交为当前版本；不符时作废
 *         （标为失败，trial_ver保留）；不经第一级或不是试启动时不动进行中的试启动。之后若没有进行中的试启动、经第一级、
 *         不是试启动、加载的目录又不是当前版本，就接管为当前版本（记录丢了版本块，第一级按指针文件或目录扫描找到的
 *         版本已证明可用）。失败的trial_ver留在记录里，直到第一级采纳下一份登记，其间第一级的目录扫描不选它；它的
 *         版本目录在2c里删除，采纳下一份登记之后扫描就认不出它了。
 *      b. 清零boot_streak，取出未通知的事件并标为已通知，只把需要提醒用户的事件交给Parts。
 *      写入后按字节读回并重新校验CRC。
 *   2. 记录无需写入或已写成功时整理ESP（EspWork）。先只读挂载算出变更，确有变更才读写挂载（vfat读写挂载即会置脏位，
 *      正常开机对ESP零写入）：
 *      a. 指针文件与当前版本不同时改写；
 *      b. 已被第一级采纳、且已没有进行中试启动的登记文件删除；
 *      c. 经第一级、加载的就是当前版本时：先清理旧布局（MigrationCleanup，只做一次），再回收版本目录（Reclaim）；
 *         其余情形只删除失败的试启动版本的目录（DropFailedTrial），记录里的FAILED保留。
 *      每一步都可重入：任何一步失败就停下，下次开机按ESP的现状继续。
 *   3. 导出vendor.gaokun3.bootentry.*供Parts使用，最后写done。
 *
 * Copyright 2026 The gaokun-android contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "Gk3Boot.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <android-base/unique_fd.h>

#include <gk3core.h>

#include "Bli.h"
#include "EspSlot.h"

namespace gaokun3 {
namespace {

using android::base::EndsWith;
using android::base::GetProperty;
using android::base::SetProperty;
using android::base::StartsWith;

constexpr char kTrigger[] = "vendor.gaokun3.boot.done";
constexpr char kOutPrefix[] = "vendor.gaokun3.bootentry.";
constexpr char kMiscDev[] = "/dev/block/by-name/misc";
constexpr char kAndroidEntry[] = "gk3-android.conf";
constexpr size_t kPropMax = 91;  // PROP_VALUE_MAX - 1

void Out(const char* key, const std::string& value) {
    std::string v = value.substr(0, kPropMax);
    if (!SetProperty(std::string(kOutPrefix) + key, v))
        LOG(WARNING) << "gk3boot: setprop " << kOutPrefix << key << "=" << v << " failed";
}

void AddError(std::string* all, const std::string& e) {
    if (!e.empty()) *all += (all->empty() ? "" : "; ") + e;
}

// misc分区GK3记录操作

// O_DIRECT要求缓冲区、偏移与长度按逻辑块对齐；按4096字节对齐可同时满足512与4096块大小。
constexpr uint32_t kBlk = 4096;

int BlkRead(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    int fd = *static_cast<int*>(ctx);
    ssize_t n = static_cast<ssize_t>(count) * kBlk;
    return TEMP_FAILURE_RETRY(pread(fd, buf, n, static_cast<off_t>(lba * kBlk))) == n ? 0 : -1;
}
int BlkWrite(void* ctx, uint64_t lba, uint32_t count, const void* buf) {
    int fd = *static_cast<int*>(ctx);
    ssize_t n = static_cast<ssize_t>(count) * kBlk;
    return TEMP_FAILURE_RETRY(pwrite(fd, buf, n, static_cast<off_t>(lba * kBlk))) == n ? 0 : -1;
}
int BlkFlush(void* ctx) {
    return fsync(*static_cast<int*>(ctx)) == 0 ? 0 : -1;
}

// 导出到notify属性、交给Parts（BootEntryNotifier）提醒用户的事件，及其在属性里的名字。Parts目前只认fallback，
// 另外三个只出现在它的logcat里，不发通知。
// 其余事件只记入logcat：wipe_failed/refused_merging/bootloop/noslot已在执行端屏幕展示；recovery_loop在有执行端时
// 同样展示；bcb_dropped为迁移丢弃的无效旧请求或未识别命令；migrated/bcb_ignored只是记录；10–13是停用的双系统事件。
const char* NotifyName(uint16_t code) {
    switch (code) {
        case GK3_EV_FALLBACK:
            return "fallback";          // 选中的槽无法启动，回落到另一槽
        case GK3_EV_BOOT_CORRUPT:
            return "boot_corrupt";      // boot_x内容损坏，标为不可启动后换槽
        case GK3_EV_S2_TRIAL_FAILED:
            return "gk3boot_rollback";  // gk3boot的新版本试启动失败，改用当前版本
        case GK3_EV_S2_FALLBACK:
            return "gk3boot_fallback";  // 第一级没有按记录直接加载第二级（记录缺版本信息或当前版本无法加载）
        default:
            return nullptr;
    }
}

// 串行化同进程内对misc的读写（开机完成线程与请求线程）。
std::mutex& MiscMu() {
    static std::mutex m;
    return m;
}

// 打开misc（O_DIRECT），备好块设备回调与对齐的暂存区。
struct Misc {
    android::base::unique_fd fd;
    int raw = -1;
    gk3_blk dev{};
    std::unique_ptr<void, decltype(&free)> scratch{nullptr, &free};

    bool Open(int flags, std::string* err) {
        fd.reset(TEMP_FAILURE_RETRY(open(kMiscDev, flags | O_DIRECT | O_CLOEXEC)));
        if (fd < 0) {
            *err = std::string("open misc: ") + strerror(errno);
            return false;
        }
        off_t size = lseek(fd.get(), 0, SEEK_END);
        if (size < static_cast<off_t>(GK3_MISC_GK3_OFF + GK3_REC_SIZE)) {
            *err = "misc too small";
            return false;
        }
        raw = fd.get();
        dev = {&raw, kBlk, static_cast<uint64_t>(size) / kBlk, BlkRead, BlkWrite, BlkFlush};
        void* p = nullptr;
        if (posix_memalign(&p, kBlk, 2 * kBlk) != 0) {
            *err = "posix_memalign failed";
            return false;
        }
        scratch.reset(p);
        return true;
    }
};

// 读改写misc+8KiB的GK3记录：仅当edit返回true时封签写入并读回校验CRC；
// 若记录无效则置*valid=false且不写入（不代第二级创建记录）。返回false表示I/O错误。
bool RecRmw(const std::function<bool(uint8_t*)>& edit, bool* valid, std::string* err) {
    std::lock_guard<std::mutex> g(MiscMu());
    *valid = false;
    Misc m;
    if (!m.Open(O_RDWR, err)) return false;
    gk3_blk& dev = m.dev;
    void* scratch = m.scratch.get();

    uint8_t rec[GK3_REC_SIZE];
    gk3_err e = gk3_blk_read_bytes(&dev, 0, dev.num_blocks, GK3_MISC_GK3_OFF, rec, sizeof(rec), scratch, 2 * kBlk);
    if (e != GK3_OK) {
        *err = std::string("read GK3 record: ") + gk3_strerror(e);
        return false;
    }
    if (gk3_rec_validate(rec) != GK3_OK) {
        // 无有效记录（第二级尚未在动作模式下运行过、记录损坏或格式更新，由第二级处理），保持只读。
        LOG(INFO) << "gk3boot: no valid GK3 record at misc+8KiB (" << gk3_strerror(gk3_rec_validate(rec)) << ")";
        return true;
    }
    *valid = true;
    if (!edit(rec)) return true;  // 无变更时不执行写入
    gk3_rec_seal(rec);
    e = gk3_blk_write_bytes_verify(&dev, 0, dev.num_blocks, GK3_MISC_GK3_OFF, rec, sizeof(rec), scratch, 2 * kBlk);
    if (e != GK3_OK) {
        *err = std::string("write GK3 record: ") + gk3_strerror(e);
        return false;
    }
    // 按字节读回并重新校验CRC，确认写入内容完整有效。
    uint8_t back[GK3_REC_SIZE];
    e = gk3_blk_read_bytes(&dev, 0, dev.num_blocks, GK3_MISC_GK3_OFF, back, sizeof(back), scratch, 2 * kBlk);
    if (e != GK3_OK || gk3_rec_validate(back) != GK3_OK || memcmp(back, rec, sizeof(rec)) != 0) {
        *err = "GK3 record read-back mismatch";
        return false;
    }
    return true;
}

// 本次开机的输入（第二级经cmdline交给Android的键）。
struct BootInfo {
    std::string dir;    // ro.boot.gk3boot.dir：加载的版本目录名
    bool via_s1 = false;  // ro.boot.gk3boot.s1非空：经第一级启动
    bool trial = false;   // ro.boot.gk3boot.trial=1：这次是试启动版本
    int slot = -1;        // ro.boot.slot_suffix：0=_a、1=_b，其他为-1
};

BootInfo ReadBootInfo() {
    BootInfo bi;
    bi.dir = GetProperty("ro.boot.gk3boot.dir", "");
    bi.via_s1 = !GetProperty("ro.boot.gk3boot.s1", "").empty();
    bi.trial = GetProperty("ro.boot.gk3boot.trial", "") == "1";
    const std::string suffix = GetProperty("ro.boot.slot_suffix", "");
    bi.slot = suffix == "_a" ? 0 : suffix == "_b" ? 1 : -1;
    return bi;
}

std::string SlotName(int s) {
    return s == 0 ? "_a" : s == 1 ? "_b" : s == GK3_S2_SLOT_ANY ? "any" : "?";
}

void SetVer(char out[64], const std::string& v) {
    memset(out, 0, 64);
    memcpy(out, v.data(), std::min<size_t>(v.size(), GK3_S2_VER_MAX));
}

// 版本块的判定。rec为有效记录；返回true表示改了rec（需写回）。
bool Decide(uint8_t* rec, const BootInfo& bi) {
    gk3_s2rec b;
    gk3_rec_s2_get(rec, &b);
    if (!b.present) b.trial_slot = GK3_S2_SLOT_ANY;  // 接管时新建的块：没有试启动
    bool changed = false;
    // 先处理试启动：只看经第一级的试启动开机
    if (b.trial_state == GK3_S2T_PENDING && bi.via_s1 && bi.trial) {
        const bool slot_ok = b.trial_slot == GK3_S2_SLOT_ANY || (bi.slot >= 0 && b.trial_slot == bi.slot);
        if (gk3_s2_ver_eq(bi.dir.c_str(), b.trial_ver) && slot_ok) {
            LOG(INFO) << "gk3boot: trial version " << b.trial_ver << " reached boot completion on slot "
                      << SlotName(bi.slot) << "; committing it as the current version (was '" << b.cur_ver << "')";
            SetVer(b.cur_ver, bi.dir);
            b.trial_state = GK3_S2T_NONE;
            b.trial_left = 0;
            b.trial_slot = GK3_S2_SLOT_ANY;
            memset(b.trial_ver, 0, sizeof(b.trial_ver));
            gk3_rec_s2_put(rec, &b);
        } else {
            LOG(WARNING) << "gk3boot: this trial boot does not match the registration (loaded " << bi.dir << " on slot "
                         << SlotName(bi.slot) << ", registered " << b.trial_ver << " for slot " << SlotName(b.trial_slot)
                         << "); marking the trial failed";
            gk3_s1_trial_failed(rec, GK3_S2F_VOIDED);
            gk3_rec_s2_get(rec, &b);
        }
        changed = true;
    }
    // 再处理当前版本：接管
    if (b.trial_state != GK3_S2T_PENDING && bi.via_s1 && !bi.trial && gk3_s2_ver_ok(bi.dir.c_str()) &&
        !gk3_s2_ver_eq(bi.dir.c_str(), b.cur_ver)) {
        LOG(INFO) << "gk3boot: booted " << bi.dir << " through the first stage, but the record's current version is '"
                  << b.cur_ver << "'; taking " << bi.dir << " over as the current version";
        SetVer(b.cur_ver, bi.dir);
        gk3_rec_s2_put(rec, &b);
        changed = true;
    }
    return changed;
}

struct RecResult {
    bool ok = false;                       // 读（需要时还有写）都成功
    bool valid = false;                    // misc中是否存在有效的GK3记录
    int streak = -1;                       // 清零前的boot_streak值
    std::vector<std::string> notify;       // 未通知且需提醒的事件名（去重，按旧到新）
    gk3_s2rec s2{};                        // 判定之后的版本块
    std::string error;
};

RecResult UpdateRecord(const BootInfo& bi) {
    RecResult r;
    uint32_t upto = 0;
    bool pending = false, decided = false;
    r.ok = RecRmw(
            [&](uint8_t* rec) {
                decided = Decide(rec, bi);
                gk3_rec_s2_get(rec, &r.s2);
                // 判定之后再取事件：作废时追加的事件这次开机就交给Parts。
                r.streak = gk3_rec_boot_streak(rec);
                gk3_event ev[GK3_EV_N];
                uint32_t n = std::min<uint32_t>(gk3_rec_events(rec, ev, GK3_EV_N), GK3_EV_N);
                for (uint32_t i = 0; i < n; i++) {
                    if (ev[i].flags & GK3_EVF_NOTIFIED) continue;
                    pending = true;
                    upto = std::max(upto, ev[i].seq);
                    LOG(INFO) << "gk3boot: event seq=" << ev[i].seq << " "
                              << gk3_ev_name(static_cast<gk3_ev_code>(ev[i].code)) << " slot=" << unsigned(ev[i].slot)
                              << " aux=" << ev[i].aux;
                    const char* name = NotifyName(ev[i].code);
                    if (name && std::find(r.notify.begin(), r.notify.end(), name) == r.notify.end())
                        r.notify.push_back(name);
                }
                if (!decided && r.streak == 0 && !pending) return false;  // 正常开机无变更时不写入
                gk3_rec_set_boot_streak(rec, 0);
                if (pending) gk3_rec_events_mark_notified(rec, upto);
                return true;
            },
            &r.valid, &r.error);
    if (r.ok && r.valid && (decided || r.streak != 0 || pending))
        LOG(INFO) << "gk3boot: GK3 record updated: boot_streak " << r.streak << " -> 0"
                  << (pending ? ", events up to seq " + std::to_string(upto) + " marked notified" : "")
                  << (decided ? ", version block changed" : "") << " (written, read back OK)";
    if (!r.valid) r.notify.clear();
    return r;
}

// ESP上的文件

std::string EntriesDir() { return std::string(kEspRoot) + "/loader/entries"; }
std::string Gk3Dir() { return std::string(kEspRoot) + "/EFI/gk3boot"; }

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return s;
}

std::vector<std::string> ListDir(const std::string& path) {
    std::vector<std::string> names;
    std::unique_ptr<DIR, decltype(&closedir)> d(opendir(path.c_str()), &closedir);
    if (!d) return names;
    while (struct dirent* de = readdir(d.get())) {
        std::string n = de->d_name;
        if (n != "." && n != "..") names.push_back(n);
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool IsDir(const std::string& path) {
    struct stat st;
    return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool Exists(const std::string& path) {
    struct stat st;
    return lstat(path.c_str(), &st) == 0;
}

// BLS条目里某个键的值：第一行以"<key>"加空白开头的行，去掉CR与首尾空白（与postinstall的
// sed -n 's/^<key>[[:space:]][[:space:]]*//p' | head -1 | tr -d '\r'加去掉行尾空白相同）。没有这一行时返回false。
bool EntryValue(const std::string& content, const std::string& key, std::string* value) {
    for (std::string line : android::base::Split(content, "\n")) {
        line.erase(std::remove(line.begin(), line.end(), '\r'), line.end());
        if (line.size() <= key.size() || line.compare(0, key.size(), key) != 0) continue;
        if (line[key.size()] != ' ' && line[key.size()] != '\t') continue;
        *value = android::base::Trim(line.substr(key.size()));
        return true;
    }
    return false;
}

// BLS条目的一行按外层的读法拆成键与值（systemd-boot的line_get_key_value、Visor的bls_field）：去掉首尾的空格与Tab，键是
// 第一个空格或Tab之前的部分，值是其后跳过空格与Tab的部分。空行、#开头的行与没有值的行返回false，外层也不读它们。
bool BlsKeyValue(const std::string& line, std::string* key, std::string* value) {
    auto blank = [](char c) { return c == ' ' || c == '\t'; };
    size_t a = 0, b = line.size();
    while (a < b && blank(line[a])) a++;
    while (b > a && blank(line[b - 1])) b--;
    if (a == b || line[a] == '#') return false;
    size_t k = a;
    while (k < b && !blank(line[k])) k++;
    if (k == b) return false;
    size_t v = k;
    while (v < b && blank(line[v])) v++;
    *key = line.substr(a, k - a);
    *value = line.substr(v, b - v);
    return true;
}

// gk3-android.conf能经第一级启动Android（postinstall的android_entry_ok与此相同）。迁移清理删掉旧条目之后，外层只能经它
// 启动Android，所以按外层读条目的方式核对：以LF分行、去掉行尾的一个CR，各行按BlsKeyValue取键与值，要求
//   - 有title行：Visor丢弃没有title的条目；
//   - 至少有一个efi行，且每个efi行都指向/EFI/gk3boot/gk3boot.efi（反斜杠按斜杠算、不分大小写）：同一个键出现多次时，
//     systemd-boot用最后一个，Visor用第一个；
//   - 没有linux、uki行：systemd-boot见到linux行就改按它加载，Visor有linux行时只用它，uki行算作efi行；
//   - 没有devicetree、initrd行：两个外层启动条目之前都先装入devicetree行所指的DTB（Secure Boot关闭时，本机须关闭），装不上
//     （文件不存在、读不出或外层认为它不可用）就不启动这个条目；Visor还按initrd行在LINUX_EFI_INITRD_MEDIA上装LoadFile2，
//     所指文件读得到（不为空）时，第二级因这条路径上已有LoadFile2而不交接（systemd-boot对efi条目不读initrd）。DTB与initrd
//     都由第二级提供，这两行在本条目上没有用处；
//   - architecture行都是aa64（不分大小写），否则两个外层都丢弃这个条目；
//   - 文件里没有NUL，去掉行尾的CR之后行内没有CR，也没有整行加了双引号的行：外层读到NUL就停下；systemd-boot把CR当作换行，
//     Visor丢掉CR之后的部分；Visor去掉整行两端的双引号之后照常读这一行，systemd-boot不读。没有这三种情形时，两个外层读到的
//     行与这里相同。
// 空的、写到一半的（postinstall或安装器写入时断电）与被改过的条目由此都不算。
bool AndroidEntryUsable() {
    std::string content;
    if (!android::base::ReadFileToString(EntriesDir() + "/" + kAndroidEntry, &content)) return false;
    if (content.find('\0') != std::string::npos) return false;
    bool title = false;
    int efi = 0;
    for (std::string line : android::base::Split(content, "\n")) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find('\r') != std::string::npos) return false;
        std::string key, value;
        if (!BlsKeyValue(line, &key, &value)) continue;
        if (key[0] == '"' && value.back() == '"') return false;
        if (key == "title") {
            title = true;
        } else if (key == "efi") {
            std::replace(value.begin(), value.end(), '\\', '/');
            if (strcasecmp(value.c_str(), "/EFI/gk3boot/gk3boot.efi") != 0) return false;
            efi++;
        } else if (key == "linux" || key == "uki" || key == "devicetree" || key == "initrd" ||
                   (key == "architecture" && strcasecmp(value.c_str(), "aa64") != 0)) {
            return false;
        }
    }
    return title && efi > 0;
}

bool IsHex32(const std::string& s) {
    if (s.size() != 32) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// 直连条目的文件名<32位小写十六进制>-android-<a|b>.conf（suffix=".conf"）或.conf.disabled。
bool DirectName(const std::string& n, const std::string& suffix, std::string* mid, char* slot) {
    if (n.size() != 32 + 9 + 1 + suffix.size() || !IsHex32(n.substr(0, 32))) return false;
    if (n.compare(32, 9, "-android-") != 0 || (n[41] != 'a' && n[41] != 'b') || n.compare(42, std::string::npos, suffix))
        return false;
    *mid = n.substr(0, 32);
    *slot = n[41];
    return true;
}

// 安装器写的救援条目：某个options行含gk3.squash=/gaokun3/rescue.squashfs，其后是空白或行尾（与postinstall的
// grep -qE '^options[[:space:]].*gk3\.squash=/gaokun3/rescue\.squashfs([[:space:]]|$)'相同）。
bool RescueOptions(const std::string& content) {
    static const std::string kSquash = "gk3.squash=/gaokun3/rescue.squashfs";
    for (std::string line : android::base::Split(content, "\n")) {
        if (line.size() < 8 || line.compare(0, 7, "options") != 0 || (line[7] != ' ' && line[7] != '\t')) continue;
        for (size_t at = line.find(kSquash, 8); at != std::string::npos; at = line.find(kSquash, at + 1)) {
            size_t end = at + kSquash.size();
            if (end == line.size() || isspace(static_cast<unsigned char>(line[end]))) return true;
        }
    }
    return false;
}

// 两遍执行：先只读挂载算出变更（dry=true），确有变更时再读写挂载执行。
struct Pass {
    bool dry = true;
    bool changed = false;
};

// 写小文件：经<path>.new与fsync后rename，尽量缩小vfat上文件内容截断窗口。
bool WriteFileAtomic(Pass* p, const std::string& path, const std::string& data) {
    p->changed = true;
    if (p->dry) return true;
    const std::string tmp = path + ".new";
    {
        android::base::unique_fd fd(
                TEMP_FAILURE_RETRY(open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)));
        if (fd < 0 || !android::base::WriteFully(fd.get(), data.data(), data.size()) || fsync(fd.get()) != 0) {
            PLOG(ERROR) << "gk3boot: write " << tmp;
            unlink(tmp.c_str());
            return false;
        }
    }
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        PLOG(ERROR) << "gk3boot: rename " << tmp << " -> " << path;
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool RemoveFile(Pass* p, const std::string& path) {
    p->changed = true;
    if (p->dry) return true;
    if (unlink(path.c_str()) != 0 && errno != ENOENT) {
        PLOG(ERROR) << "gk3boot: unlink " << path;
        return false;
    }
    LOG(INFO) << "gk3boot: removed " << path.substr(strlen(kEspRoot));
    return true;
}

bool RemoveTree(const std::string& path) {
    std::unique_ptr<DIR, decltype(&closedir)> d(opendir(path.c_str()), &closedir);
    if (!d) return unlink(path.c_str()) == 0;
    bool ok = true;
    while (struct dirent* de = readdir(d.get())) {
        std::string n = de->d_name;
        if (n == "." || n == "..") continue;
        std::string p = path + "/" + n;
        if (IsDir(p)) {
            ok = RemoveTree(p) && ok;
        } else if (unlink(p.c_str()) != 0) {
            PLOG(WARNING) << "gk3boot: unlink " << p;
            ok = false;
        }
    }
    d.reset();
    if (rmdir(path.c_str()) != 0) {
        PLOG(WARNING) << "gk3boot: rmdir " << path;
        return false;
    }
    return ok;
}

bool RemoveDir(Pass* p, const std::string& path) {
    p->changed = true;
    if (p->dry) return true;
    if (!RemoveTree(path)) return false;
    LOG(INFO) << "gk3boot: removed " << path.substr(strlen(kEspRoot)) << "/";
    return true;
}

// a. 指针文件EFI/gk3boot/current：一行版本串加LF；内容与当前版本不同时改写（结尾LF可有可无）。
bool SyncPointer(Pass* p, const std::string& cur) {
    const std::string path = Gk3Dir() + "/current";
    std::string have;
    if (android::base::ReadFileToString(path, &have) && (have == cur || have == cur + "\n")) return true;
    if (!p->dry) LOG(INFO) << "gk3boot: pointer file EFI/gk3boot/current -> " << cur;
    return WriteFileAtomic(p, path, cur + "\n");
}

// 登记文件EFI/gk3boot/trial（解析规则在libgk3core）。
struct TrialFile {
    bool present = false;  // 文件存在
    bool valid = false;    // 解析成功
    gk3_s2req req{};
};

TrialFile ReadTrialFile() {
    TrialFile t;
    std::string buf;
    if (!android::base::ReadFileToString(Gk3Dir() + "/trial", &buf)) return t;
    t.present = true;
    t.valid = gk3_s2req_parse(reinterpret_cast<const uint8_t*>(buf.data()), buf.size(), &t.req) == GK3_OK;
    return t;
}

// 旧布局的条目：入口条目、暂存条目、上一版条目与执行端条目（只认我们以前写的名字）。
bool OldGk3Entry(const std::string& n) {
    return fnmatch("gk3boot-android-[ab]*.conf", n.c_str(), 0) == 0 ||
           fnmatch("gk3boot-android-[ab].conf.staged", n.c_str(), 0) == 0 ||
           fnmatch("gk3prev-android-[ab]*.conf", n.c_str(), 0) == 0 || n == "gk3boot-tools.conf";
}

// 迁移清理要删的条目（文件名）：旧的入口、暂存、上一版与执行端条目，直连条目，救援与recovery条目。名字像直连条目而
// linux行被改过的条目视为用户的，保留。
std::set<std::string> OldEntries(bool log) {
    std::set<std::string> doomed;
    for (const auto& n : ListDir(EntriesDir())) {
        std::string mid;
        char slot;
        if (OldGk3Entry(n) || DirectName(n, ".conf.disabled", &mid, &slot)) {
            doomed.insert(n);
            continue;
        }
        const bool direct = DirectName(n, ".conf", &mid, &slot);
        if (!direct) {
            mid = n.size() > 32 ? n.substr(0, 32) : "";
            if (!IsHex32(mid)) continue;
        }
        const bool rescue = n == mid + "-rescue.conf" || n == mid + "-rescue-b.conf";
        const bool recovery = n == mid + "-recovery-a.conf" || n == mid + "-recovery-b.conf";
        if (!direct && !rescue && !recovery) continue;
        std::string content, kernel;
        if (!android::base::ReadFileToString(EntriesDir() + "/" + n, &content)) continue;
        EntryValue(content, "linux", &kernel);
        if (direct) {
            if (kernel == "/" + mid + "/android/slot_" + slot + "/Image") {
                doomed.insert(n);
            } else if (log) {
                LOG(WARNING) << "gk3boot: keeping " << n << ": its linux line '" << kernel
                             << "' was changed by the user";
            }
        } else if (StartsWith(kernel, "/" + mid + "/android/") && (recovery || RescueOptions(content))) {
            doomed.insert(n);
        }
    }
    return doomed;
}

// 删除条目之后仍在的.conf是否引用了ESP上的某个目录（esp_dir形如"/<mid>/android/"、"/EFI/gk3boot/<ver>/"）：文件里任何
// 地方出现这个路径都算，不按键解析。外层取哪一行各不相同（同一个键出现多次时systemd-boot用最后一个efi或linux行，Visor用
// 第一个、uki行算作efi行；systemd-boot还把CR当作换行、去掉值两端的引号），多算只会多保留一个目录。反斜杠按斜杠算、连续的
// 斜杠算一个（systemd-boot的convert_efi_path：路径写成\<mid>\android\slot_a\Image或//EFI//gk3boot//<ver>//gk3boot.efi
// 也能启动，OldEntries把前一种直连条目当作用户改过的保留下来，它用的目录也要留着），"/./"算一个斜杠，不带开头的斜杠也算
// （systemd-boot与Visor都按ESP的根目录打开相对路径），不分大小写（vfat）。判断与安装器的gk3w_entry_refs_path相同。
bool Referenced(const std::set<std::string>& doomed, const std::string& esp_dir) {
    // 不带开头的斜杠比：相对路径也认，以斜杠开头的照样包含在内
    const std::string needle = Lower(esp_dir.size() > 1 && esp_dir[0] == '/' ? esp_dir.substr(1) : esp_dir);
    for (const auto& n : ListDir(EntriesDir())) {
        if (!EndsWith(n, ".conf") || doomed.count(n)) continue;
        std::string content;
        if (!android::base::ReadFileToString(EntriesDir() + "/" + n, &content)) continue;
        // 单遍规整（同安装器的gk3w_entry_refs_path）：反斜杠换成斜杠，连续的斜杠只留一个，"/./"只留一个斜杠
        std::string norm;
        norm.reserve(content.size());
        for (char ch : content) {
            if (ch == '\\') ch = '/';
            if (ch == '/' && !norm.empty() && norm.back() == '/') continue;
            if (ch == '/' && norm.size() >= 2 && norm.back() == '.' && norm[norm.size() - 2] == '/') {
                norm.pop_back();
                continue;
            }
            norm.push_back(ch);
        }
        if (Lower(norm).find(needle) != std::string::npos) return true;
    }
    return false;
}

// 迁移清理最先做的一步：删去loader.conf里我们写的default行（去掉首尾空白后等于"default *-android-<x>.conf"），
// 其余字节（含换行风格）不变。先删default行再删旧条目：中途断电时默认项是排在最前的0gk3条目，仍经第一级。
bool StripDefaultLine(Pass* p) {
    const std::string path = std::string(kEspRoot) + "/loader/loader.conf";
    std::string have;
    if (!android::base::ReadFileToString(path, &have)) {
        if (errno == ENOENT) return true;  // 没有loader.conf（全新安装的Visor盘）
        PLOG(ERROR) << "gk3boot: read loader/loader.conf";
        return false;  // 读不了就不往下删条目：default行还在时先删条目，断电后default会命中直连条目
    }
    std::string out;
    bool dropped = false;
    for (size_t pos = 0; pos < have.size();) {
        size_t nl = have.find('\n', pos);
        size_t end = nl == std::string::npos ? have.size() : nl + 1;
        const std::string line = have.substr(pos, end - pos);
        const std::string t = android::base::Trim(line);
        if (t == "default *-android-a.conf" || t == "default *-android-b.conf") {
            dropped = true;
            if (!p->dry) LOG(INFO) << "gk3boot: removing '" << t << "' from loader/loader.conf";
        } else {
            out += line;
        }
        pos = end;
    }
    if (!dropped) return true;
    return WriteFileAtomic(p, path, out);
}

// 迁移清理（只在经第一级、加载的就是当前版本、且gk3-android.conf能经第一级启动时，见AndroidEntryUsable）。按顺序：
//   1. loader.conf里我们的default行；
//   2. 旧的入口、暂存、上一版与执行端条目；
//   3. 直连条目（linux行恰为/<mid>/android/slot_<x>/Image；改过的保留）与改名为.disabled的直连条目；
//   4. 救援与recovery条目（linux行在/<mid>/android/下）；
//   5. ESP上的内核副本与救援系统/<mid>/android/、/<mid>/rescue/（仍被留下的条目引用的保留），/<mid>/空了再删。
// 每一步之后gk3-android.conf都在，断电不影响启动。*doomed返回第2–4步要删的条目（回收版本目录时不再算它们的引用）。
bool MigrationCleanup(Pass* p, std::set<std::string>* doomed) {
    if (!StripDefaultLine(p)) return false;
    *doomed = OldEntries(!p->dry);
    for (const auto& n : *doomed)
        if (!RemoveFile(p, EntriesDir() + "/" + n)) return false;
    for (const auto& mid : ListDir(kEspRoot)) {
        const std::string top = std::string(kEspRoot) + "/" + mid;
        if (!IsHex32(mid) || !IsDir(top)) continue;
        bool removed = false;
        for (const char* sub : {"android", "rescue"}) {
            const std::string d = top + "/" + sub;
            if (!IsDir(d)) continue;
            if (Referenced(*doomed, "/" + mid + "/" + sub + "/")) {
                if (!p->dry) LOG(WARNING) << "gk3boot: keeping /" << mid << "/" << sub << "/: an entry still uses it";
                continue;
            }
            if (!RemoveDir(p, d)) return false;
            removed = true;
        }
        // 删过其中的目录之后空了，这个目录随之删掉（不空时rmdir失败，留着）。
        if (removed && !p->dry && rmdir(top.c_str()) == 0) LOG(INFO) << "gk3boot: removed /" << mid << "/";
    }
    return true;
}

// 指针文件里的版本，读法与第一级相同：去掉最后一个LF，须合版本串规则；没有或不合规时返回空串。
std::string PointerVersion() {
    std::string have;
    if (!android::base::ReadFileToString(Gk3Dir() + "/current", &have)) return "";
    if (!have.empty() && have.back() == '\n') have.pop_back();
    const std::string v = have.c_str();
    return gk3_s2_ver_ok(v.c_str()) ? v : "";
}

// 失败的试启动版本的目录离开ESP，记录里的FAILED照旧保留、不改记录。第一级的目录扫描只按记录跳过最近一个失败的版本，
// 采纳下一份登记时它就被覆盖；目录若还留在ESP上，下一次试启动再失败、记录里又没有当前版本与指针文件时，扫描会不扣次数
// 地加载这个失败过的版本，它若开机即卡死，每次开机都重复。回收（Reclaim）只在经第一级加载当前版本时做，迁移失败后经
// 0.3.0启动、经直连条目启动或停在终止路径的设备都等不到，所以这一步不看是否经第一级。当前版本、指针文件所指的版本、
// 未被采纳的登记里的版本与仍被条目引用的目录（Referenced）不删。
bool DropFailedTrial(Pass* p, const gk3_s2rec& b, const TrialFile& t) {
    if (b.trial_state != GK3_S2T_FAILED || !gk3_s2_ver_ok(b.trial_ver)) return true;
    if (gk3_s2_ver_eq(b.trial_ver, b.cur_ver) || gk3_s2_ver_eq(b.trial_ver, PointerVersion().c_str()) ||
        (t.valid && t.req.id != b.req_id && gk3_s2_ver_eq(b.trial_ver, t.req.ver)) ||
        Referenced({}, std::string("/EFI/gk3boot/") + b.trial_ver + "/"))
        return true;
    for (const auto& n : ListDir(Gk3Dir())) {
        const std::string path = Gk3Dir() + "/" + n;
        if (!gk3_s2_ver_eq(n.c_str(), b.trial_ver) || !IsDir(path)) continue;
        if (!p->dry)
            LOG(INFO) << "gk3boot: removing EFI/gk3boot/" << n << "/ of the failed trial (the record keeps the failure)";
        if (!RemoveDir(p, path)) return false;
    }
    return true;
}

// 回收版本目录：保留当前版本、进行中的试启动版本、未被采纳的登记文件里的版本，以及仍被条目引用的版本目录（Referenced，
// doomed里的条目不算），删除EFI/gk3boot/下其余名字合gk3_s2_ver_ok的子目录（保留名current、trial、log、probe等不合规，
// 不会被删）。失败或作废的试启动目录也在这里删除，记录里的trial_ver照旧保留。
bool Reclaim(Pass* p, const gk3_s2rec& b, const TrialFile& t, const std::set<std::string>& doomed) {
    std::set<std::string> keep = {Lower(b.cur_ver)};
    if (b.trial_state == GK3_S2T_PENDING && b.trial_ver[0]) keep.insert(Lower(b.trial_ver));
    if (t.valid && t.req.id != b.req_id) keep.insert(Lower(t.req.ver));
    for (const auto& n : ListDir(Gk3Dir())) {
        const std::string path = Gk3Dir() + "/" + n;
        if (!gk3_s2_ver_ok(n.c_str()) || keep.count(Lower(n)) || !IsDir(path) ||
            Referenced(doomed, "/EFI/gk3boot/" + n + "/"))
            continue;
        if (!p->dry) LOG(INFO) << "gk3boot: reclaiming EFI/gk3boot/" << n << "/ (no longer needed)";
        if (!RemoveDir(p, path)) return false;
    }
    return true;
}

struct EspResult {
    bool mounted = false;
    bool settled = false;   // 经第一级、加载的就是当前版本
    bool cleaned = false;   // 迁移清理已完成（之后可删旧模式的LoaderEntryDefault）
    bool executor = false;  // 当前版本目录里有执行端fastboot.img
    std::set<std::string> doomed;   // 迁移清理要删的条目（OldEntries，文件名转小写），只读的一遍里就已算出
    std::string error;
};

// 单遍执行；dry模式下通过p->changed返回是否需要写入。
EspResult OnePass(Pass* p, const BootInfo& bi, const gk3_s2rec& b) {
    EspResult r;
    MountedEsp esp(p->dry);
    if (!esp.ok()) {
        r.error = "cannot mount ESP";
        return r;
    }
    r.mounted = true;
    const TrialFile trial = ReadTrialFile();
    r.settled = bi.via_s1 && gk3_s2_ver_eq(bi.dir.c_str(), b.cur_ver);
    if (b.cur_ver[0]) r.executor = Exists(Gk3Dir() + "/" + b.cur_ver + "/fastboot.img");

    // a. 指针文件
    if (b.cur_ver[0] && !SyncPointer(p, b.cur_ver)) {
        r.error = "write EFI/gk3boot/current failed";
        return r;
    }
    // b. 登记文件：已被第一级采纳（id等于req_id）且已没有进行中的试启动时删除；尚未采纳的不删。
    if (trial.valid && trial.req.id == b.req_id && b.trial_state != GK3_S2T_PENDING) {
        if (!p->dry)
            LOG(INFO) << "gk3boot: registration " << trial.req.ver << " was handled (trial "
                      << (b.trial_state == GK3_S2T_FAILED ? "failed" : "finished") << "); removing EFI/gk3boot/trial";
        if (!RemoveFile(p, Gk3Dir() + "/trial")) {
            r.error = "remove EFI/gk3boot/trial failed";
            return r;
        }
    }
    if (!r.settled) {
        // c. 不经第一级或加载的不是当前版本：不做迁移清理与回收，只删除失败的试启动版本的目录
        if (!DropFailedTrial(p, b, trial)) r.error = "removing the failed trial directory failed";
        return r;
    }
    // c. 迁移清理与回收版本目录
    std::set<std::string> doomed;
    if (!Exists(EntriesDir() + "/" + kAndroidEntry)) {
        if (!p->dry) LOG(ERROR) << "gk3boot: loader/entries/" << kAndroidEntry << " is missing; not cleaning up";
        r.error = "entry-missing";
    } else if (!AndroidEntryUsable()) {
        if (!p->dry)
            LOG(ERROR) << "gk3boot: loader/entries/" << kAndroidEntry
                       << " would not boot Android through the first stage /EFI/gk3boot/gk3boot.efi; not cleaning up";
        r.error = "entry-unusable";
    } else {
        const bool ok = MigrationCleanup(p, &doomed);
        for (const auto& n : doomed) r.doomed.insert(Lower(n));
        if (!ok) {
            r.error = "cleaning up the old boot entries failed";
            return r;
        }
        r.cleaned = true;
    }
    if (!Reclaim(p, b, trial, doomed)) {
        AddError(&r.error, "reclaiming version directories failed");
        return r;
    }
    return r;
}

EspResult EspWork(const BootInfo& bi, const gk3_s2rec& b) {
    Pass dry;
    EspResult r = OnePass(&dry, bi, b);
    if (!r.mounted) return r;
    if (!dry.changed) {
        LOG(INFO) << "gk3boot: ESP already in the wanted state (current version '" << b.cur_ver
                  << "'), mounted read-only, nothing written";
        return r;
    }
    // 迁移清理要删掉LoaderEntrySelected所指的条目时，删除之前先改用gk3-android（导出android属性）并处理OneShot：
    // 删掉之后HAL重启（重跑的开机完成线程已看不到这个条目，Init从android属性取回）、崩溃或断电，外层与关机钩子都不会
    // 再拿到指向已删条目的ID。写入的一遍若在删到它之前失败，只是提前改用了刚核对过能经第一级启动的gk3-android。
    // systemd-boot的ID是文件名，Visor的不带.conf
    if (!r.doomed.empty()) {
        BliSelfRemovedIf([&r](const std::string& id) {
            return r.doomed.count(id) > 0 || r.doomed.count(id + ".conf") > 0;
        });
        BliDropOneShotIfSelf();  // 失败时开机完成线程最后再调一次，错误由那一次汇总
    }
    Pass real;
    real.dry = false;
    return OnePass(&real, bi, b);
}

// 迁移清理完成之后：旧布局特有的LoaderEntryDefault值（指向旧的入口、上一版或直连条目，id已转小写）删除；
// LoaderEntryOneShot不动（开机完成时另由BliDropOneShotIfSelf处理，外层下次开机读到即删除）。
bool OldDefault(const std::string& id) {
    std::string mid;
    char slot;
    return fnmatch("*-android-[ab].conf", id.c_str(), 0) == 0 || fnmatch("gk3boot-android-*", id.c_str(), 0) == 0 ||
           fnmatch("gk3prev-android-*", id.c_str(), 0) == 0 || DirectName(id, ".conf", &mid, &slot);
}

void Worker() {
    if (!GetProperty(std::string(kOutPrefix) + "done", "").empty()) {
        LOG(INFO) << "gk3boot: boot-completed work already done this boot (HAL restarted?)";
        return;
    }
    android::base::WaitForProperty(kTrigger, "1");

    const BootInfo bi = ReadBootInfo();
    const std::string event = GetProperty("ro.boot.gk3boot.event", "");
    LOG(INFO) << "gk3boot: boot completed; s1=" << GetProperty("ro.boot.gk3boot.s1", "<none>")
              << " dir=" << (bi.dir.empty() ? "<none>" : bi.dir) << " trial=" << (bi.trial ? 1 : 0)
              << " slot=" << SlotName(bi.slot) << " event=" << (event.empty() ? "-" : event);

    RecResult rec = UpdateRecord(bi);
    std::vector<std::string> notify = rec.notify;
    // 无有效GK3记录时（观察模式不写misc）退回cmdline的event；有记录时以事件环为准避免重复通知。
    if (!rec.valid && event == "fallback") notify.push_back(event);

    std::string err = rec.error;
    EspResult esp;
    // ESP的整理以记录为依据：记录读写失败时不动ESP（例如提交没写成就删登记文件，试启动的信息就丢了）；
    // 记录无效时没有可做的。
    if (rec.ok && rec.valid) {
        esp = EspWork(bi, rec.s2);
        AddError(&err, esp.error);
        // 旧布局特有的默认项：外层还列出、又不是这次正要删的条目（用户保留的直连条目、名字凑巧相像的用户条目）不删
        if (esp.cleaned)
            AddError(&err, BliDropDefaultIf(OldDefault, [&esp](const std::string& id) {
                         return esp.doomed.count(id) > 0 || esp.doomed.count(id + ".conf") > 0;
                     }));
    }
    AddError(&err, BliDropOneShotIfSelf());
    AddError(&err, BliError());
    if (!err.empty()) LOG(ERROR) << "gk3boot: " << err;

    const bool dispatch = GetProperty("ro.boot.gk3boot.dispatch", "") == "1";
    Out("event", event);
    Out("notify", android::base::Join(notify, ","));
    Out("streak", rec.streak < 0 ? "" : std::to_string(rec.streak));
    Out("executor", dispatch && esp.executor ? "1" : "0");
    Out("error", err);
    Out("done", std::to_string(time(nullptr)) + "-" + std::to_string(getpid()));
}

}  // namespace

bool ReadMiscHead(uint8_t* out, size_t len, std::string* err) {
    std::lock_guard<std::mutex> g(MiscMu());
    Misc m;
    if (!m.Open(O_RDONLY, err)) return false;
    gk3_err e = gk3_blk_read_bytes(&m.dev, 0, m.dev.num_blocks, 0, out, len, m.scratch.get(), 2 * kBlk);
    if (e != GK3_OK) {
        *err = std::string("read misc: ") + gk3_strerror(e);
        return false;
    }
    return true;
}

android::base::unique_fd LockMiscForOneShot() {
    android::base::unique_fd fd(TEMP_FAILURE_RETRY(open(kMiscDev, O_RDONLY | O_CLOEXEC)));
    if (fd < 0) {
        PLOG(WARNING) << "bli: open " << kMiscDev << " for the LoaderEntryOneShot lock";
        return {};
    }
    if (TEMP_FAILURE_RETRY(flock(fd.get(), LOCK_EX)) != 0) {
        PLOG(WARNING) << "bli: flock " << kMiscDev << " for the LoaderEntryOneShot lock";
        return {};
    }
    return fd;
}

void StartBootCompletedWorker() {
    // 本次开机的固定信息，HAL启动后即导出。
    const std::string bl = GetProperty("ro.boot.bootloader", "");
    Out("version", StartsWith(bl, "gk3boot-") ? bl.substr(strlen("gk3boot-")) : "");
    Out("stage1", GetProperty("ro.boot.gk3boot.s1", ""));
    std::thread(Worker).detach();
}

}  // namespace gaokun3
