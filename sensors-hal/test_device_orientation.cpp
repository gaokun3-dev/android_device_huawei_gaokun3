/*
 * SPDX-License-Identifier: Apache-2.0
 * DeviceOrientationFilter主机回归测试：覆盖四个离散方向、平放/倒置抑制、滞回防抖与重激活。
 */
#include "DeviceOrientationFilter.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr int64_t kStepNs = 20000000LL;  // 50 Hz
constexpr float kG = 9.80665f;
constexpr float kDeg = 3.14159265358979323846f / 180.f;

#define EXPECT(cond)                                                              \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "FAIL: %s (line %d)\n", #cond, __LINE__);        \
            std::exit(1);                                                         \
        }                                                                         \
    } while (0)

int feed(gaokun3::DeviceOrientationFilter& f, int64_t& t, int steps, float x, float y, float z) {
    int last = -1;
    for (int i = 0; i < steps; i++) {
        t += kStepNs;
        const int r = f.update(t, x, y, z);
        if (r >= 0) last = r;
    }
    return last;
}

}  // namespace

int main() {
    gaokun3::DeviceOrientationFilter f;
    int64_t t = 1000000000LL;

    // 1. 四个基本方向：自然横屏(0)、逆时针90度竖屏(1)、倒置横屏(2)、顺时针90度竖屏(3)。
    EXPECT(feed(f, t, 30, 0.f, kG, 0.f) == 0);
    EXPECT(f.lastReported() == 0);
    // 保持不变时不再重复上报。
    EXPECT(feed(f, t, 20, 0.f, kG, 0.f) == -1);

    EXPECT(feed(f, t, 60, kG, 0.f, 0.f) == 1);
    EXPECT(f.lastReported() == 1);

    EXPECT(feed(f, t, 60, 0.f, -kG, 0.f) == 2);
    EXPECT(f.lastReported() == 2);

    EXPECT(feed(f, t, 60, -kG, 0.f, 0.f) == 3);
    EXPECT(f.lastReported() == 3);

    EXPECT(feed(f, t, 60, 0.f, kG, 0.f) == 0);
    EXPECT(f.lastReported() == 0);

    // 2. 滞回区防抖：当前为0度，倾至55度（仍在45+22.5=67.5度滞回门限内）不应切到1。
    const float a55 = 55.f * kDeg;
    EXPECT(feed(f, t, 60, kG * std::sin(a55), kG * std::cos(a55), 0.f) == -1);
    EXPECT(f.lastReported() == 0);

    // 越过75度后应切到1。
    const float a75 = 75.f * kDeg;
    EXPECT(feed(f, t, 60, kG * std::sin(a75), kG * std::cos(a75), 0.f) == 1);
    EXPECT(f.lastReported() == 1);

    // 3. 平放（屏幕朝上，z=+g）不触发方向变更，也不清空已确认方向。
    EXPECT(feed(f, t, 80, 0.f, 0.f, kG) == -1);
    EXPECT(f.lastReported() == 1);

    // 4. 倒置举在头顶（屏幕朝下，z=-g）锁定，不触发方向变更。
    EXPECT(feed(f, t, 80, 0.f, 0.f, -kG) == -1);
    EXPECT(f.lastReported() == 1);

    // 5. 外部大加速度干扰期间不应触发旋转。
    EXPECT(feed(f, t, 20, 0.f, 2.5f * kG, 0.f) == -1);
    EXPECT(f.lastReported() == 1);

    // 6. 回到正常竖直0度并稳定后应恢复上报0。
    EXPECT(feed(f, t, 80, 0.f, kG, 0.f) == 0);
    EXPECT(f.lastReported() == 0);

    // 7. 停用重激活后应重新上报当前方向一次。
    f.reset(true);
    EXPECT(f.lastReported() == -1);
    EXPECT(feed(f, t, 30, 0.f, kG, 0.f) == 0);

    std::printf("PASS: DeviceOrientationFilter\n");
    return 0;
}
