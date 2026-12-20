/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "DeviceOrientationFilter.h"

#include <cmath>

namespace gaokun3 {
namespace {

constexpr int64_t kNanosPerMs = 1000000LL;
constexpr float kRadiansToDegrees = 57.2957795f;
constexpr float kStandardGravity = 9.80665f;

constexpr int64_t kProposalSettleTimeNs = 25 * kNanosPerMs;
constexpr int64_t kMinTimeSinceFlatEndedNs = 250 * kNanosPerMs;
constexpr int64_t kMinTimeSinceSwingEndedNs = 150 * kNanosPerMs;
constexpr int64_t kMinTimeSinceAccelEndedNs = 250 * kNanosPerMs;

constexpr float kFlatAngle = 80.f;
constexpr int64_t kFlatTimeNs = 1000 * kNanosPerMs;

constexpr float kSwingAwayAngleDelta = 20.f;
constexpr int64_t kSwingTimeNs = 300 * kNanosPerMs;

constexpr int64_t kMaxFilterDeltaTimeNs = 1000 * kNanosPerMs;
constexpr float kFilterTimeConstantMs = 200.f;

constexpr float kNearZeroMagnitude = 1.f;
constexpr float kAccelerationTolerance = 4.f;
constexpr float kMinAccelMagnitude = kStandardGravity - kAccelerationTolerance;
constexpr float kMaxAccelMagnitude = kStandardGravity + kAccelerationTolerance;

constexpr int kMaxTilt = 80;
constexpr int kTiltOverheadEnter = -40;
constexpr int kTiltOverheadExit = -15;
constexpr int kAdjacentOrientationGap = 45;

// 与AOSP config_autoRotationTiltTolerance 默认值一致。
constexpr int kTiltTolerance[4][2] = {
    {-25, 70},  // ROTATION_0
    {-25, 65},  // ROTATION_90
    {-25, 60},  // ROTATION_180
    {-25, 65},  // ROTATION_270
};

}  // namespace

DeviceOrientationFilter::DeviceOrientationFilter() { reset(true); }

void DeviceOrientationFilter::reset(bool clearReported) {
    lastFilteredTimestampNs_ = INT64_MIN;
    lastFilteredX_ = lastFilteredY_ = lastFilteredZ_ = 0.f;
    if (clearReported) lastReported_ = -1;
    flatTimestampNs_ = INT64_MIN;
    swingTimestampNs_ = INT64_MIN;
    accelerationTimestampNs_ = INT64_MIN;
    overhead_ = false;
    clearPredictedRotation();
    clearTiltHistory();
}

int DeviceOrientationFilter::update(int64_t nowNs, float x, float y, float z) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return -1;

    const int64_t thenNs = lastFilteredTimestampNs_;
    bool skipSample = false;
    if (thenNs == INT64_MIN || nowNs < thenNs ||
        (nowNs - thenNs) > kMaxFilterDeltaTimeNs ||
        (x == 0.f && y == 0.f && z == 0.f)) {
        // 采样中断或首帧重置滤波状态，但保留已上报方向以维持滞回边界。
        reset(false);
        skipSample = true;
    } else {
        const float timeDeltaMs = float(nowNs - thenNs) * 1e-6f;
        const float alpha = timeDeltaMs / (kFilterTimeConstantMs + timeDeltaMs);
        x = alpha * (x - lastFilteredX_) + lastFilteredX_;
        y = alpha * (y - lastFilteredY_) + lastFilteredY_;
        z = alpha * (z - lastFilteredZ_) + lastFilteredZ_;
    }

    lastFilteredTimestampNs_ = nowNs;
    lastFilteredX_ = x;
    lastFilteredY_ = y;
    lastFilteredZ_ = z;

    if (!skipSample) {
        const float magnitude = std::sqrt(x * x + y * y + z * z);
        if (magnitude < kNearZeroMagnitude) {
            clearPredictedRotation();
        } else {
            if (isAccelerating(magnitude)) {
                accelerationTimestampNs_ = nowNs;
            }
            const float sinTilt = std::fmax(-1.f, std::fmin(1.f, z / magnitude));
            const int tiltAngle = int(std::lround(std::asin(sinTilt) * kRadiansToDegrees));
            addTiltHistory(nowNs, float(tiltAngle));

            if (isFlat(nowNs)) {
                flatTimestampNs_ = nowNs;
            }
            if (isSwinging(nowNs, float(tiltAngle))) {
                swingTimestampNs_ = nowNs;
            }

            if (tiltAngle <= kTiltOverheadEnter) {
                overhead_ = true;
            } else if (tiltAngle >= kTiltOverheadExit) {
                overhead_ = false;
            }

            if (overhead_ || std::abs(tiltAngle) > kMaxTilt) {
                clearPredictedRotation();
            } else {
                int orientationAngle = int(std::lround(-std::atan2(-x, y) * kRadiansToDegrees));
                if (orientationAngle < 0) orientationAngle += 360;
                int nearestRotation = (orientationAngle + 45) / 90;
                if (nearestRotation == 4) nearestRotation = 0;

                if (isTiltAngleAcceptable(nearestRotation, tiltAngle) &&
                    isOrientationAngleAcceptable(nearestRotation, orientationAngle)) {
                    updatePredictedRotation(nowNs, nearestRotation);
                } else {
                    clearPredictedRotation();
                }
            }
        }
    }

