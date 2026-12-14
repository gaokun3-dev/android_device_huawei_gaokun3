/*
 * 找到Android所在的ESP并挂载（说明见EspSlot.h）。
 *
 * Copyright 2026 The gaokun-android contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "EspSlot.h"

#include <dirent.h>
#include <fnmatch.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <android-base/logging.h>

namespace gaokun3 {
namespace {

// A wipe install gives the ESP the PARTLABEL `esp`. A dual-boot install reuses
// the Windows ESP untouched, whose PARTLABEL is "EFI system partition"; ueventd
// sanitizes that to EFI_system_partition (system/core/init/devices.cpp,
// SanitizePartitionName). Both names are labeled gaokun3_esp_block_device in
// sepolicy/file_contexts. Anything else falls through to the content probe
// below, which cannot work under enforcing because generic block_device nodes
// cannot be opened (domain.te neverallow).
constexpr const char* kEspDevices[] = {"/dev/block/by-name/esp",
                                       "/dev/block/by-name/EFI_system_partition"};
constexpr const char* kMountPoint = kEspRoot;

// Hand-partitioned dual-boot disks may lack a matching PARTLABEL on the ESP,
// so fall back to probing vfat partitions by content (IsAndroidEsp).
constexpr char kProbeMountPoint[] = "/mnt/gaokun3_esp_probe";

// Android所在的ESP：有gk3boot的第一级EFI/gk3boot/gk3boot.efi（普通文件），或者（尚未迁移的旧布局）
// loader/entries里有*-android-*.conf（直连条目与旧的gk3boot/gk3prev条目都匹配）。
// 新布局的启动条目叫gk3-android.conf，不匹配*-android-*.conf，所以不能只看loader/entries。
bool IsAndroidEsp(const std::string& root) {
    struct stat st;
    if (stat((root + "/EFI/gk3boot/gk3boot.efi").c_str(), &st) == 0 && S_ISREG(st.st_mode)) return true;
    bool found = false;
    std::string entries = root + "/loader/entries";
    if (DIR* d = opendir(entries.c_str())) {
        while (struct dirent* e = readdir(d)) {
            if (fnmatch("*-android-*.conf", e->d_name, 0) == 0) { found = true; break; }
        }
        closedir(d);
    }
    return found;
}

// If the ESP is already mounted rw elsewhere, a secondary ro mount returns
// EBUSY on vfat because the superblock is rw. Inspect the existing mount point
// from /proc/mounts (matching either literal path or resolved realpath).
std::string ExistingMountOf(const std::string& dev) {
    char real_dev[PATH_MAX];
    if (!realpath(dev.c_str(), real_dev)) return "";
    FILE* f = fopen("/proc/mounts", "re");
    if (!f) return "";
    std::string result;
    char src[4096], dst[4096], type[64];
    while (fscanf(f, "%4095s %4095s %63s %*[^\n]", src, dst, type) == 3) {
        if (strcmp(type, "vfat") != 0) continue;
        char real_src[PATH_MAX];
        if (dev == src || (realpath(src, real_src) && strcmp(real_src, real_dev) == 0)) { result = dst; break; }
    }
    fclose(f);
    return result;
}

bool LooksLikeOurEsp(const std::string& dev) {
    if (mkdir(kProbeMountPoint, 0700) != 0 && errno != EEXIST) return false;
    if (mount(dev.c_str(), kProbeMountPoint, "vfat", MS_RDONLY | MS_NOATIME, nullptr) != 0) {
        if (errno != EBUSY) return false;
        std::string at = ExistingMountOf(dev);
        if (at.empty()) return false;
        LOG(INFO) << dev << " is already mounted at " << at << "; checking it there";
        return IsAndroidEsp(at);
    }
    bool found = IsAndroidEsp(kProbeMountPoint);
    umount(kProbeMountPoint);
    return found;
}

std::string FindEspDevice() {
    // The by-name links are candidates, not answers: a disk can carry the
    // Windows ESP ("EFI system partition") next to a separate Android ESP with
    // some other name — the hand-partitioned layout the content probe below was
    // written for. So each candidate must pass the same content check. Both
    // candidates carry gaokun3_esp_block_device, so this works under enforcing.
    const char* named = nullptr;
    for (const char* dev : kEspDevices) {
        if (access(dev, F_OK) != 0) continue;
        if (!named) named = dev;
        if (LooksLikeOurEsp(dev)) return dev;
    }
    LOG(WARNING) << "no by-name ESP candidate holds EFI/gk3boot/gk3boot.efi or loader/entries/*-android-*.conf; "
                 << "probing vfat partitions by content (fails under enforcing: those nodes are generic block_device)";
    // Under enforcing, /dev/block cannot be opened (generic block_device); do not
    // return early so we still reach the named-device fallback below.
    DIR* d = opendir("/dev/block");
    std::string result;
    if (!d) PLOG(WARNING) << "opendir /dev/block (expected under enforcing)";
    while (d) {
        struct dirent* e = readdir(d);
        if (!e) break;
        std::string name = e->d_name;
        if (fnmatch("nvme*n*p*", e->d_name, 0) != 0 && fnmatch("sd*[0-9]", e->d_name, 0) != 0 &&
            fnmatch("mmcblk*p*", e->d_name, 0) != 0)
            continue;
        std::string dev = "/dev/block/" + name;
        if (LooksLikeOurEsp(dev)) { result = dev; break; }
    }
    if (d) closedir(d);
    // Last resort: trust the by-name candidate. by-name/esp is what a wipe
    // install creates, so a by-name/esp without our files is more likely a
    // damaged ESP than a wrong partition.
    if (result.empty() && named) {
        LOG(WARNING) << "content probe found nothing; falling back to " << named;
        return named;
    }
    if (result.empty())
        LOG(ERROR) << "no vfat partition with EFI/gk3boot/gk3boot.efi or loader/entries/*-android-*.conf found";
    else LOG(INFO) << "ESP found by content: " << result;
    return result;
}

// 挂载点与探测挂载点在进程内共享（参见EspSlot.h中MountedEsp的说明）。
std::mutex& EspMutex() {
    static std::mutex m;
    return m;
}

}  // namespace

MountedEsp::MountedEsp(bool read_only) : lock_(EspMutex()) {
    if (mkdir(kMountPoint, 0700) != 0 && errno != EEXIST) {
        PLOG(ERROR) << "mkdir " << kMountPoint;
        return;
    }
    std::string dev = FindEspDevice();
    if (dev.empty()) return;
    if (mount(dev.c_str(), kMountPoint, "vfat", MS_NOATIME | (read_only ? MS_RDONLY : 0), nullptr) != 0) {
        PLOG(ERROR) << "mount " << dev << " -> " << kMountPoint;
        return;
    }
    mounted_ = true;
}

MountedEsp::~MountedEsp() {
    if (mounted_) {
        sync();
        if (umount(kMountPoint) != 0) PLOG(WARNING) << "umount " << kMountPoint;
    }
}

}  // namespace gaokun3
