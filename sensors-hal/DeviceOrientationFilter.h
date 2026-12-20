/*
 * SPDX-License-Identifier: Apache-2.0
 * 基于加速度计（屏幕自然方向坐标系）计算离散设备方向（0/1/2/3，对应Surface.ROTATION_*）。
 * 滤波与滞回参数沿用AOSP WindowOrientationListener.AccelSensorJudge，
 * 以便本机向SensorService提供TYPE_DEVICE_ORIENTATION并启用框架的RotationResolver路径。
 * 与Android无关，可在主机上单独编译测试（test_device_orientation.cpp）。
 */
#pragma once

#include <array>
#include <cstdint>

namespace gaokun3 {

class DeviceOrientationFilter {
  public:
    DeviceOrientationFilter();

    // 重置滤波与历史状态；clearReported为true时一并清除已确认方向。
    void reset(bool clearReported = true);

    // 传入屏幕自然方向坐标系下的加速度样本（单位m/s^2，时间戳单调递增纳秒）。
    // 若产生了新的离散方向（0..3）则返回该方向，否则返回-1（平放、倒置、晃动或滞回区内均不触发）。
    int update(int64_t timestampNs, float x, float y, float z);

    int lastReported() const { return lastReported_; }

  private:
    static constexpr int kTiltHistorySize = 200;

    bool isTiltAngleAcceptable(int rotation, int tiltAngle) const;
    bool isOrientationAngleAcceptable(int rotation, int orientationAngle) const;
    bool isPredictedRotationAcceptable(int64_t nowNs) const;
    void clearPredictedRotation();
    void updatePredictedRotation(int64_t nowNs, int rotation);
    bool isAccelerating(float magnitude) const;
    void clearTiltHistory();
    void addTiltHistory(int64_t nowNs, float tilt);
    bool isFlat(int64_t nowNs) const;
    bool isSwinging(int64_t nowNs, float tilt) const;
    int nextTiltHistoryIndex(int index) const;

    int64_t lastFilteredTimestampNs_ = INT64_MIN;
    float lastFilteredX_ = 0.f;
    float lastFilteredY_ = 0.f;
    float lastFilteredZ_ = 0.f;

    int lastReported_ = -1;
    int predictedRotation_ = -1;
    int64_t predictedRotationTimestampNs_ = INT64_MIN;

    int64_t flatTimestampNs_ = INT64_MIN;
    int64_t swingTimestampNs_ = INT64_MIN;
    int64_t accelerationTimestampNs_ = INT64_MIN;
    bool overhead_ = false;

    std::array<float, kTiltHistorySize> tiltHistory_{};
    std::array<int64_t, kTiltHistorySize> tiltHistoryTimestampNs_{};
    int tiltHistoryIndex_ = 1;
};

}  // namespace gaokun3
