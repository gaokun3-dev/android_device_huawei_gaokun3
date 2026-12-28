/*
 * USB Gadget HAL (android.hardware.usb.gadget IUsbGadget V2) for gaokun3.
 *
 * Manages /config/usb_gadget/g1 directly so Android 17's UsbHandlerHal and
 * userspace AOA daemon (aoad) work without any out-of-tree kernel f_accessory
 * patch. Supports ADB, MTP, PTP, RNDIS, MIDI, ACCESSORY (ffs.aoa), and CTRL
 * (ffs.ctrl).
 */
#pragma once

#include <aidl/android/hardware/usb/gadget/BnUsbGadget.h>
#include <aidl/android/hardware/usb/gadget/IUsbGadgetCallback.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include "MonitorFfs.h"

namespace aidl::android::hardware::usb::gadget {

class UsbGadget : public BnUsbGadget {
  public:
    UsbGadget();

    ::ndk::ScopedAStatus setCurrentUsbFunctions(
            int64_t in_functions,
            const std::shared_ptr<IUsbGadgetCallback>& in_callback,
            int64_t in_timeoutMs,
            int64_t in_transactionId) override;

    ::ndk::ScopedAStatus getCurrentUsbFunctions(
            const std::shared_ptr<IUsbGadgetCallback>& in_callback,
            int64_t in_transactionId) override;

    ::ndk::ScopedAStatus getUsbSpeed(
            const std::shared_ptr<IUsbGadgetCallback>& in_callback,
            int64_t in_transactionId) override;

    ::ndk::ScopedAStatus reset(
            const std::shared_ptr<IUsbGadgetCallback>& in_callback,
            int64_t in_transactionId) override;

    binder_status_t dump(int fd, const char** args, uint32_t numArgs) override;

  private:
    bool tearDownGadget();
    bool setupFunctions(int64_t functions, bool* hasFfs);

    std::mutex mLock;
    MonitorFfs mMonitorFfs;
    int64_t mCurrentUsbFunctions = 0;
    // Updated by MonitorFfs thread without taking mLock to avoid lock-order
    // inversion with MonitorFfs::reset()'s thread::join().
    std::atomic<bool> mCurrentUsbFunctionsApplied{false};
};

}  // namespace aidl::android::hardware::usb::gadget
