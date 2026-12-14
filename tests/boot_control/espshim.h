// 找 ESP 的测试（EspSlot.cpp）的垫片：假块设备是一个目录，里面就是文件系统的内容。
// mount 把挂载点换成指向它的符号链接，umount 再换回空目录；每次挂载记一行到 $GK3T_MOUNT_LOG。
#pragma once
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int gk3t_mount(const char* src, const char* tgt, const char* type, unsigned long flags, const void*) {
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISDIR(st.st_mode)) {
        errno = ENODEV;
        return -1;
    }
    if (rmdir(tgt) != 0 && unlink(tgt) != 0 && errno != ENOENT) return -1;
    if (symlink(src, tgt) != 0) return -1;
    if (const char* log = getenv("GK3T_MOUNT_LOG")) {
        if (FILE* f = fopen(log, "a")) {
            fprintf(f, "%s %s %s %s\n", (flags & MS_RDONLY) ? "ro" : "rw", type, src, tgt);
            fclose(f);
        }
    }
    return 0;
}
static inline int gk3t_umount(const char* tgt) {
    if (unlink(tgt) != 0) return -1;
    return mkdir(tgt, 0700);
}
#define mount(a, b, c, d, e) gk3t_mount(a, b, c, d, e)
#define umount(a) gk3t_umount(a)
