// boot_control HAL 的主机测试驱动。
//   driver nomisc <file>                                  造一份全零 misc（无 GK3 记录）
//   driver mkmisc <file> <streak> [event[:notified] ...]   造一份 64 KiB misc（GK3 记录在 8 KiB，事件 slot 1、aux 0）
//   driver s2set <file> key=val ...                       改记录的第二级版本块并重新封签：cur= trial= state=0|1|2
//                                                         left= slot=a|b|any req=<16 位十六进制> last=0|1|2
//   driver recver <file> <n>                              把记录的版本号改成 n 并重新封签（以后的格式）
//   driver dump <file>                                    打印 GK3 记录（含版本块与事件）
//   driver run                                            起线程、设触发属性、等 done，打印导出的属性（属性来自 GK3T_PROPS）
//                                                         有 GK3T_REQUEST=<req> 时 done 之后在同一进程里发这个请求
//   driver bli                                            只起启动管理器变量的线程，等 bli 导出后打印属性
//   driver request <req>                                  像 rc 那样设 request + ring=1，等 ack 并打印
//   driver shutdown                                       ShutdownMain()（sys.shutdown.requested 来自 GK3T_PROPS）
//   driver lockmisc <ms>                                  拿 LockMiscForOneShot 的锁、打印 locked、持有 ms 毫秒后退出
//   driver bcab <file> <a|b> <successful 0|1>             在 misc 里写安装器初始化的 bootloader_control（该槽 15/6），可标成功
//   driver bcb <file> <command>                           在 misc 开头写 BCB 的 command
//   driver s1 <file> <ESP 目录> [<aux>]                   模拟第一级：用 libgk3core 的 gk3_s1_decide 按记录与 ESP 上的登记文件
//                                                         决定加载哪个版本、写回记录；给了 aux 时首选的试启动版本"加载后返回"
//                                                         （按 aux 标失败），换下一个候选，再没有就按指针文件、目录扫描。
//                                                         打印 load=<版本|-> trial=<0|1> why=<gk3.s1why>
// 假 efivarfs（EfiVars.h 的 kEfiVarsDir 被 run.sh 换成测试目录）：
//   driver efv-set <name> <attr hex> <utf8>…              直接造文件：属性 + 各串的 UTF-16LE + 00 00（多个串 = 列表）
//   driver efv-set-u64 <name> <hex>                       造 LoaderFeatures 那样的 8 字节小端 u64（属性 0x06）
//   driver efv-hex <name>                                 文件内容的十六进制
//   driver efv-write|efv-delete|efv-read|efv-list|efv-u64|efv-mounted [name] [value]
//                                                         经 EfiVars 读写，最后一行打印 ioctl 桩的调用次数
#include <dirent.h>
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

#include "Bli.h"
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

static void PrintBli() {
    auto get = [](const std::string& k) {
        return android::base::GetProperty("vendor.gaokun3.bootentry." + k, "<unset>");
    };
    for (const char* k :
         {"bli", "self", "android", "entries", "menu_ok", "oneshot_ok", "default_ok", "default", "default_index"})
        printf("bootentry.%s=%s\n", k, get(k).c_str());
    for (int i = 0; i < 17; i++) {
        std::string v = get("entry." + std::to_string(i));
        if (v != "<unset>") printf("bootentry.entry.%d=%s\n", i, v.c_str());
    }
}

static gk3_ev_code Code(const char* n) {
    for (int c = 0; c <= GK3_EV_S2_FALLBACK; c++)
        if (!strcmp(gk3_ev_name((gk3_ev_code)c), n)) return (gk3_ev_code)c;
    fprintf(stderr, "unknown event %s\n", n);
    exit(2);
}

static void Load(const char* path, uint8_t* m) {
    FILE* f = fopen(path, "rb");
    if (!f || fread(m, 1, 65536, f) != 65536) { fprintf(stderr, "cannot read %s\n", path); exit(2); }
    fclose(f);
}
static void Save(const char* path, const uint8_t* m) {
    FILE* f = fopen(path, "wb"); fwrite(m, 1, 65536, f); fclose(f);
}

