/*
 * 经efivarfs读写外层启动管理器的Boot Loader Interface变量（说明见EfiVars.h）。
 *
 * Copyright 2026 The gaokun-android contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "EfiVars.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include <android-base/logging.h>
#include <android-base/unique_fd.h>

namespace gaokun3 {
namespace efivars {
namespace {

using android::base::unique_fd;

std::string PathOf(const std::string& name) {
    return std::string(kEfiVarsDir) + "/" + name + "-" + kLoaderGuid;
}

// 读出文件里的全部字节（efivarfs每次read()都经GetVariable取整个变量，按偏移返回）。
bool Slurp(const std::string& path, std::string* out) {
    unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_RDONLY | O_CLOEXEC)));
    if (fd < 0) return false;
    out->clear();
    char buf[4096];
    for (;;) {
        ssize_t n = TEMP_FAILURE_RETRY(read(fd.get(), buf, sizeof(buf)));
        if (n < 0) return false;
        if (n == 0) return true;
        out->append(buf, static_cast<size_t>(n));
    }
}

// 改变文件的FS_IMMUTABLE_FL。文件不存在时*existed=false并返回true。
bool SetImmutable(const std::string& path, bool on, bool* existed) {
    *existed = false;
    unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_RDONLY | O_CLOEXEC)));
    if (fd < 0) {
        if (errno == ENOENT) return true;
        PLOG(ERROR) << "efivars: open " << path;
        return false;
    }
    *existed = true;
    int flags = 0;
    if (ioctl(fd.get(), FS_IOC_GETFLAGS, &flags) != 0) {
        PLOG(ERROR) << "efivars: FS_IOC_GETFLAGS " << path;
        return false;
    }
    const bool is_on = (flags & FS_IMMUTABLE_FL) != 0;
    if (is_on == on) return true;
    flags = on ? (flags | FS_IMMUTABLE_FL) : (flags & ~FS_IMMUTABLE_FL);
    if (ioctl(fd.get(), FS_IOC_SETFLAGS, &flags) != 0) {
        PLOG(ERROR) << "efivars: FS_IOC_SETFLAGS " << (on ? "+i " : "-i ") << path;
        return false;
    }
    return true;
}

std::u16string Units(const std::string& data) {
    std::u16string s;
    for (size_t i = 0; i + 1 < data.size(); i += 2)
        s.push_back(static_cast<char16_t>(static_cast<uint8_t>(data[i]) | static_cast<uint8_t>(data[i + 1]) << 8));
    return s;
}

}  // namespace

bool Mounted() {
    struct statfs sf;
    if (statfs(kEfiVarsDir, &sf) != 0) return false;
    return static_cast<unsigned long>(sf.f_type) == EFIVARFS_MAGIC;
}

bool Read(const std::string& name, uint32_t* attrs, std::string* data) {
    std::string raw;
    if (!Slurp(PathOf(name), &raw)) return false;
    if (raw.size() < 4) {
        errno = ENOENT;  // 空文件：尚未提交的变量
        return false;
    }
    *attrs = static_cast<uint32_t>(static_cast<uint8_t>(raw[0])) |
             static_cast<uint32_t>(static_cast<uint8_t>(raw[1])) << 8 |
             static_cast<uint32_t>(static_cast<uint8_t>(raw[2])) << 16 |
             static_cast<uint32_t>(static_cast<uint8_t>(raw[3])) << 24;
    data->assign(raw, 4, std::string::npos);
    return true;
}

bool ReadString(const std::string& name, std::u16string* out) {
    uint32_t attrs;
    std::string data;
    if (!Read(name, &attrs, &data) || data.size() % 2 != 0) return false;
    std::u16string s = Units(data);
    size_t nul = s.find(u'\0');
    if (nul != std::u16string::npos) s.resize(nul);
    if (s.empty()) return false;
    *out = s;
    return true;
}

bool ReadStringList(const std::string& name, std::vector<std::u16string>* out) {
    uint32_t attrs;
    std::string data;
    if (!Read(name, &attrs, &data) || data.size() % 2 != 0) return false;
    out->clear();
    std::u16string cur;
    for (char16_t c : Units(data)) {
        if (c != u'\0') {
            cur.push_back(c);
        } else if (!cur.empty()) {
            out->push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty()) out->push_back(cur);  // 最后一个串缺结尾NUL时照收
    return true;
}

bool ReadU64(const std::string& name, uint64_t* out) {
    uint32_t attrs;
    std::string data;
    if (!Read(name, &attrs, &data) || data.size() < 8) return false;
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | static_cast<uint8_t>(data[i]);
    *out = v;
    return true;
}

bool Write(const std::string& name, uint32_t attrs, const std::string& data) {
    const std::string path = PathOf(name);
    bool existed = false;
    if (!SetImmutable(path, false, &existed)) return false;
    std::string buf;
    buf.push_back(static_cast<char>(attrs & 0xff));
    buf.push_back(static_cast<char>(attrs >> 8 & 0xff));
    buf.push_back(static_cast<char>(attrs >> 16 & 0xff));
    buf.push_back(static_cast<char>(attrs >> 24 & 0xff));
    buf += data;
    bool ok = false;
    {
        unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644)));
        if (fd < 0) {
            PLOG(ERROR) << "efivars: open " << path << " for writing";
        } else {
            // efivarfs的每次write()就是一次SetVariable：属性与数据必须一次写完。
            ssize_t n = TEMP_FAILURE_RETRY(write(fd.get(), buf.data(), buf.size()));
            if (n != static_cast<ssize_t>(buf.size()))
                PLOG(ERROR) << "efivars: write " << path << " returned " << n << ", expected " << buf.size();
            else
                ok = true;
        }
    }
    if (ok) {
        uint32_t back_attrs = 0;
        std::string back;
        if (!Read(name, &back_attrs, &back) || (back_attrs & 0x7) != (attrs & 0x7) || back != data) {
            LOG(ERROR) << "efivars: " << name << " read back differs from what was written";
            ok = false;
        }
    }
    // 不论成败都把immutable设回去（新建的文件内核已经置上，这里只是确认）。
    bool exists_now = false;
    if (!SetImmutable(path, true, &exists_now) && ok) ok = false;
    return ok;
}

bool WriteString(const std::string& name, const std::u16string& value) {
    std::string data;
    for (char16_t c : value) {
        data.push_back(static_cast<char>(c & 0xff));
        data.push_back(static_cast<char>(c >> 8));
    }
    data.append(2, '\0');
    return Write(name, kEfiAttrNvBsRt, data);
}

bool Delete(const std::string& name) {
    const std::string path = PathOf(name);
    bool existed = false;
    if (!SetImmutable(path, false, &existed)) return false;
    if (!existed) return true;
    if (unlink(path.c_str()) != 0 && errno != ENOENT) {
        PLOG(ERROR) << "efivars: unlink " << path;
        bool again = false;
        SetImmutable(path, true, &again);
        return false;
    }
    struct stat st;
    if (stat(path.c_str(), &st) == 0) {
        LOG(ERROR) << "efivars: " << path << " still exists after unlink";
        return false;
    }
    if (errno != ENOENT) {
        PLOG(ERROR) << "efivars: stat " << path;
        return false;
    }
    return true;
}

std::string ToUtf8(const std::u16string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        uint32_t c = s[i];
        if (c >= 0xd800 && c <= 0xdbff && i + 1 < s.size() && s[i + 1] >= 0xdc00 && s[i + 1] <= 0xdfff) {
            c = 0x10000 + ((c - 0xd800) << 10) + (s[i + 1] - 0xdc00);
            i++;
        } else if (c >= 0xd800 && c <= 0xdfff) {
            c = 0xfffd;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xc0 | c >> 6));
            out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | c >> 12));
            out.push_back(static_cast<char>(0x80 | (c >> 6 & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | c >> 18));
            out.push_back(static_cast<char>(0x80 | (c >> 12 & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (c >> 6 & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
        }
    }
    return out;
}

std::u16string FromAscii(const std::string& s) {
    std::u16string out;
    for (unsigned char c : s) out.push_back(static_cast<char16_t>(c));
    return out;
}

}  // namespace efivars
}  // namespace gaokun3
