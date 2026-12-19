/*
 * gk3boot（统一启动入口）的Android侧：开机完成时维护misc里的GK3记录，从旧布局迁移之后清理ESP上的旧条目、副本与版本目录。
 * 设计见gk3boot仓库README.md。
 *
 * 本逻辑作为boot_control HAL的后台线程运行，复用HAL已具备的ESP挂载与misc读写权限（hal_bootctl_default）。
 *
 * gk3boot分两级：ESP上固定路径的第一级EFI/gk3boot/gk3boot.efi（安装器写入，从旧布局迁移时或ESP上的第一级不认
 * 第一级ABI 2时由OTA的postinstall写入）选槽、为未确认的槽扣tries，再从这一槽boot镜像的second段加载第二级。第二级
 * 随ROM走A/B，HAL不再管理它的版本。经第一级启动时第二级把第一级的版本经cmdline交给Android（ro.boot.gk3boot.s1）。
 *
 * 开机完成线程（Worker）：rc把sys.boot_completed=1中转为vendor.gaokun3.boot.done=1（HAL无权读取boot_status_prop），
 * 每次开机只做一次；HAL重启时vendor.gaokun3.bootentry.done已有值则跳过。
 *   1. 读改写misc+8KiB的GK3记录（记录无效时只读，不创建记录）：清零boot_streak，取出未通知的事件并标为已通知，只把
 *      需要提醒用户的事件交给Parts。写入后按字节读回并重新校验CRC。
 *   2. 经第一级启动、且gk3-android.conf能经第一级启动Android时，清理旧布局（MigrationCleanup）。先只读挂载算出变更，
 *      确有变更才读写挂载（vfat读写挂载即会置脏位，正常开机对ESP零写入）。每一步都可重入：任何一步失败就停下，
 *      下次开机按ESP的现状继续。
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

// 导出到notify属性、交给Parts（BootEntryNotifier）提醒用户的事件，及其在属性里的名字。
// 其余事件只记入logcat：boot_corrupt（boot镜像内容无效或second段里没有可用的第二级，标为不可启动后换槽）只在OTA
// 之后启动新槽时出现，换槽的那次开机同时记fallback，由fallback的通知覆盖；wipe_failed/refused_merging/bootloop/
// noslot已在执行端屏幕展示；recovery_loop在有执行端时同样展示；bcb_dropped为迁移丢弃的无效旧请求或未识别命令；
// migrated/bcb_ignored只是记录；10–13（双系统）与15、16（ESP上版本目录的两级加载）已停用。
const char* NotifyName(uint16_t code) {
    return code == GK3_EV_FALLBACK ? "fallback" : nullptr;  // 选中的槽无法启动，回落到另一槽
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
    bool via_s1 = false;  // ro.boot.gk3boot.s1非空：经第一级启动
    int slot = -1;        // ro.boot.slot_suffix：0=_a、1=_b，其他为-1
};

BootInfo ReadBootInfo() {
    BootInfo bi;
    bi.via_s1 = !GetProperty("ro.boot.gk3boot.s1", "").empty();
    const std::string suffix = GetProperty("ro.boot.slot_suffix", "");
    bi.slot = suffix == "_a" ? 0 : suffix == "_b" ? 1 : -1;
    return bi;
}

std::string SlotName(int s) {
    return s == 0 ? "_a" : s == 1 ? "_b" : "?";
}

struct RecResult {
    bool ok = false;                       // 读（需要时还有写）都成功
    bool valid = false;                    // misc中是否存在有效的GK3记录
    int streak = -1;                       // 清零前的boot_streak值
    std::vector<std::string> notify;       // 未通知且需提醒的事件名（去重，按旧到新）
    std::string error;
};

RecResult UpdateRecord() {
    RecResult r;
    uint32_t upto = 0;
    bool pending = false;
    r.ok = RecRmw(
            [&](uint8_t* rec) {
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
                if (r.streak == 0 && !pending) return false;  // 正常开机无变更时不写入
                gk3_rec_set_boot_streak(rec, 0);
                if (pending) gk3_rec_events_mark_notified(rec, upto);
                return true;
            },
            &r.valid, &r.error);
    if (r.ok && r.valid && (r.streak != 0 || pending))
        LOG(INFO) << "gk3boot: GK3 record updated: boot_streak " << r.streak << " -> 0"
                  << (pending ? ", events up to seq " + std::to_string(upto) + " marked notified" : "")
                  << " (written, read back OK)";
    if (!r.valid) r.notify.clear();
    return r;
}

// ESP上的文件

std::string EntriesDir() { return std::string(kEspRoot) + "/loader/entries"; }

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

// 删除条目之后仍在的.conf是否引用了ESP上的某个目录（esp_dir形如"/<mid>/android/"）：文件里任何
// 地方出现这个路径都算，不按键解析。外层取哪一行各不相同（同一个键出现多次时systemd-boot用最后一个efi或linux行，Visor用
// 第一个、uki行算作efi行；systemd-boot还把CR当作换行、去掉值两端的引号），多算只会多保留一个目录。反斜杠按斜杠算、连续的
// 斜杠算一个（systemd-boot的convert_efi_path：路径写成\<mid>\android\slot_a\Image也能启动，OldEntries把这种直连
// 条目当作用户改过的保留下来，它用的目录也要留着），"/./"算一个斜杠，不带开头的斜杠也算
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

// loader.conf里我们写的default行：去掉首尾空白后等于"default *-android-<x>.conf"（旧布局），或是迁移清理途中改成的
// "default gk3-android.conf"。迁移清理分两步改它，其余字节（含换行风格）始终不变：
//   - 删条目之前（retarget）：把"default *-android-<x>.conf"换成"default gk3-android.conf"。不能先删掉它再删条目：
//     没有default时systemd-boot取排序最前的条目，同一sort-key里带version行的排在前面，当前槽留着的旧入口条目
//     （0gk3、version行、efi指向旧的gk3boot）就排在gk3-android.conf之前，断电后经它启动，迁移清理不再继续；
//   - 条目与副本都删完之后（!retarget）：删去这两种行。
// 读不了loader.conf就不往下做（返回false）。
bool EditDefaultLine(Pass* p, bool retarget) {
    const std::string path = std::string(kEspRoot) + "/loader/loader.conf";
    std::string have;
    if (!android::base::ReadFileToString(path, &have)) {
        if (errno == ENOENT) return true;  // 没有loader.conf（全新安装的Visor盘）
        PLOG(ERROR) << "gk3boot: read loader/loader.conf";
        return false;
    }
    std::string out;
    bool edited = false;
    for (size_t pos = 0; pos < have.size();) {
        size_t nl = have.find('\n', pos);
        size_t end = nl == std::string::npos ? have.size() : nl + 1;
        const std::string line = have.substr(pos, end - pos);
        const std::string t = android::base::Trim(line);
        const bool old = t == "default *-android-a.conf" || t == "default *-android-b.conf";
        if (retarget && old) {
            // 只换中间的文字，行首行尾的空白与换行原样
            const size_t at = line.find(t);
            out += line.substr(0, at) + "default " + kAndroidEntry + line.substr(at + t.size());
            edited = true;
            if (!p->dry) LOG(INFO) << "gk3boot: loader/loader.conf: '" << t << "' -> 'default " << kAndroidEntry << "'";
        } else if (!retarget && (old || t == std::string("default ") + kAndroidEntry)) {
            edited = true;
            if (!p->dry) LOG(INFO) << "gk3boot: removing '" << t << "' from loader/loader.conf";
        } else {
            out += line;
        }
        pos = end;
    }
    if (!edited) return true;
    return WriteFileAtomic(p, path, out);
}

// 让此前对ESP的改动（改名、删除）都写到盘上，之后的一步才能依赖它们（vfat不保证目录项的顺序）。
bool SyncEsp(Pass* p) {
    if (p->dry) return true;
    android::base::unique_fd fd(TEMP_FAILURE_RETRY(open(kEspRoot, O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
    if (fd < 0 || syncfs(fd.get()) != 0) {
        PLOG(ERROR) << "gk3boot: syncfs on the ESP";
        return false;
    }
    return true;
}

// EFI/gk3boot/下旧布局的版本目录：名字合版本串的规则（gk3_s2_ver_ok），不是保留名gk3boot.efi、log、probe（不分大小写），
// 也不以.new结尾。log/是第二级的日志，probe/是gk3probe的目录。规则同安装器的old_ver_dir。
bool OldVersionDir(const std::string& d) {
    if (!gk3_s2_ver_ok(d.c_str()) || (d.size() >= 4 && strcasecmp(d.c_str() + d.size() - 4, ".new") == 0)) return false;
    for (const char* r : {"gk3boot.efi", "log", "probe"})
        if (strcasecmp(d.c_str(), r) == 0) return false;
    return true;
}

// 迁移清理（只在经第一级启动、且gk3-android.conf能经第一级启动时，见AndroidEntryUsable）。按顺序：
//   1. loader.conf里我们的default行改成"default gk3-android.conf"（EditDefaultLine），写到盘上；
//   2. 旧的入口、暂存、上一版与执行端条目；
//   3. 直连条目（linux行恰为/<mid>/android/slot_<x>/Image；改过的保留）与改名为.disabled的直连条目；
//   4. 救援与recovery条目（linux行在/<mid>/android/下）；
//   5. ESP上的内核副本与救援系统/<mid>/android/、/<mid>/rescue/（仍被留下的条目引用的保留），/<mid>/空了再删；
//   6. 旧布局的版本目录EFI/gk3boot/<版本>/（入口与执行端；仍被留下的条目引用的保留）；
//   7. 以上都写到盘上之后，删去loader.conf里的这一行。
// 每一步之后外层的默认项都是gk3-android.conf，断电不影响经第一级启动。*doomed返回第2–4步要删的条目。
bool MigrationCleanup(Pass* p, std::set<std::string>* doomed) {
    if (!EditDefaultLine(p, true) || !SyncEsp(p)) return false;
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
    const std::string gk3 = std::string(kEspRoot) + "/EFI/gk3boot";
    for (const auto& d : ListDir(gk3)) {
        if (!OldVersionDir(d) || !IsDir(gk3 + "/" + d)) continue;
        if (Referenced(*doomed, "/EFI/gk3boot/" + d + "/")) {
            if (!p->dry) LOG(WARNING) << "gk3boot: keeping /EFI/gk3boot/" << d << "/: an entry still uses it";
            continue;
        }
        if (!RemoveDir(p, gk3 + "/" + d)) return false;
    }
    return SyncEsp(p) && EditDefaultLine(p, false);
}

struct EspResult {
    bool mounted = false;
    bool cleaned = false;   // 迁移清理已完成（之后可删旧模式的LoaderEntryDefault）
    std::set<std::string> doomed;   // 迁移清理要删的条目（OldEntries，文件名转小写），只读的一遍里就已算出
    std::string error;
};

// 单遍执行；dry模式下通过p->changed返回是否需要写入。调用方只在经第一级启动时调用。
EspResult OnePass(Pass* p) {
    EspResult r;
    MountedEsp esp(p->dry);
    if (!esp.ok()) {
        r.error = "cannot mount ESP";
        return r;
    }
    r.mounted = true;
    std::set<std::string> doomed;
    // 不清理的原因在只读的一遍里记：这一遍每次都运行，不清理时没有变更，读写的一遍不会运行。
    if (!Exists(EntriesDir() + "/" + kAndroidEntry)) {
        if (p->dry) LOG(ERROR) << "gk3boot: loader/entries/" << kAndroidEntry << " is missing; not cleaning up";
        r.error = "entry-missing";
    } else if (!AndroidEntryUsable()) {
        if (p->dry)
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
    return r;
}

EspResult EspWork() {
    Pass dry;
    EspResult r = OnePass(&dry);
    if (!r.mounted) return r;
    if (!dry.changed) {
        LOG(INFO) << "gk3boot: ESP already in the wanted state, mounted read-only, nothing written";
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
    return OnePass(&real);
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
              << " slot=" << SlotName(bi.slot) << " event=" << (event.empty() ? "-" : event);

    RecResult rec = UpdateRecord();
    std::vector<std::string> notify = rec.notify;
    // 无有效GK3记录时（观察模式不写misc）退回cmdline的event；有记录时以事件环为准避免重复通知。
    if (!rec.valid && event == "fallback") notify.push_back(event);

    std::string err = rec.error;
    EspResult esp;
    // 迁移清理只在经第一级启动时做：这次开机证明了gk3-android.conf → 第一级 → 第二级这条路走得通。
    // 不经第一级（旧条目、直连条目或观察用的专用条目）时不动ESP。
    if (bi.via_s1) {
        esp = EspWork();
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
    Out("recovery", dispatch ? "1" : "0");
    Out("executor", dispatch && GetProperty("ro.boot.gk3boot.executor", "") == "1" ? "1" : "0");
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