// 第一级的 dir_ok：EFI/gk3boot/<ver>/gk3boot.efi 存在且非空
static bool DirOk(void* ctx, const char* ver) {
    std::string p = std::string(static_cast<const char*>(ctx)) + "/EFI/gk3boot/" + ver + "/gk3boot.efi";
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static int S1(const char* misc, const char* esp, uint32_t fail_aux) {
    static uint8_t m[65536];
    uint8_t* rec = m + GK3_MISC_GK3_OFF;
    Load(misc, m);
    const gk3_err v = gk3_rec_validate(rec);
    bool rec_ok = v == GK3_OK;
    const bool rec_wr = v != GK3_EVERSION;
    gk3_s2req req;
    bool have_req = false;
    if (FILE* f = fopen((std::string(esp) + "/EFI/gk3boot/trial").c_str(), "rb")) {
        uint8_t buf[GK3_S2REQ_MAX + 1];
        size_t n = fread(buf, 1, sizeof buf, f);
        fclose(f);
        have_req = gk3_s2req_parse(buf, n, &req) == GK3_OK;
    }
    gk3_s1plan plan;
    gk3_s1_decide(rec, rec_ok, rec_wr, have_req ? &req : nullptr, DirOk, (void*)esp, &plan);
    if (plan.rec_write) {
        gk3_rec_seal(rec);
        Save(misc, m);
        rec_ok = true;
    }
    uint16_t why = plan.why;
    unsigned first = 0;
    if (fail_aux && plan.n && plan.c[0].kind == GK3_S1C_TRIAL) {
        if (gk3_s1_trial_failed(rec, fail_aux)) {
            gk3_rec_seal(rec);
            Save(misc, m);
        }
        why |= fail_aux == GK3_S2F_LOAD ? GK3_S1W_TRIAL_LOAD : GK3_S1W_TRIAL_RETURNED;
        first = 1;
    }
    std::string load;
    bool trial = false;
    if (first < plan.n) {
        load = plan.c[first].ver;
        trial = plan.c[first].kind == GK3_S1C_TRIAL;
    }
    if (load.empty()) {
        char cur[70] = "";
        if (FILE* f = fopen((std::string(esp) + "/EFI/gk3boot/current").c_str(), "rb")) {
            size_t n = fread(cur, 1, 64, f);
            fclose(f);
            cur[n] = 0;
            if (char* nl = strchr(cur, '\n')) *nl = 0;
        }
        if (gk3_s2_ver_ok(cur) && DirOk((void*)esp, cur)) {
            load = cur;
            why |= GK3_S1W_POINTER;
        }
    }
    if (load.empty()) {
        std::string best;
        std::string dir = std::string(esp) + "/EFI/gk3boot";
        if (DIR* d = opendir(dir.c_str())) {
            while (struct dirent* de = readdir(d)) {
                const char* n = de->d_name;
                if (!gk3_s2_ver_ok(n) || !DirOk((void*)esp, n) || gk3_s1_scan_skip(rec, rec_ok, have_req ? &req : nullptr, n))
                    continue;
                if (best.empty() || gk3_s2_ver_cmp(n, best.c_str()) > 0) best = n;
            }
            closedir(d);
        }
        if (!best.empty()) {
            load = best;
            why |= GK3_S1W_SCAN;
        }
    }
    char w[200] = "";
    gk3_s1why_format(why, w, sizeof w);
    printf("load=%s trial=%d why=%s\n", load.empty() ? "-" : load.c_str(), trial ? 1 : 0, w);
    return 0;
}

static void SetVer(char out[64], const char* v) {
    memset(out, 0, 64);
    strncpy(out, v, 63);
}

int main(int argc, char** argv) {
    static uint8_t m[65536];
    uint8_t* rec = m + GK3_MISC_GK3_OFF;
    if (argc >= 2 && !strncmp(argv[1], "efv-", 4)) return Efv(argc, argv);
    if (argc >= 3 && !strcmp(argv[1], "nomisc")) {
        Save(argv[2], m);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "mkmisc")) {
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
        Save(argv[2], m);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "s2set")) {
        Load(argv[2], m);
        gk3_s2rec s;
        gk3_rec_s2_get(rec, &s);
        if (!s.present) s.trial_slot = GK3_S2_SLOT_ANY;
        for (int i = 3; i < argc; i++) {
            const char* eq = strchr(argv[i], '=');
            if (!eq) return 2;
            std::string k(argv[i], eq - argv[i]);
            const char* v = eq + 1;
            if (k == "cur") SetVer(s.cur_ver, v);
            else if (k == "trial") SetVer(s.trial_ver, v);
            else if (k == "state") s.trial_state = (gk3_s2t)atoi(v);
            else if (k == "left") s.trial_left = (uint8_t)atoi(v);
            else if (k == "slot") s.trial_slot = !strcmp(v, "a") ? 0 : !strcmp(v, "b") ? 1 : GK3_S2_SLOT_ANY;
            else if (k == "req") s.req_id = strtoull(v, nullptr, 16);
            else if (k == "last") s.last_slot = (uint8_t)atoi(v);
            else return 2;
        }
        gk3_rec_s2_put(rec, &s);
        gk3_rec_seal(rec);
        Save(argv[2], m);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "recver")) {
        Load(argv[2], m);
        gk3_put_le16(rec + 4, (uint16_t)atoi(argv[3]));
        gk3_rec_seal(rec);
        Save(argv[2], m);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "dump")) {
        Load(argv[2], m);
        if (gk3_rec_validate(rec) != GK3_OK) { printf("record: invalid (%s)\n", gk3_strerror(gk3_rec_validate(rec))); return 0; }
        printf("record: valid streak=%u\n", gk3_rec_boot_streak(rec));
        gk3_s2rec s;
        gk3_rec_s2_get(rec, &s);
        static const char* const st[] = {"none", "pending", "failed"};
        if (!s.present)
            printf("s2: absent\n");
        else
            printf("s2: cur=%s state=%s trial=%s left=%u slot=%s req=%016llx last=%u\n", s.cur_ver, st[s.trial_state],
                   s.trial_ver, s.trial_left, s.trial_slot == 0 ? "a" : s.trial_slot == 1 ? "b" : "any",
                   (unsigned long long)s.req_id, s.last_slot);
        gk3_event ev[GK3_EV_N];
        uint32_t n = gk3_rec_events(rec, ev, GK3_EV_N);
        for (uint32_t i = 0; i < n && i < GK3_EV_N; i++)
            printf("  ev seq=%u %s slot=%u aux=%u notified=%d\n", ev[i].seq, gk3_ev_name((gk3_ev_code)ev[i].code),
                   ev[i].slot, ev[i].aux, ev[i].flags & 1);
        bool tail_ok = true;
        for (int i = 10240; i < 12288; i++) tail_ok &= m[i] == 0x5a;
        printf("tail bytes 10240..12287 preserved: %s\n", tail_ok ? "yes" : "NO");
        return 0;
    }
    if (argc >= 5 && !strcmp(argv[1], "bcab")) {
        Load(argv[2], m);
        unsigned slot = argv[3][0] == 'b';
        gk3_bcab_init_install(m + GK3_MISC_BCAB_OFF, slot);
        if (atoi(argv[4])) gk3_bcab_mark_successful(m + GK3_MISC_BCAB_OFF, slot);
        Save(argv[2], m);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "ota")) {   // ota <misc> <目标槽>：update_engine装好之后的setActiveBootSlot
        Load(argv[2], m);
        unsigned slot = argv[3][0] == 'b';
        gk3_bcab_set_active(m + GK3_MISC_BCAB_OFF, slot, !slot);
        Save(argv[2], m);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "bcb")) {
        Load(argv[2], m);
        memset(m, 0, 32);
        strncpy((char*)m, argv[3], 31);
        Save(argv[2], m);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "s1")) return S1(argv[2], argv[3], argc > 4 ? (uint32_t)atoi(argv[4]) : 0);
    if (argc >= 2 && !strcmp(argv[1], "bli")) {
        gaokun3::StartBli();
        for (int i = 0; i < 500 && android::base::GetProperty("vendor.gaokun3.bootentry.bli", "").empty(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        PrintBli();
        printf("ioctl get=%d set=%d\n", gk3t_getflags.load(), gk3t_setflags.load());
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "request")) {
        gaokun3::StartBli();
        const std::string before = android::base::GetProperty("vendor.gaokun3.bootentry.ack", "");
        // = android.hardware.boot-service.gaokun3.rc 的 on property:sys.gaokun3.bootreq=… 那两行
        android::base::SetProperty("vendor.gaokun3.bootentry.request", argv[2]);
        android::base::SetProperty("vendor.gaokun3.bootentry.ring", "1");
        for (int i = 0; i < 500 && android::base::GetProperty("vendor.gaokun3.bootentry.ack", "") == before; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        printf("ack=%s\n", android::base::GetProperty("vendor.gaokun3.bootentry.ack", "<none>").c_str());
        printf("ring=%s\n", android::base::GetProperty("vendor.gaokun3.bootentry.ring", "").c_str());
        PrintBli();
        printf("ioctl get=%d set=%d\n", gk3t_getflags.load(), gk3t_setflags.load());
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "lockmisc")) {
        android::base::unique_fd l = gaokun3::LockMiscForOneShot();
        printf("locked=%d\n", l.ok() ? 1 : 0);
        fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(atoi(argv[2])));
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "shutdown")) {
        int rc = gaokun3::ShutdownMain();
        alarm(0);
        printf("rc=%d\n", rc);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "run")) {
        gaokun3::StartBli();
        gaokun3::StartBootCompletedWorker();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        android::base::SetProperty("vendor.gaokun3.boot.done", "1");
        for (int i = 0; i < 500 && android::base::GetProperty("vendor.gaokun3.bootentry.done", "").empty(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (const char* rq = getenv("GK3T_REQUEST")) {
            android::base::SetProperty("vendor.gaokun3.bootentry.request", rq);
            android::base::SetProperty("vendor.gaokun3.bootentry.ring", "1");
            for (int i = 0; i < 500 && android::base::GetProperty("vendor.gaokun3.bootentry.ack", "").empty(); i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            printf("ack=%s\n", android::base::GetProperty("vendor.gaokun3.bootentry.ack", "<none>").c_str());
        }
        for (const char* k : {"version", "stage1", "event", "notify", "streak", "executor", "error", "done",
                              "via", "mode", "bypassed", "windows", "default_pending", "menu"})
            printf("bootentry.%s=%s\n", k,
                   android::base::GetProperty(std::string("vendor.gaokun3.bootentry.") + k, "<unset>").c_str());
        PrintBli();
        printf("mounts: ro=%d rw=%d\n", g_ro_mounts.load(), g_rw_mounts.load());
        return 0;
    }
    fprintf(stderr, "usage\n");
    return 2;
}
