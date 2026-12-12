/*
 * gk3boot（统一启动入口）的Android侧：开机完成线程。
 * 设计详见gk3boot仓库README.md，实现说明见Gk3Boot.cpp。
 *
 * Copyright 2026 The gaokun-android contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include <android-base/unique_fd.h>

namespace gaokun3 {

// 导出本次开机的固定信息，并启动分离的开机完成线程：等待vendor.gaokun3.boot.done=1，按本次开机走过的
// 第一级与版本目录改写GK3记录的第二级版本块，清零boot_streak、导出事件，整理ESP上gk3boot的文件。
// 由main()在加入binder线程池前调用一次。
void StartBootCompletedWorker();

// 读misc开头的len字节（BCB与bootloader_control；len不超过8 KiB），与GK3记录的读改写串行。失败时*err给出原因。
bool ReadMiscHead(uint8_t* out, size_t len, std::string* err);

// 对misc块设备加独占的flock并返回持锁的fd（析构即放锁）。开机完成线程删除LoaderEntryOneShot与关机钩子
// （--gk3-shutdown，另一个进程）写它都在这把锁下判断与读写，两者不会交错。打不开或加锁失败时记日志、返回无效fd，
// 调用方照常继续（只是不互斥）。持锁期间可以照常调用ReadMiscHead（它另开fd，不加flock）。
android::base::unique_fd LockMiscForOneShot();

}  // namespace gaokun3
