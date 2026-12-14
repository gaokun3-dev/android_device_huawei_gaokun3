// 在主机上编译HAL源码的垫片（-include到每个C++翻译单元）：bionic有、主机libc可能没有的两样，外加几个测试钩子。
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <unistd.h>
#ifdef __cplusplus
#include <atomic>
#include <cstdio>
#endif
#ifndef O_DIRECT
#define O_DIRECT 0
#endif
#ifndef TEMP_FAILURE_RETRY
#define TEMP_FAILURE_RETRY(exp) ({ __typeof__(exp) _rc; do { _rc = (exp); } while (_rc == -1 && errno == EINTR); _rc; })
#endif

static inline bool gk3t_ends_with(const char* s, const char* suffix) {
    size_t n = strlen(s), k = strlen(suffix);
    return n >= k && strcmp(s + n - k, suffix) == 0;
}

// ESP剩余空间：设了GK3T_ESP_FREE_KB就按它报，否则用真的statvfs。
// 函数式宏只替换"statvfs("，struct statvfs不受影响；系统头先include，宏在它之后才定义。
static inline int gk3t_statvfs(const char* path, struct statvfs* b) {
    int r = statvfs(path, b);
    const char* f = getenv("GK3T_ESP_FREE_KB");
    if (r == 0 && f) {
        b->f_frsize = 1024;
        b->f_bavail = (fsblkcnt_t)strtoull(f, nullptr, 10);
    }
    return r;
}
#define statvfs(p, b) gk3t_statvfs(p, b)

// 假efivarfs是一个普通目录（名字以/efivars结尾）：statfs对它报EFIVARFS_MAGIC，设了GK3T_NO_EFIVARFS时照实报（= 没挂上）。
static inline int gk3t_statfs(const char* path, struct statfs* b) {
    int r = statfs(path, b);
    if (r == 0 && gk3t_ends_with(path, "/efivars") && !getenv("GK3T_NO_EFIVARFS")) b->f_type = 0xde5e81e4;
    return r;
}
#define statfs(p, b) gk3t_statfs(p, b)

#ifdef __cplusplus
// efivarfs的immutable：FS_IOC_GETFLAGS/SETFLAGS换成记录调用次数的桩，用文件的写权限位表示FS_IMMUTABLE_FL
// （0444 = 带immutable）。普通用户打不开0444的文件来写，unlink也由下面的桩拒绝，与真efivarfs上的EPERM相当。
// 真efivarfs的每次write()整个替换变量，假的普通文件不会：清immutable时（HAL之后只会整个重写或删除）先把文件清空。
inline std::atomic<int> gk3t_getflags{0}, gk3t_setflags{0};
static inline int gk3t_ioctl(int fd, unsigned long req, void* arg) {
    const unsigned long kGet = _IOR('f', 1, long), kSet = _IOW('f', 2, long);
    const int kImmutable = 0x10;  // FS_IMMUTABLE_FL
    struct stat st;
    if (req == kGet) {
        gk3t_getflags++;
        if (fstat(fd, &st) != 0) return -1;
        *(int*)arg = (st.st_mode & 0222) ? 0 : kImmutable;
        return 0;
    }
    if (req == kSet) {
        gk3t_setflags++;
        const bool on = (*(int*)arg & kImmutable) != 0;
        if (fchmod(fd, on ? 0444 : 0644) != 0) return -1;
        if (!on) {
            char p[64];
            snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
            if (truncate(p, 0) != 0) return -1;
        }
        return 0;
    }
    return ioctl(fd, req, arg);
}
#define ioctl(fd, req, ...) gk3t_ioctl(fd, req, __VA_ARGS__)
#endif

static inline int gk3t_unlink(const char* p) {
    struct stat st;
    if (lstat(p, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0222) == 0) {
        errno = EPERM;
        return -1;
    }
    // 进程退出注入：GK3T_STOP_AFTER_UNLINK=<后缀>时，以它结尾的文件删掉之后整个进程立刻退出（退出码98），模拟HAL在
    // 开机完成线程里被杀、随后由init重新拉起
    int r = unlink(p);
    const char* stop = getenv("GK3T_STOP_AFTER_UNLINK");
    if (r == 0 && stop && *stop && gk3t_ends_with(p, stop)) _exit(98);
    return r;
}
#define unlink(p) gk3t_unlink(p)

// 断电注入：GK3T_STOP_AFTER_RENAME=<后缀>时，目标以它结尾的rename成功之后整个进程立刻退出（退出码99），
// 之后的步骤一步也不做，用来检查各步之间的不变式。
static inline int gk3t_rename(const char* a, const char* b) {
    int r = rename(a, b);
    const char* stop = getenv("GK3T_STOP_AFTER_RENAME");
    if (r == 0 && stop && *stop && gk3t_ends_with(b, stop)) _exit(99);
    return r;
}
#define rename(a, b) gk3t_rename(a, b)
