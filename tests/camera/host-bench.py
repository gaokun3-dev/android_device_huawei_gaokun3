#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""离线运行后摄自动对焦状态机，输出汇总和可选的逐例CSV。

frames为开始搜索至AF状态收敛的帧数，visible还要等最终镜头位置的图像交付。
moves按实写镜头位置计数，travel、error以马达码值为单位。
仿真使用合成亮度图和模拟相位测量，不能据此推算设备实际延迟。
同时检查冷启动马达位置和锁定时是否已交付回位后的画面。

标定测试使用OV13B10的定点扫描中值。每个位置按中心窗口宽度记录相位、可信度、
按块内位置去趋势后的相位与可信度、窗口内梯度能量。位于两个马达码值之间时
线性插值，窗口取宽度最接近的实测值。calib_cdaf组在同样的全尺寸曲线上关闭相位输入。
"""

import argparse
import csv
import os
from pathlib import Path
import statistics
import subprocess
import tempfile


def build(temp, timing, dense):
    camera = Path(__file__).resolve().parents[2] / "camera"
    headers = {
        "log/log.h": """
#include <cstdio>
#include <cstdlib>
#define ALOGI(...) do { if (std::getenv("AF_TRACE")) { std::fprintf(stderr, __VA_ARGS__); std::fputc(10, stderr); } } while (false)
#define ALOGW ALOGI
#define ALOGD ALOGI
""",
        "sys/system_properties.h": """
#define PROP_VALUE_MAX 92
inline int __system_property_get(const char *, char *) { return 0; }
""",
        "system/camera_metadata.h": """
enum { ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_MODE_AUTO,
       ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO = 3, ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE };
enum { ANDROID_CONTROL_AF_TRIGGER_IDLE, ANDROID_CONTROL_AF_TRIGGER_START,
       ANDROID_CONTROL_AF_TRIGGER_CANCEL };
enum { ANDROID_CONTROL_AF_STATE_INACTIVE, ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN,
       ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED, ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN,
       ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED, ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED,
       ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED };
enum { ANDROID_LENS_STATE_STATIONARY, ANDROID_LENS_STATE_MOVING };
""",
    }
    for path, content in headers.items():
        target = temp / path
        target.parent.mkdir(exist_ok=True)
        target.write_text(content)
    # 只在被测AutoFocus.cpp实例中替换时钟，保持测试进程和系统时钟独立。
    source = camera / "AutoFocus.cpp"
    flags = ["-DAF_BENCH_STEP=1" if dense else "-DAF_BENCH_STEP=19"]
    if timing == "sensor":
        source = temp / "timed.cc"
        source.write_text("""
#include "AutoFocus.h"
#include <ctime>
int af_host_gettime(clockid_t, timespec *);
#define clock_gettime af_host_gettime
#include "AutoFocus.cpp"
""")
        flags.append("-DAF_HAS_SENSOR_TIME")
    exe = temp / "host-bench"
    subprocess.run([
        os.environ.get("CXX", "c++"), "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I", camera, "-I", temp, *flags, source, Path(__file__).with_suffix(".cc"),
        "-o", exe,
    ], check=True)
    return exe


def summarize(rows):
    print("case                 count    frames   p95  visible  moves    travel   err95  failures")
    for case in dict.fromkeys(row["case"] for row in rows):
        group = [row for row in rows if row["case"] == case]
        def mean(key):
            return statistics.mean(int(row[key]) for row in group)
        def p95(key):
            return sorted(int(row[key]) for row in group)[(95 * len(group) - 1) // 100]
        print(f"{case:20} {len(group):5} {mean('frames'):9.1f} {p95('frames'):5}"
              f" {mean('visible'):8.1f} {mean('moves'):6.1f} {mean('travel'):9.1f}"
              f" {p95('error'):7} {sum(row['ok'] != '1' for row in group):9}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--csv", type=Path, help="保存逐例数据")
    parser.add_argument("--dense", action="store_true", help="覆盖128到900的每个马达码值")
    parser.add_argument("--timing", choices=["sensor", "fallback"],
                        help="仅运行传感器时间戳或帧计数回退测试，默认两者都运行")
    args = parser.parse_args()
    with Path(__file__).with_name("host-ov13b10.csv").open() as src:
        data = "".join(" ".join(row.values()) + "\n" for row in csv.DictReader(src))

    results = []
    with tempfile.TemporaryDirectory(dir=".") as directory:
        for timing in ([args.timing] if args.timing else ["sensor", "fallback"]):
            exe = build(Path(directory).resolve(), timing, args.dense)
            rows = []
            for command, stdin in [([exe], ""), ([exe, "--history"], ""), ([exe], data)]:
                result = subprocess.run(command, input=stdin, check=True,
                                        stdout=subprocess.PIPE, text=True)
                rows.extend(csv.DictReader(result.stdout.splitlines()))
            print(f"{timing}  {len(rows)}")
            summarize(rows)
            results.extend(dict(timing=timing, **row) for row in rows)

    if args.csv:
        with args.csv.open("w", newline="") as out:
            writer = csv.DictWriter(out, fieldnames=results[0].keys())
            writer.writeheader()
            writer.writerows(results)
    if any(row["ok"] != "1" for row in results):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
