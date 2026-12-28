/*
 * FunctionFS endpoint monitor for the gaokun3 IUsbGadget AIDL HAL.
 *
 * Unlike AOSP's legacy libusbconfigfs MonitorFfs, start() checks whether all
 * required endpoints are already present BEFORE waiting on inotify. This avoids
 * deadlocking when descriptors were written before setCurrentUsbFunctions() was
 * called (for example aoad's /dev/usb-ffs/{ctrl,aoa} or UsbDeviceManager's mtp).
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aidl::android::hardware::usb::gadget {

class MonitorFfs {
  public:
    MonitorFfs(const char* udcName, const char* udcPath);
    ~MonitorFfs();

    MonitorFfs(const MonitorFfs&) = delete;
    MonitorFfs& operator=(const MonitorFfs&) = delete;

    // Registers a FunctionFS directory to watch via inotify.
    bool addWatchDir(const std::string& dir);

    // Registers an endpoint path (e.g. /dev/usb-ffs/adb/ep1) that must be
    // readable before writing the UDC name.
    void addEndpoint(const std::string& ep);

    // Callback invoked on pull-up state changes. Must not acquire any lock held
    // across reset().
    void setCallback(std::function<void(bool)> callback);

    // Starts the monitor thread.
    bool start();

    // Waits until the gadget is pulled up or timeoutMs expires.
    bool waitForPullUp(int64_t timeoutMs);

    // Stops the monitor thread, clears all watches/endpoints, and resets state.
    void reset();

  private:
    bool allEndpointsReady() const;
    bool tryPullUp();
    void monitorLoop();

    const std::string mUdcName;
    const std::string mUdcPath;

    int mEpollFd = -1;
    int mInotifyFd = -1;
    int mEventFd = -1;

    std::mutex mConfigLock;
    std::vector<int> mWatchFds;
    std::vector<std::string> mEndpoints;
    std::function<void(bool)> mCallback;

    std::mutex mStateLock;
    std::condition_variable mCv;
    bool mPulledUp = false;

    std::atomic<bool> mRunning{false};
    std::thread mThread;
};

}  // namespace aidl::android::hardware::usb::gadget
