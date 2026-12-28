#define LOG_TAG "gaokun3-usb-gadget"

#include "UsbGadget.h"

#include <aidl/android/hardware/usb/gadget/GadgetFunction.h>
#include <aidl/android/hardware/usb/gadget/Status.h>
#include <aidl/android/hardware/usb/gadget/UsbSpeed.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace aidl::android::hardware::usb::gadget {

namespace {

using ::ndk::ScopedAStatus;

constexpr char kUdcName[] = "a600000.usb";
constexpr char kGadgetPath[] = "/config/usb_gadget/g1";
constexpr char kUdcPath[] = "/config/usb_gadget/g1/UDC";
constexpr char kVidPath[] = "/config/usb_gadget/g1/idVendor";
constexpr char kPidPath[] = "/config/usb_gadget/g1/idProduct";
constexpr char kDevClassPath[] = "/config/usb_gadget/g1/bDeviceClass";
constexpr char kDevSubClassPath[] = "/config/usb_gadget/g1/bDeviceSubClass";
constexpr char kDevProtocolPath[] = "/config/usb_gadget/g1/bDeviceProtocol";
constexpr char kConfigPath[] = "/config/usb_gadget/g1/configs/b.1";
constexpr char kConfigNamePath[] = "/config/usb_gadget/g1/configs/b.1/strings/0x409/configuration";
constexpr char kFunctionsPath[] = "/config/usb_gadget/g1/functions";
constexpr char kRndisPath[] = "/config/usb_gadget/g1/functions/rndis.gs4";
constexpr char kSpeedPath[] = "/sys/class/udc/a600000.usb/current_speed";
constexpr useconds_t kDisconnectWaitUs = 100000;

constexpr int64_t kSupportedMask =
        GadgetFunction::ADB |
        GadgetFunction::ACCESSORY |
        GadgetFunction::MTP |
        GadgetFunction::MIDI |
        GadgetFunction::PTP |
        GadgetFunction::RNDIS |
        GadgetFunction::CTRL;

struct UsbIdEntry {
    const char* vid;
    const char* pid;
    const char* configName;
};

using Dir = std::unique_ptr<DIR, decltype(&closedir)>;

bool writeAttr(const char* path, const char* value, bool logError = true) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        if (logError) LOGE("open %s: %s", path, strerror(errno));
        return false;
    }
    const size_t len = strlen(value);
    const ssize_t n = TEMP_FAILURE_RETRY(write(fd, value, len));
    const int err = errno;
    close(fd);
    if (n < 0 || static_cast<size_t>(n) != len) {
        if (logError) LOGE("write '%s' to %s: %s", value, path, strerror(err));
        return false;
    }
    return true;
}

