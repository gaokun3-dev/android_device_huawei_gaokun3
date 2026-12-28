#define LOG_TAG "gaokun3-usb-gadget"

#include "MonitorFfs.h"

#include <android/log.h>

#include <errno.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <chrono>
#include <cstring>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace aidl::android::hardware::usb::gadget {

namespace {

constexpr int kEpollMaxEvents = 4;
constexpr size_t kInotifyBufSize = 4096;
constexpr int64_t kDefaultTimeoutMs = 1000;
constexpr auto kPullUpDelay = std::chrono::milliseconds(100);

bool writeText(const char* path, const char* value) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        LOGE("open %s: %s", path, strerror(errno));
        return false;
    }
    const size_t len = strlen(value);
    const ssize_t n = TEMP_FAILURE_RETRY(write(fd, value, len));
    const int err = errno;
    close(fd);
    if (n < 0 || static_cast<size_t>(n) != len) {
        LOGE("write '%s' to %s: %s", value, path, strerror(err));
        return false;
    }
    return true;
}

bool addEpollFd(int epfd, int fd) {
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
        LOGE("epoll_ctl add fd %d: %s", fd, strerror(errno));
        return false;
    }
    return true;
}

}  // namespace

MonitorFfs::MonitorFfs(const char* udcName, const char* udcPath)
    : mUdcName(udcName), mUdcPath(udcPath) {
    mEpollFd = epoll_create1(EPOLL_CLOEXEC);
    mInotifyFd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    mEventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (mEpollFd < 0 || mInotifyFd < 0 || mEventFd < 0) {
        LOGE("failed to initialize MonitorFfs fds (epoll=%d inotify=%d event=%d errno=%d)",
             mEpollFd, mInotifyFd, mEventFd, errno);
        return;
    }
    addEpollFd(mEpollFd, mInotifyFd);
    addEpollFd(mEpollFd, mEventFd);
}

MonitorFfs::~MonitorFfs() {
    reset();
    if (mEpollFd >= 0) close(mEpollFd);
    if (mInotifyFd >= 0) close(mInotifyFd);
    if (mEventFd >= 0) close(mEventFd);
}

bool MonitorFfs::addWatchDir(const std::string& dir) {
    if (mInotifyFd < 0) return false;
    std::lock_guard<std::mutex> lock(mConfigLock);
    int wd = inotify_add_watch(mInotifyFd, dir.c_str(), IN_CREATE | IN_DELETE | IN_ATTRIB | IN_CLOSE_WRITE);
    if (wd < 0) {
        LOGE("inotify_add_watch %s: %s", dir.c_str(), strerror(errno));
        return false;
    }
    mWatchFds.push_back(wd);
    return true;
}

void MonitorFfs::addEndpoint(const std::string& ep) {
    std::lock_guard<std::mutex> lock(mConfigLock);
    mEndpoints.push_back(ep);
}

void MonitorFfs::setCallback(std::function<void(bool)> callback) {
    std::lock_guard<std::mutex> lock(mConfigLock);
    mCallback = std::move(callback);
}

bool MonitorFfs::allEndpointsReady() const {
    for (const std::string& ep : mEndpoints) {
        if (access(ep.c_str(), R_OK) != 0) return false;
    }
    return true;
}

bool MonitorFfs::tryPullUp() {
    if (!writeText(mUdcPath.c_str(), mUdcName.c_str())) return false;
    std::function<void(bool)> cb;
    {
        std::lock_guard<std::mutex> lock(mConfigLock);
        cb = mCallback;
    }
    if (cb) cb(true);
    {
        std::lock_guard<std::mutex> lock(mStateLock);
        mPulledUp = true;
    }
    mCv.notify_all();
    LOGI("gadget pulled up on %s", mUdcName.c_str());
    return true;
}

