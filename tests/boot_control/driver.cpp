// Gk3Boot.cpp 的主机测试驱动。
//   driver mkmisc <file> <streak> [event[:notified] ...]   造一份 64 KiB misc（GK3 记录在 8 KiB）
//   driver nomisc <file>                                  造一份全零 misc（无 GK3 记录）
//   driver dump <file>                                    打印 GK3 记录
//   driver run                                            起线程、设触发属性、等 done，打印导出的属性
//   driver recset <file> key=val ...                      S15：改记录 default_os= set_default= next= poweroff=0|1
//   driver request <req>                                  S15：像 rc 那样设 request + ring=1，等 ack 并打印
//   driver poweroff                                       S15：MarkPoweroffMain()（属性来自 GK3T_PROPS）
// 假 efivarfs（EfiVars.h 的 kEfiVarsDir 被 run.sh 换成测试目录）：
//   driver efv-set <name> <attr hex> <utf8>…              直接造文件：属性 + 各串的 UTF-16LE + 00 00（多个串 = 列表）
//   driver efv-set-u64 <name> <hex>                       造 LoaderFeatures 那样的 8 字节小端 u64（属性 0x06）
//   driver efv-hex <name>                                 文件内容的十六进制
//   driver efv-write|efv-delete|efv-read|efv-list|efv-u64|efv-mounted [name] [value]
//                                                         经 EfiVars 读写，最后一行打印 ioctl 桩的调用次数
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <android-base/properties.h>
#include <gk3core.h>

#include "EfiVars.h"
#include "Gk3Boot.h"

extern std::atomic<int> g_rw_mounts, g_ro_mounts;

static std::string EfvPath(const char* name) {
    return std::string(gaokun3::kEfiVarsDir) + "/" + name + "-" + gaokun3::kLoaderGuid;
}

// 测试用的变量文件与内核建的一样带 immutable（假 efivarfs 里 = 0444）
static void EfvPut(const char* name, const std::string& b) {
    std::string p = EfvPath(name);
    chmod(p.c_str(), 0644);
    FILE* f = fopen(p.c_str(), "wb"); fwrite(b.data(), 1, b.size(), f); fclose(f);
    chmod(p.c_str(), 0444);
}

// 测试数据里的串都是 ASCII 或 UTF-8；这里只按 UTF-8 解到 BMP（够测试用）
static std::u16string Utf8To16(const char* s) {
    std::u16string out;
    for (const unsigned char* p = (const unsigned char*)s; *p;) {
        unsigned c = *p++;
        if (c >= 0xe0 && p[0] && p[1]) { c = (c & 0x0f) << 12 | (p[0] & 0x3f) << 6 | (p[1] & 0x3f); p += 2; }
        else if (c >= 0xc0 && p[0]) { c = (c & 0x1f) << 6 | (p[0] & 0x3f); p += 1; }
        out.push_back((char16_t)c);
    }
    return out;
}