std::string readAttr(const char* path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "";
    char buf[128];
    const ssize_t n = TEMP_FAILURE_RETRY(read(fd, buf, sizeof(buf) - 1));
    close(fd);
    if (n <= 0) return "";
    std::string s(buf, static_cast<size_t>(n));
    s = s.substr(0, s.find('\n'));
    while (!s.empty() && isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

bool unlinkFunctionLinks() {
    Dir dir(opendir(kConfigPath), closedir);
    if (!dir) {
        LOGE("opendir %s: %s", kConfigPath, strerror(errno));
        return false;
    }
    bool ok = true;
    while (dirent* ent = readdir(dir.get())) {
        if (ent->d_name[0] != 'f' || !isdigit(static_cast<unsigned char>(ent->d_name[1]))) {
            continue;
        }
        std::string fullPath = std::string(kConfigPath) + "/" + ent->d_name;
        if (unlink(fullPath.c_str()) != 0) {
            LOGE("unlink %s: %s", fullPath.c_str(), strerror(errno));
            ok = false;
        }
    }
    return ok;
}

bool linkFunction(const char* name, int index) {
    std::string target = std::string(kFunctionsPath) + "/" + name;
    std::string linkPath = std::string(kConfigPath) + "/f" + std::to_string(index);
    if (symlink(target.c_str(), linkPath.c_str()) != 0) {
        LOGE("symlink %s -> %s: %s", linkPath.c_str(), target.c_str(), strerror(errno));
        return false;
    }
    return true;
}

bool lookupUsbId(int64_t functions, UsbIdEntry* out) {
    const int64_t primary = functions & ~GadgetFunction::CTRL;
    switch (primary) {
        case GadgetFunction::NONE:
            *out = {"0x18D1", "0x4EE0", "ctrl"};
            return true;
        case GadgetFunction::MTP:
            *out = {"0x18D1", "0x4EE1", "mtp"};
            return true;
        case GadgetFunction::MTP | GadgetFunction::ADB:
            *out = {"0x18D1", "0x4EE2", "mtp_adb"};
            return true;
        case GadgetFunction::RNDIS:
            *out = {"0x18D1", "0x4EE3", "rndis"};
            return true;
        case GadgetFunction::RNDIS | GadgetFunction::ADB:
            *out = {"0x18D1", "0x4EE4", "rndis_adb"};
            return true;
        case GadgetFunction::PTP:
            *out = {"0x18D1", "0x4EE5", "ptp"};
            return true;
        case GadgetFunction::PTP | GadgetFunction::ADB:
            *out = {"0x18D1", "0x4EE6", "ptp_adb"};
            return true;
        case GadgetFunction::ADB:
            *out = {"0x18D1", "0x4EE7", "adb"};
            return true;
        case GadgetFunction::MIDI:
            *out = {"0x18D1", "0x4EE8", "midi"};
            return true;
        case GadgetFunction::MIDI | GadgetFunction::ADB:
            *out = {"0x18D1", "0x4EE9", "midi_adb"};
            return true;
        case GadgetFunction::ACCESSORY:
            *out = {"0x18D1", "0x2D00", "accessory"};
            return true;
        case GadgetFunction::ACCESSORY | GadgetFunction::ADB:
            *out = {"0x18D1", "0x2D01", "accessory_adb"};
            return true;
        default:
            return false;
    }
}

UsbSpeed parseUsbSpeed(const std::string& raw) {
    if (raw == "low-speed") return UsbSpeed::LOWSPEED;
    if (raw == "full-speed") return UsbSpeed::FULLSPEED;
    if (raw == "high-speed") return UsbSpeed::HIGHSPEED;
    if (raw == "super-speed") return UsbSpeed::SUPERSPEED;
    if (raw == "super-speed-plus") return UsbSpeed::SUPERSPEED_10Gb;
    return UsbSpeed::UNKNOWN;
}

void notifySetFunctions(const std::shared_ptr<IUsbGadgetCallback>& cb,
                        int64_t functions,
                        Status status,
                        int64_t transactionId) {
    if (!cb) return;
    ScopedAStatus ret = cb->setCurrentUsbFunctionsCb(functions, status, transactionId);
    if (!ret.isOk()) {
        LOGE("setCurrentUsbFunctionsCb failed: %s", ret.getDescription().c_str());
    }
}

}  // namespace

UsbGadget::UsbGadget() : mMonitorFfs(kUdcName, kUdcPath) {}

bool UsbGadget::tearDownGadget() {
    mMonitorFfs.reset();
    // Empty string unbinds on mainline configfs (and also works with ec-usb/0012).
    // Ignore errors here when the gadget is already unbound or the UDC is absent.
    if (!writeAttr(kUdcPath, "", false)) {
        LOGI("gadget unbind skipped or already unbound (UDC=%s)", readAttr(kUdcPath).c_str());
    }
    writeAttr(kDevClassPath, "0", false);
    writeAttr(kDevSubClassPath, "0", false);
    writeAttr(kDevProtocolPath, "0", false);
    const bool unlinked = unlinkFunctionLinks();
    if (rmdir(kRndisPath) != 0 && errno != ENOENT) {
        LOGW("rmdir %s: %s", kRndisPath, strerror(errno));
    }
    return unlinked;
}

bool UsbGadget::setupFunctions(int64_t functions, bool* hasFfs) {
    int idx = 1;
    *hasFfs = false;

    // Link in strict order: primary data function (f1), ADB (f2), CTRL last.
    if ((functions & GadgetFunction::MTP) != 0) {
        if (!linkFunction("ffs.mtp", idx++)) return false;
        if (!mMonitorFfs.addWatchDir("/dev/usb-ffs/mtp")) return false;
        mMonitorFfs.addEndpoint("/dev/usb-ffs/mtp/ep1");
        mMonitorFfs.addEndpoint("/dev/usb-ffs/mtp/ep2");
        mMonitorFfs.addEndpoint("/dev/usb-ffs/mtp/ep3");
        *hasFfs = true;
    } else if ((functions & GadgetFunction::PTP) != 0) {
        if (!linkFunction("ffs.ptp", idx++)) return false;
        if (!mMonitorFfs.addWatchDir("/dev/usb-ffs/ptp")) return false;
        mMonitorFfs.addEndpoint("/dev/usb-ffs/ptp/ep1");
        mMonitorFfs.addEndpoint("/dev/usb-ffs/ptp/ep2");
        mMonitorFfs.addEndpoint("/dev/usb-ffs/ptp/ep3");
        *hasFfs = true;
    } else if ((functions & GadgetFunction::RNDIS) != 0) {
        if (mkdir(kRndisPath, 0770) != 0 && errno != EEXIST) {
            LOGE("mkdir %s: %s", kRndisPath, strerror(errno));
            return false;
        }
        // Match Windows 10/11 built-in RNDIS driver (E0/01/03 without 0x prefix;
        // kernel sscanf("%02hhx") truncates 0x-prefixed values to 0) and keep
        // interface name rndis%d out of EthernetService's (eth|usb)\d+ regex.
        if (!writeAttr("/config/usb_gadget/g1/functions/rndis.gs4/class", "e0") ||
            !writeAttr("/config/usb_gadget/g1/functions/rndis.gs4/subclass", "01") ||
            !writeAttr("/config/usb_gadget/g1/functions/rndis.gs4/protocol", "03") ||
            !writeAttr("/config/usb_gadget/g1/functions/rndis.gs4/ifname", "rndis%d") ||
            !linkFunction("rndis.gs4", idx++)) {
            return false;
        }
    } else if ((functions & GadgetFunction::MIDI) != 0) {
        if (!linkFunction("midi.gs5", idx++)) return false;
    } else if ((functions & GadgetFunction::ACCESSORY) != 0) {
        if (!linkFunction("ffs.aoa", idx++)) return false;
        if (!mMonitorFfs.addWatchDir("/dev/usb-ffs/aoa")) return false;
        mMonitorFfs.addEndpoint("/dev/usb-ffs/aoa/ep1");
        mMonitorFfs.addEndpoint("/dev/usb-ffs/aoa/ep2");
        *hasFfs = true;
    }

    if ((functions & GadgetFunction::ADB) != 0) {
        if (!linkFunction("ffs.adb", idx++)) return false;
        if (!mMonitorFfs.addWatchDir("/dev/usb-ffs/adb")) return false;
        mMonitorFfs.addEndpoint("/dev/usb-ffs/adb/ep1");
        mMonitorFfs.addEndpoint("/dev/usb-ffs/adb/ep2");
        *hasFfs = true;
    }

    if ((functions & GadgetFunction::CTRL) != 0) {
        if (!linkFunction("ffs.ctrl", idx++)) return false;
        if (!mMonitorFfs.addWatchDir("/dev/usb-ffs/ctrl")) return false;
        mMonitorFfs.addEndpoint("/dev/usb-ffs/ctrl/ep1");
        mMonitorFfs.addEndpoint("/dev/usb-ffs/ctrl/ep2");
        *hasFfs = true;
    }

    return true;
}

ScopedAStatus UsbGadget::setCurrentUsbFunctions(
        int64_t in_functions,
        const std::shared_ptr<IUsbGadgetCallback>& in_callback,
        int64_t in_timeoutMs,
        int64_t in_transactionId) {
    std::lock_guard<std::mutex> lock(mLock);

    if ((in_functions & ~kSupportedMask) != 0) {
        LOGW("unsupported USB functions bitmask: 0x%llx",
             static_cast<unsigned long long>(in_functions));
        notifySetFunctions(in_callback, in_functions, Status::CONFIGURATION_NOT_SUPPORTED,
                           in_transactionId);
        return ScopedAStatus::ok();
    }

    UsbIdEntry id{};
    if (in_functions != GadgetFunction::NONE && !lookupUsbId(in_functions, &id)) {
        LOGW("unsupported USB function combination: 0x%llx",
             static_cast<unsigned long long>(in_functions));
        notifySetFunctions(in_callback, in_functions, Status::CONFIGURATION_NOT_SUPPORTED,
                           in_transactionId);
        return ScopedAStatus::ok();
    }

    const bool wasApplied = mCurrentUsbFunctionsApplied.load();
    mCurrentUsbFunctions = in_functions;
    mCurrentUsbFunctionsApplied.store(false);

    if (!tearDownGadget()) {
        notifySetFunctions(in_callback, in_functions, Status::ERROR, in_transactionId);
        return ScopedAStatus::ok();
    }

    if (in_functions == GadgetFunction::NONE) {
        mCurrentUsbFunctionsApplied.store(true);
        notifySetFunctions(in_callback, in_functions, Status::SUCCESS, in_transactionId);
        return ScopedAStatus::ok();
    }

    if (wasApplied) {
        usleep(kDisconnectWaitUs);
    }

    if (!writeAttr(kVidPath, id.vid) ||
        !writeAttr(kPidPath, id.pid) ||
        !writeAttr(kConfigNamePath, id.configName)) {
        notifySetFunctions(in_callback, in_functions, Status::ERROR, in_transactionId);
        return ScopedAStatus::ok();
    }

    bool hasFfs = false;
    if (!setupFunctions(in_functions, &hasFfs)) {
        tearDownGadget();
        notifySetFunctions(in_callback, in_functions, Status::ERROR, in_transactionId);
        return ScopedAStatus::ok();
    }

    LOGI("applying USB config '%s' (0x%llx, %s:%s, ffs=%d)",
         id.configName, static_cast<unsigned long long>(in_functions),
         id.vid, id.pid, hasFfs ? 1 : 0);

    if (!hasFfs) {
        const bool ok = writeAttr(kUdcPath, kUdcName);
        mCurrentUsbFunctionsApplied.store(ok);
        notifySetFunctions(in_callback, in_functions, ok ? Status::SUCCESS : Status::ERROR,
                           in_transactionId);
        return ScopedAStatus::ok();
    }

    mMonitorFfs.setCallback([this](bool applied) {
        mCurrentUsbFunctionsApplied.store(applied);
    });
    if (!mMonitorFfs.start()) {
        notifySetFunctions(in_callback, in_functions, Status::ERROR, in_transactionId);
        return ScopedAStatus::ok();
    }

    const bool applied = mMonitorFfs.waitForPullUp(in_timeoutMs);
    if (!applied) {
        LOGW("timed out waiting for FFS endpoints for '%s' (timeout=%lld ms)",
             id.configName, static_cast<long long>(in_timeoutMs));
    }
    notifySetFunctions(in_callback, in_functions, applied ? Status::SUCCESS : Status::ERROR,
                       in_transactionId);
    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::getCurrentUsbFunctions(
        const std::shared_ptr<IUsbGadgetCallback>& in_callback,
        int64_t in_transactionId) {
    if (!in_callback) {
        return ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    int64_t functions = 0;
    bool applied = false;
    {
        std::lock_guard<std::mutex> lock(mLock);
        functions = mCurrentUsbFunctions;
        applied = mCurrentUsbFunctionsApplied.load();
    }
    ScopedAStatus ret = in_callback->getCurrentUsbFunctionsCb(
            functions, applied ? Status::FUNCTIONS_APPLIED : Status::FUNCTIONS_NOT_APPLIED,
            in_transactionId);
    if (!ret.isOk()) {
        LOGE("getCurrentUsbFunctionsCb failed: %s", ret.getDescription().c_str());
    }
    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::getUsbSpeed(
        const std::shared_ptr<IUsbGadgetCallback>& in_callback,
        int64_t in_transactionId) {
    const std::string raw = readAttr(kSpeedPath);
    const UsbSpeed speed = parseUsbSpeed(raw);
    if (in_callback) {
        ScopedAStatus ret = in_callback->getUsbSpeedCb(speed, in_transactionId);
        if (!ret.isOk()) {
            LOGE("getUsbSpeedCb failed: %s", ret.getDescription().c_str());
        }
    }
    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::reset(
        const std::shared_ptr<IUsbGadgetCallback>& in_callback,
        int64_t in_transactionId) {
    std::lock_guard<std::mutex> lock(mLock);
    LOGI("resetting USB gadget");
    writeAttr(kUdcPath, "", false);
    usleep(kDisconnectWaitUs);
    bool ok = true;
    if (mCurrentUsbFunctions != GadgetFunction::NONE && mCurrentUsbFunctionsApplied.load()) {
        ok = writeAttr(kUdcPath, kUdcName);
    }
    if (in_callback) {
        ScopedAStatus ret = in_callback->resetCb(ok ? Status::SUCCESS : Status::ERROR,
                                                 in_transactionId);
        if (!ret.isOk()) {
            LOGE("resetCb failed: %s", ret.getDescription().c_str());
        }
    }
    return ScopedAStatus::ok();
}

binder_status_t UsbGadget::dump(int fd, const char** /*args*/, uint32_t /*numArgs*/) {
    std::string out;
    {
        std::lock_guard<std::mutex> lock(mLock);
        const std::string udc = readAttr(kUdcPath);
        const std::string speed = readAttr(kSpeedPath);
        out = "gadget: " + std::string(kGadgetPath) +
              "\nfunctions: 0x" +
              [this] {
                  char hex[32];
                  snprintf(hex, sizeof(hex), "%llx",
                           static_cast<unsigned long long>(mCurrentUsbFunctions));
                  return std::string(hex);
              }() +
              "\napplied: " + (mCurrentUsbFunctionsApplied.load() ? "yes" : "no") +
              "\nUDC: " + (udc.empty() ? "unbound" : udc) +
              "\nspeed: " + (speed.empty() ? "unknown" : speed) + "\n";
    }
    if (write(fd, out.data(), out.size()) < 0) return -errno;
    return STATUS_OK;
}

}  // namespace aidl::android::hardware::usb::gadget

int main() {
    using ::aidl::android::hardware::usb::gadget::UsbGadget;

    ABinderProcess_setThreadPoolMaxThreadCount(0);
    std::shared_ptr<UsbGadget> gadget = ::ndk::SharedRefBase::make<UsbGadget>();
    const std::string instance = std::string(UsbGadget::descriptor) + "/default";
    binder_exception_t err = AServiceManager_addService(gadget->asBinder().get(), instance.c_str());
    if (err != EX_NONE) {
        LOGE("registering %s failed: %d", instance.c_str(), err);
        return 1;
    }
    LOGI("registered %s", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 1;  // not reached
}
