#pragma once
#include <unistd.h>
namespace android::base {
class unique_fd {
  public:
    // 与libbase的unique_fd_impl一致：缺省构造不是explicit，可移动、不可复制
    unique_fd() : fd_(-1) {}
    explicit unique_fd(int fd) : fd_(fd) {}
    unique_fd(unique_fd&& o) noexcept : fd_(o.release()) {}
    unique_fd& operator=(unique_fd&& o) noexcept {
        reset(o.release());
        return *this;
    }
    ~unique_fd() { if (fd_ >= 0) close(fd_); }
    int get() const { return fd_; }
    bool ok() const { return fd_ >= 0; }
    int release() {
        int f = fd_;
        fd_ = -1;
        return f;
    }
    void reset(int fd = -1) {
        if (fd_ >= 0) close(fd_);
        fd_ = fd;
    }
    operator int() const { return fd_; }
    unique_fd(const unique_fd&) = delete;
    unique_fd& operator=(const unique_fd&) = delete;
  private:
    int fd_;
};
}  // namespace android::base