void MonitorFfs::monitorLoop() {
    bool needPullUp = true;
    auto lastDrop = std::chrono::steady_clock::now();

    // Check immediately before blocking in epoll_wait so pre-existing FFS
    // endpoints (aoad's ctrl/aoa, UsbDeviceManager's mtp/ptp) pull up at once.
    bool readyNow = false;
    {
        std::lock_guard<std::mutex> lock(mConfigLock);
        readyNow = allEndpointsReady();
    }
    if (readyNow) {
        if (tryPullUp()) needPullUp = false;
    } else {
        LOGI("waiting for FFS endpoints to become ready");
    }

    char buf[kInotifyBufSize] __attribute__((aligned(alignof(struct inotify_event))));
    epoll_event events[kEpollMaxEvents];

    while (mRunning.load()) {
        const int n = epoll_wait(mEpollFd, events, kEpollMaxEvents, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            LOGE("epoll_wait: %s", strerror(errno));
            break;
        }

        bool stop = false;
        bool fsChanged = false;
        for (int i = 0; i < n; ++i) {
            const int fd = events[i].data.fd;
            if (fd == mEventFd) {
                uint64_t val = 0;
                while (read(mEventFd, &val, sizeof(val)) > 0) {
                }
                stop = true;
            } else if (fd == mInotifyFd) {
                while (read(mInotifyFd, buf, sizeof(buf)) > 0) {
                    fsChanged = true;
                }
            }
        }
        if (stop) break;
        if (!fsChanged) continue;

        bool ready = false;
        {
            std::lock_guard<std::mutex> lock(mConfigLock);
            ready = allEndpointsReady();
        }
        if (!ready && !needPullUp) {
            needPullUp = true;
            lastDrop = std::chrono::steady_clock::now();
            std::function<void(bool)> cb;
            {
                std::lock_guard<std::mutex> lock(mConfigLock);
                cb = mCallback;
            }
            if (cb) cb(false);
        } else if (ready && needPullUp) {
            const auto elapsed = std::chrono::steady_clock::now() - lastDrop;
            if (elapsed < kPullUpDelay) {
                std::this_thread::sleep_for(kPullUpDelay - elapsed);
            }
            if (!mRunning.load()) break;
            if (tryPullUp()) {
                needPullUp = false;
            }
        }
    }
}

bool MonitorFfs::start() {
    if (mEpollFd < 0 || mInotifyFd < 0 || mEventFd < 0) return false;
    // Drain any stale wakeup signal left in eventfd.
    uint64_t val = 0;
    while (read(mEventFd, &val, sizeof(val)) > 0) {
    }
    {
        std::lock_guard<std::mutex> lock(mStateLock);
        mPulledUp = false;
    }
    mRunning.store(true);
    mThread = std::thread([this] { monitorLoop(); });
    return true;
}

bool MonitorFfs::waitForPullUp(int64_t timeoutMs) {
    const int64_t waitMs = timeoutMs > 0 ? timeoutMs : kDefaultTimeoutMs;
    std::unique_lock<std::mutex> lock(mStateLock);
    if (mPulledUp) return true;
    return mCv.wait_for(lock, std::chrono::milliseconds(waitMs), [this] { return mPulledUp; });
}

void MonitorFfs::reset() {
    mRunning.store(false);
    if (mEventFd >= 0) {
        const uint64_t one = 1;
        if (TEMP_FAILURE_RETRY(write(mEventFd, &one, sizeof(one))) < 0 && errno != EAGAIN) {
            LOGW("eventfd write: %s", strerror(errno));
        }
    }
    if (mThread.joinable()) {
        mThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(mConfigLock);
        for (int wd : mWatchFds) {
            if (mInotifyFd >= 0) inotify_rm_watch(mInotifyFd, wd);
        }
        mWatchFds.clear();
        mEndpoints.clear();
        mCallback = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(mStateLock);
        mPulledUp = false;
    }
}

}  // namespace aidl::android::hardware::usb::gadget