    if (predictedRotation_ >= 0 && isPredictedRotationAcceptable(nowNs) &&
        predictedRotation_ != lastReported_) {
        lastReported_ = predictedRotation_;
        return lastReported_;
    }
    return -1;
}

bool DeviceOrientationFilter::isTiltAngleAcceptable(int rotation, int tiltAngle) const {
    return tiltAngle >= kTiltTolerance[rotation][0] && tiltAngle <= kTiltTolerance[rotation][1];
}

bool DeviceOrientationFilter::isOrientationAngleAcceptable(int rotation, int orientationAngle) const {
    const int currentRotation = lastReported_;
    if (currentRotation >= 0) {
        if (rotation == currentRotation || rotation == (currentRotation + 1) % 4) {
            const int lowerBound = rotation * 90 - 45 + kAdjacentOrientationGap / 2;
            if (rotation == 0) {
                if (orientationAngle >= 315 && orientationAngle < lowerBound + 360) return false;
            } else if (orientationAngle < lowerBound) {
                return false;
            }
        }
        if (rotation == currentRotation || rotation == (currentRotation + 3) % 4) {
            const int upperBound = rotation * 90 + 45 - kAdjacentOrientationGap / 2;
            if (rotation == 0) {
                if (orientationAngle <= 45 && orientationAngle > upperBound) return false;
            } else if (orientationAngle > upperBound) {
                return false;
            }
        }
    }
    return true;
}

bool DeviceOrientationFilter::isPredictedRotationAcceptable(int64_t nowNs) const {
    if (predictedRotationTimestampNs_ == INT64_MIN ||
        nowNs - predictedRotationTimestampNs_ < kProposalSettleTimeNs)
        return false;
    if (flatTimestampNs_ != INT64_MIN && nowNs - flatTimestampNs_ < kMinTimeSinceFlatEndedNs)
        return false;
    if (swingTimestampNs_ != INT64_MIN && nowNs - swingTimestampNs_ < kMinTimeSinceSwingEndedNs)
        return false;
    if (accelerationTimestampNs_ != INT64_MIN &&
        nowNs - accelerationTimestampNs_ < kMinTimeSinceAccelEndedNs)
        return false;
    return true;
}

void DeviceOrientationFilter::clearPredictedRotation() {
    predictedRotation_ = -1;
    predictedRotationTimestampNs_ = INT64_MIN;
}

void DeviceOrientationFilter::updatePredictedRotation(int64_t nowNs, int rotation) {
    if (predictedRotation_ != rotation) {
        predictedRotation_ = rotation;
        predictedRotationTimestampNs_ = nowNs;
    }
}

bool DeviceOrientationFilter::isAccelerating(float magnitude) const {
    return magnitude < kMinAccelMagnitude || magnitude > kMaxAccelMagnitude;
}

void DeviceOrientationFilter::clearTiltHistory() {
    tiltHistoryTimestampNs_.fill(INT64_MIN);
    tiltHistoryIndex_ = 1;
}

void DeviceOrientationFilter::addTiltHistory(int64_t nowNs, float tilt) {
    tiltHistory_[size_t(tiltHistoryIndex_)] = tilt;
    tiltHistoryTimestampNs_[size_t(tiltHistoryIndex_)] = nowNs;
    tiltHistoryIndex_ = (tiltHistoryIndex_ + 1) % kTiltHistorySize;
    tiltHistoryTimestampNs_[size_t(tiltHistoryIndex_)] = INT64_MIN;
}

bool DeviceOrientationFilter::isFlat(int64_t nowNs) const {
    for (int i = tiltHistoryIndex_; (i = nextTiltHistoryIndex(i)) >= 0;) {
        if (tiltHistory_[size_t(i)] < kFlatAngle) break;
        if (nowNs - tiltHistoryTimestampNs_[size_t(i)] >= kFlatTimeNs) return true;
    }
    return false;
}

bool DeviceOrientationFilter::isSwinging(int64_t nowNs, float tilt) const {
    for (int i = tiltHistoryIndex_; (i = nextTiltHistoryIndex(i)) >= 0;) {
        if (nowNs - tiltHistoryTimestampNs_[size_t(i)] > kSwingTimeNs) break;
        if (tiltHistory_[size_t(i)] + kSwingAwayAngleDelta <= tilt) return true;
    }
    return false;
}

int DeviceOrientationFilter::nextTiltHistoryIndex(int index) const {
    index = (index == 0 ? kTiltHistorySize : index) - 1;
    return tiltHistoryTimestampNs_[size_t(index)] != INT64_MIN ? index : -1;
}

}  // namespace gaokun3