static int Efv(int argc, char** argv) {
    namespace ev = gaokun3::efivars;
    std::string cmd = argv[1];
    int rc = 0;
    if (cmd == "efv-set" && argc >= 4) {
        unsigned attr = strtoul(argv[3], nullptr, 16);
        std::string b;
        for (int i = 0; i < 4; i++) b.push_back((char)(attr >> (8 * i)));
        for (int i = 4; i < argc; i++) {
            for (char16_t c : Utf8To16(argv[i])) { b.push_back((char)(c & 0xff)); b.push_back((char)(c >> 8)); }
            b.append(2, '\0');
        }
        EfvPut(argv[2], b);
        return 0;
    }
    if (cmd == "efv-set-u64" && argc >= 4) {
        unsigned long long v = strtoull(argv[3], nullptr, 16);
        std::string b("\x06\0\0\0", 4);
        for (int i = 0; i < 8; i++) b.push_back((char)(v >> (8 * i)));
        EfvPut(argv[2], b);
        return 0;
    }
    if (cmd == "efv-hex" && argc >= 3) {
        FILE* f = fopen(EfvPath(argv[2]).c_str(), "rb");
        if (!f) { printf("absent\n"); return 0; }
        int c;
        while ((c = fgetc(f)) != EOF) printf("%02x", c);
        printf("\n");
        fclose(f);
        return 0;
    }
    if (cmd == "efv-write" && argc >= 4) {
        printf("ok=%d\n", ev::WriteString(argv[2], Utf8To16(argv[3])) ? 1 : 0);
    } else if (cmd == "efv-delete" && argc >= 3) {
        printf("ok=%d\n", ev::Delete(argv[2]) ? 1 : 0);
    } else if (cmd == "efv-read" && argc >= 3) {
        std::u16string v;
        bool ok = ev::ReadString(argv[2], &v);
        printf("ok=%d value=%s\n", ok ? 1 : 0, ev::ToUtf8(v).c_str());
    } else if (cmd == "efv-list" && argc >= 3) {
        std::vector<std::u16string> v;
        bool ok = ev::ReadStringList(argv[2], &v);
        printf("ok=%d n=%zu\n", ok ? 1 : 0, v.size());
        for (auto& s : v) printf("item=%s\n", ev::ToUtf8(s).c_str());
    } else if (cmd == "efv-u64" && argc >= 3) {
        uint64_t v = 0;
        bool ok = ev::ReadU64(argv[2], &v);
        printf("ok=%d value=0x%llx\n", ok ? 1 : 0, (unsigned long long)v);
    } else if (cmd == "efv-mounted") {
        printf("mounted=%d\n", ev::Mounted() ? 1 : 0);
    } else {
        rc = 2;
    }
    printf("ioctl get=%d set=%d\n", gk3t_getflags.load(), gk3t_setflags.load());
    return rc;
}

static gk3_ev_code Code(const char* n) {
    for (int c = 0; c <= GK3_EV_RECOVERY_LOOP; c++)
        if (!strcmp(gk3_ev_name((gk3_ev_code)c), n)) return (gk3_ev_code)c;
    fprintf(stderr, "unknown event %s\n", n);
    exit(2);
}

