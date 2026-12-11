/*
 * vendor.lineage.health IChargingControl（gaokun3），说明见ChargingControl.cpp。
 * 接口定义对应hardware/lineage/interfaces/health/aidl V2冻结版本。
 */
#pragma once

#include <aidl/vendor/lineage/health/BnChargingControl.h>
#include <aidl/vendor/lineage/health/ChargingLimitInfo.h>
#include <android-base/unique_fd.h>
#include <android/binder_auto_utils.h>
#include <android/binder_status.h>

#include <cstdint>
#include <mutex>

namespace aidl::vendor::lineage::health {

struct ChargingControl : public BnChargingControl {
    ndk::ScopedAStatus getChargingEnabled(bool* _aidl_return) override;
    ndk::ScopedAStatus setChargingEnabled(bool enabled) override;
    ndk::ScopedAStatus setChargingDeadline(int64_t deadline) override;
    ndk::ScopedAStatus getSupportedMode(int* _aidl_return) override;
    ndk::ScopedAStatus getChargingDeadline(int64_t* _aidl_return) override;
    ndk::ScopedAStatus getChargingLimit(ChargingLimitInfo* _aidl_return) override;
    ndk::ScopedAStatus setChargingLimit(const ChargingLimitInfo& limit) override;

    binder_status_t dump(int fd, const char** args, uint32_t numArgs) override;

    // 清除上一个实例残留的保持，创建截止时间方式使用的唤醒定时器与SIGTERM的signalfd并启动其线程。
    // 须在注册服务前、在任何其他线程创建前由主线程调用一次。定时器创建失败时截止时间方式不保持电量，
    // 按正常方式充电。
    void StartTimer();

  private:
    void TimerLoop();
    bool ArmTimerLocked(int64_t atNs);
    void CancelDeadlineLocked();
    bool ReleaseHoldLocked();

    // 串行化多步EC节点写入与截止时间状态，避免get/dump读取到中间状态，
    // 也避免定时器线程与binder线程同时改写EC阈值。
    std::mutex mLock;
    ::android::base::unique_fd mTimerFd;
    ::android::base::unique_fd mSignalFd;
    ::android::base::unique_fd mEpollFd;
    // CLOCK_BOOTTIME纳秒，-1表示无。mDeadlineNs为截止时间，mReleaseNs为解除保持（或重试解除）的时间。
    int64_t mDeadlineNs = -1;
    int64_t mReleaseNs = -1;
    // 本进程写入过截止时间方式的保持，且尚未确认解除：只有此时才重试解除，SIGTERM时才需要解除。
    bool mHoldSet = false;
    // 本进程写入的保持区间的上限（区间为{mHoldLevel - 1, mHoldLevel}），仅供dump显示。
    int mHoldLevel = -1;
    // 解除失败后的下一次重试间隔，逐次加倍。
    int64_t mRetrySeconds = 0;
};

}  // namespace aidl::vendor::lineage::health