int main(int argc, char** argv) {
    if (argc >= 2 && !strncmp(argv[1], "efv-", 4)) return Efv(argc, argv);
    if (argc >= 3 && !strcmp(argv[1], "nomisc")) {
        static uint8_t m[65536];
        FILE* f = fopen(argv[2], "wb"); fwrite(m, 1, sizeof m, f); fclose(f);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "mkmisc")) {
        static uint8_t m[65536];
        uint8_t* rec = m + GK3_MISC_GK3_OFF;
        gk3_rec_init(rec);
        gk3_rec_set_boot_streak(rec, (uint8_t)atoi(argv[3]));
        for (int i = 4; i < argc; i++) {
            char n[64]; snprintf(n, sizeof n, "%s", argv[i]);
            char* colon = strchr(n, ':');
            if (colon) *colon = 0;
            uint32_t seq = gk3_rec_event_add(rec, Code(n), 1, 0);
            if (colon) gk3_rec_events_mark_notified(rec, seq);
        }
        gk3_rec_seal(rec);
        memset(m + 10240, 0x5a, 2048);  // 记录之后、同一 4 KiB 块里的字节：写回时必须原样保留
        FILE* f = fopen(argv[2], "wb"); fwrite(m, 1, sizeof m, f); fclose(f);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "dump")) {
        static uint8_t m[65536];
        FILE* f = fopen(argv[2], "rb"); fread(m, 1, sizeof m, f); fclose(f);
        uint8_t* rec = m + GK3_MISC_GK3_OFF;
        if (gk3_rec_validate(rec) != GK3_OK) { printf("record: invalid\n"); return 0; }
        printf("record: valid streak=%u next=%u set_default=%u default_os=%u clean_poweroff=%d\n",
               gk3_rec_boot_streak(rec), (unsigned)gk3_rec_next(rec, nullptr), (unsigned)gk3_rec_set_default_req(rec),
               (unsigned)gk3_rec_default_os(rec), gk3_rec_clean_poweroff(rec) ? 1 : 0);
        gk3_event ev[GK3_EV_N];
        uint32_t n = gk3_rec_events(rec, ev, GK3_EV_N);
        for (uint32_t i = 0; i < n; i++)
            printf("  ev seq=%u %s notified=%d\n", ev[i].seq, gk3_ev_name((gk3_ev_code)ev[i].code), ev[i].flags & 1);
        bool tail_ok = true;
        for (int i = 10240; i < 12288; i++) tail_ok &= m[i] == 0x5a;
        printf("tail bytes 10240..12287 preserved: %s\n", tail_ok ? "yes" : "NO");
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "recset")) {
        static uint8_t m[65536];
        FILE* f = fopen(argv[2], "rb"); fread(m, 1, sizeof m, f); fclose(f);
        uint8_t* rec = m + GK3_MISC_GK3_OFF;
        for (int i = 3; i < argc; i++) {
            const char* eq = strchr(argv[i], '=');
            if (!eq) return 2;
            int v = atoi(eq + 1);
            std::string k(argv[i], eq - argv[i]);
            if (k == "default_os") gk3_rec_put_default_os(rec, (gk3_os)v);
            else if (k == "set_default") gk3_rec_put_set_default_req(rec, (gk3_setdef)v);
            else if (k == "next") gk3_rec_set_next(rec, (gk3_next_kind)v, 0);
            else if (k == "poweroff") gk3_rec_set_flag(rec, GK3_REC_F_CLEAN_POWEROFF, v != 0);
            else return 2;
        }
        gk3_rec_seal(rec);
        f = fopen(argv[2], "wb"); fwrite(m, 1, sizeof m, f); fclose(f);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "request")) {
        gaokun3::StartBootCompletedWorker();
        const std::string before = android::base::GetProperty("vendor.gaokun3.bootentry.ack", "");
        // = android.hardware.boot-service.gaokun3.rc 的 on property:sys.gaokun3.bootreq=… 那两行
        android::base::SetProperty("vendor.gaokun3.bootentry.request", argv[2]);
        android::base::SetProperty("vendor.gaokun3.bootentry.ring", "1");
        for (int i = 0; i < 500 && android::base::GetProperty("vendor.gaokun3.bootentry.ack", "") == before; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        printf("ack=%s\n", android::base::GetProperty("vendor.gaokun3.bootentry.ack", "<none>").c_str());
        printf("ring=%s\n", android::base::GetProperty("vendor.gaokun3.bootentry.ring", "").c_str());
        printf("default_pending=%s\n", android::base::GetProperty("vendor.gaokun3.bootentry.default_pending", "<unset>").c_str());
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "poweroff")) {
        int rc = gaokun3::MarkPoweroffMain();
        alarm(0);
        printf("rc=%d\n", rc);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "run")) {
        gaokun3::StartBootCompletedWorker();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        android::base::SetProperty("vendor.gaokun3.boot.done", "1");
        for (int i = 0; i < 500 && android::base::GetProperty("vendor.gaokun3.bootentry.done", "").empty(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        for (const char* k : {"via", "event", "notify", "bypassed", "streak", "mode", "version", "error", "done",
                              "windows", "default", "default_pending", "menu"})
            printf("bootentry.%s=%s\n", k,
                   android::base::GetProperty(std::string("vendor.gaokun3.bootentry.") + k, "<unset>").c_str());
        printf("mounts: ro=%d rw=%d\n", g_ro_mounts.load(), g_rw_mounts.load());
        return 0;
    }
    fprintf(stderr, "usage\n");
    return 2;
}
