#!/bin/bash
# OTA postinstall（device/huawei/gaokun3/bin/gaokun3-ota-postinstall.sh）的离线测试。
#
#   bash tests/postinstall/run.sh
#
# 做法（harness.sh）：脚本原样拷出来，只把 /dev/block/by-name/、/dev/urandom、/mnt/gaokun3_ota_esp、/mnt/gaokun3_esp_probe
# 换成测试目录；mount / umount / df / stat / sync / toybox 用桩（mount 不真挂，ESP 就是个目录），解包器换成写死内容的桩，
# /dev/urandom 默认读出 01 23 45 67 89 ab cd ef（登记文件的 id 因此是 0123456789abcdef）。sync 与 mv 的桩把调用顺序记进
# ops.log，synced 据此检查 ESP 上改名的每个 .new 都在写好之后、改名之前 sync 过（N1、O1、O6b、R1–R3）。
# 每个场景用 mksh（设备上的 /system/bin/sh 是 mksh）、dash、ksh 各跑一遍 —— 找不到的 shell 跳过。
# GK3_PI_SHELLS="…" 换一组（可以是绝对路径，例如一个把脚本交给容器里 busybox sh 的包装脚本）。
#
# D：旧布局选直连条目（只认 <32 位 hex>-android-<槽>.conf 且 linux 行恰为 /<同一 mid>/android/slot_<槽>/Image）、
#    force_normal_boot 与直连条目改名失败。
# N：新布局（版本目录 + 登记文件的格式与字节、同版本不登记、ESP 上已有同一版本串的另一个构建时不覆盖也不登记、缺少的文件
#    补写、写失败中止）。
# O：旧布局迁移（指针文件取旧入口条目 efi 行的版本、只在没有或无效时写、所指的二进制不认得 recovery 放在 boot 里时不写；
#    第一级只在没有时写，gk3-android.conf 只在没有或不能经第一级启动时写（判定用例在 tests/boot_control/android-entry-cases.sh，
#    与 HAL 的测试共用）；旧入口条目只换 efi 行、删 version 行；带计数的改名；off 模式两槽新建；
#    删 .staged；指针、登记文件与第一级都早于改写；写失败中止且不改写旧条目；重复运行幂等）。
# R：救援条目。T：loader.conf 一概不改（迁移之后只由 HAL 删我们写的 default 行）。
# X（先运行过 tests/boot_control/run.sh 才有）：postinstall 的输出 → 第一级采纳登记（boot_control 测试程序的 s1，用 libgk3core
#    的 gk3_s1_decide）→ HAL 开机完成 → 提交与清理之后的 ESP 逐项比对；试启动失败之后 HAL 删除它的目录，再失败一次时第一级
#    停在终止路径、不经扫描加载先前失败的版本；ESP 上的当前版本与 ROM 带的版本串相同、构建不同时，第一级照旧加载原来那份。
#    misc 用 gk3boot 的 gk3-misc init 初始化、dump 检查。
#
# ⚠️ 测的是 shell 逻辑：真 vfat、toybox 的各命令细节、SELinux（postinstall 跑在旧槽策略下）要上机看。
set -u
H=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TO=${GK3_TEST_OUT:-${TMPDIR:-/tmp}/gaokun3-tests}            # 与 boot_control/run.sh 相同
export GK3_PI_WORK=$TO/postinstall
P=$GK3_PI_WORK; rm -rf "$P"; mkdir -p "$P"
# vendor 里的 gk3boot：第二级（认得第一级与 recovery 放在 boot 里的结构）、第一级、执行端
EFI=$P/fake.efi; { printf 'MZ'; head -c 3000 /dev/zero | tr '\0' x; printf 'gk3.s1abi= androidboot.force_normal_boot'; } > "$EFI"
EFI2=$P/fake2.efi; { printf 'MZ'; head -c 3000 /dev/zero | tr '\0' z; printf 'gk3.s1abi= androidboot.force_normal_boot'; } > "$EFI2"
STAGE1=$P/fake-stage1.efi; { printf 'MZ'; head -c 2000 /dev/zero | tr '\0' s; printf 'gk3boot-stage1 0.4.0'; } > "$STAGE1"
FB=$P/fake-fastboot.img; { printf '\037\213\010'; head -c 65536 /dev/zero | tr '\0' f; } > "$FB"
# 0.3.0 的第二级：认得 recovery 放在 boot 里（EFIRAB）与不认得的（EFIOLD）
EFIRAB=$P/old-rab.efi; { printf 'MZ'; head -c 3000 /dev/zero | tr '\0' y; printf 'androidboot.force_normal_boot'; } > "$EFIRAB"
EFIOLD=$P/old.efi; { printf 'MZ'; head -c 3000 /dev/zero | tr '\0' o; } > "$EFIOLD"
V1=0.4.0; V0=0.3.0
MID=8a29534fa802480d9fbb71aa18c01d7b; MID2=0123456789abcdef0123456789abcdef
E=$P/run/esp/loader/entries; GD=$P/run/esp/EFI/gk3boot
ANDROID_ENTRY='title      Android
sort-key   0gk3
efi        /EFI/gk3boot/gk3boot.efi
'
PASS=0; FAIL=0
ok()  { echo "    ✓ $*"; PASS=$((PASS+1)); }
bad() { echo "    ✗ $*"; FAIL=$((FAIL+1)); }
chk() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
md5q() { if command -v md5 >/dev/null; then md5 -q "$1"; else md5sum "$1" | cut -d' ' -f1; fi; }
vendor() {   # vendor <场景> <版本|空> [第一级 yes|no] [执行端 yes|no]：vendor 里的 boot/gk3boot/
    rm -rf "$P/sc-$1/vendor"; [ -n "$2" ] || return 0
    mkdir -p "$P/sc-$1/vendor/boot/gk3boot"; cp "$EFI" "$P/sc-$1/vendor/boot/gk3boot/gk3boot.efi"; echo "$2" > "$P/sc-$1/vendor/boot/gk3boot/version"
    [ "${3:-yes}" = yes ] && cp "$STAGE1" "$P/sc-$1/vendor/boot/gk3boot/gk3boot-stage1.efi"
    [ "${4:-yes}" = yes ] && cp "$FB" "$P/sc-$1/vendor/boot/gk3boot/fastboot.img"
    return 0
}
sc() {   # sc <名字> <vendor 版本或空>：旧布局（安装器装出来的直连条目与内核副本）
    S=$P/sc-$1; rm -rf "$S"; mkdir -p "$S"; bash "$H/mkesp.sh" "$S"; vendor "$1" "$2"
}
scn() {   # scn <名字> <vendor 版本或空> <ESP 上的当前版本>：新布局（安装器装的第一级、版本目录、current、gk3-android.conf）
    S=$P/sc-$1; rm -rf "$S"; mkdir -p "$S/esp/loader/entries" "$S/esp/EFI/gk3boot/$3" "$S/esp/EFI/BOOT"
    printf 'MZvisor' > "$S/esp/EFI/BOOT/BOOTAA64.EFI"; cp "$STAGE1" "$S/esp/EFI/gk3boot/gk3boot.efi"
    cp "$EFI2" "$S/esp/EFI/gk3boot/$3/gk3boot.efi"; cp "$FB" "$S/esp/EFI/gk3boot/$3/fastboot.img"
    printf '%s\n' "$3" > "$S/esp/EFI/gk3boot/current"; printf '%s' "$ANDROID_ENTRY" > "$S/esp/loader/entries/gk3-android.conf"
    vendor "$1" "$2"
}
oldent() {   # oldent <场景> <文件名> <版本> <槽> [第二级 rab|old]：0.3.0 部署的旧入口条目，与它的版本目录
    S=$P/sc-$1; mkdir -p "$S/esp/EFI/gk3boot/$3"
    [ -f "$S/esp/EFI/gk3boot/$3/gk3boot.efi" ] || cp "$([ "${5:-rab}" = rab ] && echo "$EFIRAB" || echo "$EFIOLD")" "$S/esp/EFI/gk3boot/$3/gk3boot.efi"
    printf 'title      Android\nversion    gk3boot-%s\nsort-key   0gk3\nefi        /EFI/gk3boot/%s/gk3boot.efi\noptions    gk3.observe=0 gk3.hint=%s gk3.dispatch=1\n' "$3" "$3" "$4" > "$S/esp/loader/entries/$2"
}
migrated() {   # 旧入口条目改写之后的正文（只换 efi 行、删 version 行）
    printf 'title      Android\nsort-key   0gk3\nefi        /EFI/gk3boot/gk3boot.efi\noptions    gk3.observe=0 gk3.hint=%s gk3.dispatch=1\n' "$1"
}
go() {   # go <场景> [目标槽 0|1]（其余经环境变量交给 harness）
    OUT=$(bash "$H/harness.sh" "$SH" "$P/sc-$1" "${2:-1}" 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
}
gk() { (cd "$E" && LC_ALL=C ls | grep -E '^gk3' | tr '\n' ' '); }
gls() { (cd "$GD" && LC_ALL=C ls | tr '\n' ' '); }
same() { cmp -s "$1" "$2"; }
snap() { (cd "$1" && find . -type f | LC_ALL=C sort | while read -r f; do echo "$(md5q "$f") $f"; done); }
TRIAL1="GK3TRIAL 1
version=$V1
slot=b
tries=3
id=0123456789abcdef"
noleft() { ! find "$P/run/esp" -name '*.new' | grep -q .; }
# ESP 上改名的每个 .new（版本目录、指针、登记文件、第一级、gk3*.conf，以及旧布局的直连条目与救援条目），之前都有一次 sync
# 已经看到它、内容与改名时相同（写好之后、改名之前 sync 过；harness 的 sync 桩与 mv 桩记在 ops.log）。打印这样的改名有几次；
# 有没 sync 过的，先打印"unsynced <目标>"。
synced() {
    awk '$1 == "new" { seen[$2 " " $3 " " $4] = 1; next }
         $1 == "mv" && $2 ~ /\.new$/ {
             n++; if (!(($2 " " $4 " " $5) in seen)) print "unsynced " $3 }
         END { print n + 0 }' "$P/run/ops.log"
}
# gk3-android.conf 的判定用例（与 tests/boot_control/run.sh 的 M3b 共用）
. "$H/../boot_control/android-entry-cases.sh"
mkdir -p "$P/entry-cases"; CASES=()   # 不用 mapfile：bash 3.2（macOS 自带的 /bin/bash）没有它
while IFS= read -r c; do CASES+=("$c"); done < <(entry_cases "$P/entry-cases")
[ "${#CASES[@]}" -ge 30 ] || { echo "O6b 的用例表没有生成（${#CASES[@]} 项）"; exit 1; }

for SH in ${GK3_PI_SHELLS:-mksh dash ksh}; do
command -v "$SH" >/dev/null || { echo "════════ ${SH}：没装，跳过"; continue; }
echo "════════ $SH"

echo "  D1 旧布局：直连 a/b + 一个前缀多一位的假直连条目（只认 <32 位 hex>）⇒ 选中 $MID-android-b.conf"
sc d1 "$V1"
cp "$P/sc-d1/esp/loader/entries/$MID-android-b.conf" "$P/sc-d1/esp/loader/entries/X$MID-android-b.conf"
go d1
chk "RC=0、选中的是直连条目" '[ "$RC" = 0 ] && echo "$OUT" | grep -q "entry = $MID-android-b.conf"'
chk "直连条目options同步（旧结构的ramdisk：不加force_normal_boot）、内核写进slot_b" 'grep -qx "options    console=tty0 foo=bar androidboot.slot_suffix=_b" "$E/$MID-android-b.conf" && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = IMAGE ]'

echo "  D1b 名字像直连条目、linux 行被用户改过的不算（也不因它中止）"
sc d1b "$V1"
sed 's#slot_b/Image#slot_b/Image-custom#; s#'"$MID"'#'"$MID2"'#g' "$P/sc-d1b/esp/loader/entries/$MID-android-b.conf" > "$P/sc-d1b/esp/loader/entries/$MID2-android-b.conf"
go d1b
chk "RC=0、选中 $MID 的、用户的那个原样" '[ "$RC" = 0 ] && echo "$OUT" | grep -q "entry = $MID-android-b.conf" && grep -q "Image-custom" "$E/$MID2-android-b.conf" && grep -q "^options    old" "$E/$MID2-android-b.conf"'

echo "  D2 解包器报first_stage_ramdisk=yes（recovery放在boot里）⇒ 直连条目多一项androidboot.force_normal_boot=1；已带的不重复"
sc d2 "$V1"
OUT=$(GK3_PI_FIRST_STAGE=yes bash "$H/harness.sh" "$SH" "$P/sc-d2" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、options = cmdline + slot_suffix + force_normal_boot" '[ "$RC" = 0 ] && grep -qx "options    console=tty0 foo=bar androidboot.slot_suffix=_b androidboot.force_normal_boot=1" "$E/$MID-android-b.conf"'
sc d2b "$V1"
OUT=$(GK3_PI_FIRST_STAGE=yes GK3_PI_CMDLINE="console=tty0 androidboot.force_normal_boot=1" bash "$H/harness.sh" "$SH" "$P/sc-d2b" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、cmdline里已带force_normal_boot时不重复" '[ "$RC" = 0 ] && grep -qx "options    console=tty0 androidboot.force_normal_boot=1 androidboot.slot_suffix=_b" "$E/$MID-android-b.conf"'

echo "  D3 直连条目改名失败 ⇒ 记 WARNING、原条目一字不改、不留 .new，OTA 照常完成"
sc d3 "$V1"; D0=$(md5q "$P/sc-d3/esp/loader/entries/$MID-android-b.conf")
GK3_PI_FAIL_MV=/$MID-android-b.conf go d3
chk "RC=0、日志有 WARNING、直连条目不变、没有 .new" '[ "$RC" = 0 ] && echo "$OUT" | grep -q "WARNING: could not sync the entry options" && [ "$(md5q "$E/$MID-android-b.conf")" = "$D0" ] && noleft'

echo "  N1 新布局、第一次 OTA（ESP 上当前版本 0.3.9）⇒ 写 EFI/gk3boot/$V1/ 与登记文件；不同步内核、不动条目"
scn n1 "$V1" 0.3.9; N0=$(snap "$P/sc-n1/esp"); go n1
chk "RC=0、版本目录与 vendor 逐字节相同、没有 .new" '[ "$RC" = 0 ] && same "$EFI" "$GD/$V1/gk3boot.efi" && same "$FB" "$GD/$V1/fastboot.img" && noleft'
chk "登记文件逐字节（4.5 的格式，slot=b、tries=3、id 取 /dev/urandom）" '[ "$(cat "$GD/trial"; echo x)" = "${TRIAL1}
x" ]'
chk "原有文件一个没变（第一级、0.3.9、current、条目、BOOTAA64.EFI）" '[ "$(snap "$P/run/esp" | grep -v -e "/$V1/" -e "/trial$")" = "$N0" ]'
chk "没有内核副本" '! ls "$P/run/esp" | grep -q "$MID"'
chk "改名之前都已 sync：版本目录的两个文件、登记文件，共 3 次" '[ "$(synced)" = 3 ]'

echo "  N2 新布局、current 已是 $V1、版本目录逐字节相同 ⇒ 不写、不登记"
scn n2 "$V1" "$V1"; cp "$EFI" "$P/sc-n2/esp/EFI/gk3boot/$V1/gk3boot.efi"; N0=$(snap "$P/sc-n2/esp"); go n2
chk "RC=0、ESP 一字未改" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ] && echo "$OUT" | grep -q "nothing to register"'

echo "  N3 新布局、current 是 $V1 但版本目录里的 gk3boot.efi 不同（同一版本串的另一个构建）⇒ 保留 ESP 上的那一份、不登记、记 WARNING"
DIFFB="WARNING: EFI/gk3boot/$V1/ already holds a different build of gk3boot $V1; keeping it, not registering"
scn n3 "$V1" "$V1"; N0=$(snap "$P/sc-n3/esp"); go n3
chk "RC=0、ESP 一字未改（gk3boot.efi 仍是原来的构建）、没有登记文件、日志有 WARNING" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ] && same "$EFI2" "$GD/$V1/gk3boot.efi" && [ ! -e "$GD/trial" ] && echo "$OUT" | grep -qF "$DIFFB"'
scn n3 "$V1" "$V1"; cp "$EFI" "$P/sc-n3/esp/EFI/gk3boot/$V1/gk3boot.efi"; printf '\037\213 another fastboot' > "$P/sc-n3/esp/EFI/gk3boot/$V1/fastboot.img"
N0=$(snap "$P/sc-n3/esp"); go n3
chk "只有 fastboot.img 不同 ⇒ 同样保留、不登记" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ] && [ ! -e "$GD/trial" ] && echo "$OUT" | grep -qF "$DIFFB"'
scn n3 "$V1" 0.3.9; mkdir -p "$P/sc-n3/esp/EFI/gk3boot/$V1"; cp "$EFI2" "$P/sc-n3/esp/EFI/gk3boot/$V1/gk3boot.efi"; cp "$FB" "$P/sc-n3/esp/EFI/gk3boot/$V1/fastboot.img"
N0=$(snap "$P/sc-n3/esp"); go n3
chk "current 是 0.3.9、ESP 上已有另一个构建的 $V1/ ⇒ 同样保留、不登记" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ] && [ ! -e "$GD/trial" ] && echo "$OUT" | grep -qF "$DIFFB"'

echo "  N3b 新布局、current 是 $V1、gk3boot.efi 相同而 fastboot.img 缺失或为空 ⇒ 补写 fastboot.img、照常登记"
scn n3b "$V1" "$V1"; cp "$EFI" "$P/sc-n3b/esp/EFI/gk3boot/$V1/gk3boot.efi"; rm "$P/sc-n3b/esp/EFI/gk3boot/$V1/fastboot.img"; go n3b
chk "缺失 ⇒ RC=0、fastboot.img 与 vendor 相同、gk3boot.efi 不变、登记文件写了" '[ "$RC" = 0 ] && same "$FB" "$GD/$V1/fastboot.img" && same "$EFI" "$GD/$V1/gk3boot.efi" && [ -f "$GD/trial" ] && ! echo "$OUT" | grep -q WARNING'
scn n3b "$V1" "$V1"; cp "$EFI" "$P/sc-n3b/esp/EFI/gk3boot/$V1/gk3boot.efi"; : > "$P/sc-n3b/esp/EFI/gk3boot/$V1/fastboot.img"; go n3b
chk "为空 ⇒ 同样补写、登记" '[ "$RC" = 0 ] && same "$FB" "$GD/$V1/fastboot.img" && [ -f "$GD/trial" ] && noleft'

echo "  N4 写版本目录或登记文件失败 ⇒ 中止 OTA、不留登记文件"
scn n4 "$V1" 0.3.9; GK3_PI_FAIL_CP=/$V1/gk3boot.efi.new go n4
chk "gk3boot.efi 写失败 ⇒ RC=1、没有登记文件、没有 .new" '[ "$RC" = 1 ] && [ ! -e "$GD/trial" ] && [ ! -e "$GD/$V1/gk3boot.efi" ] && noleft'
GK3_PI_FAIL_CP=/$V1/fastboot.img.new go n4
chk "fastboot.img 写失败 ⇒ RC=1、没有登记文件" '[ "$RC" = 1 ] && [ ! -e "$GD/trial" ] && noleft'
GK3_PI_FAIL_MV=/EFI/gk3boot/trial go n4
chk "登记文件改名失败 ⇒ RC=1、没有登记文件、没有 trial.new" '[ "$RC" = 1 ] && [ ! -e "$GD/trial" ] && noleft'

echo "  N5 新布局、vendor 不带 gk3boot ⇒ 跳过、OTA 照常成功、ESP 不变"
scn n5 "" 0.3.9; N0=$(snap "$P/sc-n5/esp"); go n5
chk "RC=0、ESP 一字未改" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ]'

echo "  N6 新布局、空间不够（版本目录要 132 KB：gk3boot.efi 3 KB + fastboot.img 65 KB + 64 KB，只剩 120 KB）⇒ 中止"
scn n6 "$V1" 0.3.9; FREE_KB=120 go n6
chk "RC=1、没写版本目录" '[ "$RC" = 1 ] && [ ! -e "$GD/$V1" ] && echo "$OUT" | grep -q "not enough space"'
FREE_KB=140 go n6
chk "剩 140 KB ⇒ 够" '[ "$RC" = 0 ] && [ -f "$GD/trial" ]'

echo "  N7 vendor 的版本串不合规（current、带 /）⇒ 中止"
scn n7 current 0.3.9; go n7
chk "current ⇒ RC=1" '[ "$RC" = 1 ] && [ ! -e "$GD/trial" ]'
scn n7 'a/b' 0.3.9; go n7
chk "a/b ⇒ RC=1" '[ "$RC" = 1 ] && [ ! -e "$GD/trial" ]'

echo "  N8 读不到 /dev/urandom ⇒ id 改用时间与 \$RANDOM：仍是 16 位小写十六进制、不为全 0"
scn n8 "$V1" 0.3.9; echo none > "$P/sc-n8/urandom"; go n8
chk "RC=0、id 合规" '[ "$RC" = 0 ] && id=$(sed -n "s/^id=//p" "$GD/trial") && echo "$id" | grep -qx "[0-9a-f]\{16\}" && [ "$id" != 0000000000000000 ]'

echo "  N9 ESP 上既没有第一级也没有直连条目 ⇒ 中止"
scn n9 "$V1" 0.3.9; rm "$P/sc-n9/esp/EFI/gk3boot/gk3boot.efi"; go n9
chk "RC=1、说明原因" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "neither the gk3boot first stage"'

echo "  O1 旧布局迁移（目标 b）：b 有旧入口条目、a 只有 +3 的、另有 .staged、gk3prev、gk3boot-tools.conf"
sc o1 "$V1"; oldent o1 gk3boot-android-b.conf "$V0" b; oldent o1 gk3boot-android-a+3.conf "$V0" a
printf 'efi /EFI/gk3boot/%s/gk3boot.efi\n' "$V0" > "$P/sc-o1/esp/loader/entries/gk3boot-android-a.conf.staged"
printf 'title      Android (previous loader)\nsort-key   0gk3prev\nefi        /EFI/gk3boot/0.2.9/gk3boot.efi\n' > "$P/sc-o1/esp/loader/entries/gk3prev-android-b.conf"
printf 'title      Android fastboot / boot menu\nsort-key   0gk3tools\nefi        /EFI/gk3boot/%s/gk3boot.efi\noptions    gk3.action=fastboot\n' "$V0" > "$P/sc-o1/esp/loader/entries/gk3boot-tools.conf"
LC0=$(md5q "$P/sc-o1/esp/loader/loader.conf"); PR0=$(md5q "$P/sc-o1/esp/loader/entries/gk3prev-android-b.conf"); TL0=$(md5q "$P/sc-o1/esp/loader/entries/gk3boot-tools.conf")
OUT=$(GK3_PI_FIRST_STAGE=yes bash "$H/harness.sh" "$SH" "$P/sc-o1" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、内核副本与直连条目照常同步" '[ "$RC" = 0 ] && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = IMAGE ] && grep -q "androidboot.force_normal_boot=1" "$E/$MID-android-b.conf"'
chk "指针文件 = 目标槽旧入口条目所指的 $V0" '[ "$(cat "$GD/current"; echo x)" = "$V0
x" ]'
chk "版本目录 $V1 与 vendor 相同、登记文件逐字节" 'same "$EFI" "$GD/$V1/gk3boot.efi" && same "$FB" "$GD/$V1/fastboot.img" && [ "$(cat "$GD/trial"; echo x)" = "${TRIAL1}
x" ]'
chk "第一级 = vendor 的 gk3boot-stage1.efi；gk3-android.conf 是 71 字节的正文" 'same "$STAGE1" "$GD/gk3boot.efi" && [ "$(cat "$E/gk3-android.conf"; echo x)" = "${ANDROID_ENTRY}x" ] && [ $(($(wc -c < "$E/gk3-android.conf"))) = 71 ]'
chk "gk3boot-android-b.conf 只换 efi 行、删 version 行，其余逐字节" '[ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ]'
chk "a 的 +3 改写成不带计数的 gk3boot-android-a.conf，原名删除" '[ "$(cat "$E/gk3boot-android-a.conf")" = "$(migrated a)" ] && [ ! -e "$E/gk3boot-android-a+3.conf" ]'
chk "条目 = gk3-android、a、b、tools、gk3prev（.staged 删除）" '[ "$(gk)" = "gk3-android.conf gk3boot-android-a.conf gk3boot-android-b.conf gk3boot-tools.conf gk3prev-android-b.conf " ]'
chk "gk3prev、gk3boot-tools.conf、loader.conf 一字未改；没有 .new" '[ "$(md5q "$E/gk3prev-android-b.conf")" = "$PR0" ] && [ "$(md5q "$E/gk3boot-tools.conf")" = "$TL0" ] && [ "$(md5q "$P/run/esp/loader/loader.conf")" = "$LC0" ] && noleft'
chk "改名之前都已 sync：直连条目、指针文件、版本目录的两个文件、登记文件、第一级、gk3-android.conf、两槽的旧入口条目，共 9 次" '[ "$(synced)" = 9 ]'
rm -rf "$P/o1-esp"; cp -R "$P/run/esp" "$P/o1-esp"

echo "  O1b 在 O1 的结果上再跑一次（同一份 vendor）⇒ 幂等：ESP 一字不变"
rm -rf "$P/sc-o1/esp"; cp -R "$P/o1-esp" "$P/sc-o1/esp"; N0=$(snap "$P/o1-esp")
OUT=$(GK3_PI_FIRST_STAGE=yes bash "$H/harness.sh" "$SH" "$P/sc-o1" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、ESP 与第一次的结果相同（内核副本照旧重写成同样的内容）" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ]'

echo "  O2 目标槽 b 没有旧入口条目、a 有 ⇒ 指针取 a 的版本；b 新建"
sc o2 "$V1"; oldent o2 gk3boot-android-a.conf 0.2.8 a; go o2
chk "RC=0、current=0.2.8、b 是新建的四行（options 带 gk3.hint=b gk3.dispatch=1）" '[ "$RC" = 0 ] && [ "$(cat "$GD/current")" = 0.2.8 ] && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ] && [ "$(cat "$E/gk3boot-android-a.conf")" = "$(migrated a)" ]'

echo "  O3 已有有效的指针文件 ⇒ 不动；所指目录没有 gk3boot.efi ⇒ 改写"
sc o3 "$V1"; oldent o3 gk3boot-android-b.conf "$V0" b; mkdir -p "$P/sc-o3/esp/EFI/gk3boot/0.2.5"; cp "$EFIRAB" "$P/sc-o3/esp/EFI/gk3boot/0.2.5/gk3boot.efi"; echo 0.2.5 > "$P/sc-o3/esp/EFI/gk3boot/current"; go o3
chk "current 仍是 0.2.5" '[ "$RC" = 0 ] && [ "$(cat "$GD/current")" = 0.2.5 ]'
rm -rf "$P/sc-o3/esp/EFI/gk3boot/0.2.5"; go o3
chk "0.2.5 没了 ⇒ current 改成 $V0" '[ "$RC" = 0 ] && [ "$(cat "$GD/current")" = "$V0" ]'

echo "  O4 boot 镜像带 recovery、旧入口条目所指的二进制不认得这种结构 ⇒ 不写指针文件"
sc o4 "$V1"; oldent o4 gk3boot-android-b.conf "$V0" b old
OUT=$(GK3_PI_FIRST_STAGE=yes bash "$H/harness.sh" "$SH" "$P/sc-o4" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、没有 current、旧条目照样改写" '[ "$RC" = 0 ] && [ ! -e "$GD/current" ] && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ] && echo "$OUT" | grep -q "does not handle recovery"'
go o4
chk "旧结构的 ramdisk（first_stage_ramdisk=no）⇒ 照写 current=$V0" '[ "$RC" = 0 ] && [ "$(cat "$GD/current")" = "$V0" ]'

echo "  O5 off 模式 / 从未部署过 gk3boot（没有旧入口条目）⇒ 不写指针文件，两槽新建"
sc o5 "$V1"; go o5
chk "RC=0、没有 current、a 与 b 都是新建的" '[ "$RC" = 0 ] && [ ! -e "$GD/current" ] && [ "$(cat "$E/gk3boot-android-a.conf")" = "$(migrated a)" ] && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ] && [ -f "$GD/trial" ]'

echo "  O6 第一级与 gk3-android.conf 已在（内容不同）⇒ 都不动"
sc o6 "$V1"; oldent o6 gk3boot-android-b.conf "$V0" b; printf 'MZ other stage1 gk3boot-stage1 9' > "$P/sc-o6/esp/EFI/gk3boot/gk3boot.efi"
printf 'title      Android (mine)\nefi        /EFI/gk3boot/gk3boot.efi\n' > "$P/sc-o6/esp/loader/entries/gk3-android.conf"; go o6
chk "RC=0、两个都原样" '[ "$RC" = 0 ] && grep -q "other stage1" "$GD/gk3boot.efi" && grep -q "(mine)" "$E/gk3-android.conf"'

echo "  O6b gk3-android.conf 已在：能经第一级启动的不动；不能的（空的、写到一半断电留下的、被改过的）重写成正文，记 WARNING（用例与 HAL 的 M3b 共用）"
for c in "${CASES[@]}"; do
    read -r name want what <<< "$c"
    sc o6b "$V1"; oldent o6b gk3boot-android-b.conf "$V0" b; cp "$P/entry-cases/$name.conf" "$P/sc-o6b/esp/loader/entries/gk3-android.conf"
    go o6b
    if [ "$want" = 1 ]; then
        chk "${what}（$name）⇒ RC=0、原样、没有 WARNING；其余 8 次改名之前都已 sync" '[ "$RC" = 0 ] && cmp -s "$P/entry-cases/$name.conf" "$E/gk3-android.conf" && ! echo "$OUT" | grep -q "WARNING: loader/entries/gk3-android.conf" && [ "$(synced)" = 8 ]'
    else
        chk "${what}（$name）⇒ RC=0、换成 71 字节的正文、日志有 WARNING；连同它 9 次改名之前都已 sync" '[ "$RC" = 0 ] && [ "$(cat "$E/gk3-android.conf"; echo x)" = "${ANDROID_ENTRY}x" ] && echo "$OUT" | grep -q "WARNING: loader/entries/gk3-android.conf would not boot Android through the first stage" && [ "$(synced)" = 9 ]'
    fi
done

echo "  O7 用完计数的 +0-3 与 +3 并存（b）、a 是不带计数的 ⇒ b 以任一份为原件改名，带计数的都删"
sc o7 "$V1"; oldent o7 gk3boot-android-a.conf "$V0" a; oldent o7 gk3boot-android-b+0-3.conf "$V0" b; oldent o7 gk3boot-android-b+3.conf "$V0" b; go o7
chk "RC=0、只剩 gk3boot-android-{a,b}.conf，正文对" '[ "$RC" = 0 ] && [ "$(gk)" = "gk3-android.conf gk3boot-android-a.conf gk3boot-android-b.conf " ] && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ]'

echo "  O8 指针文件、登记文件与第一级都早于改写：第一级写失败（cp）⇒ 中止，旧条目原样，指针与登记已写"
sc o8 "$V1"; oldent o8 gk3boot-android-b.conf "$V0" b; oldent o8 gk3boot-android-a+3.conf "$V0" a; B0=$(md5q "$P/sc-o8/esp/loader/entries/gk3boot-android-b.conf")
GK3_PI_FAIL_CP=/EFI/gk3boot/gk3boot.efi.new go o8
chk "RC=1、旧条目原样（b 未改写、a+3 还在）、没有 gk3-android.conf" '[ "$RC" = 1 ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ] && [ -f "$E/gk3boot-android-a+3.conf" ] && [ ! -e "$E/gk3-android.conf" ]'
chk "指针文件、版本目录与登记文件已写，第一级没有，没有 .new" '[ "$(cat "$GD/current")" = "$V0" ] && [ -f "$GD/trial" ] && [ -f "$GD/$V1/gk3boot.efi" ] && [ ! -e "$GD/gk3boot.efi" ] && noleft'

echo "  O9 gk3-android.conf 写失败 ⇒ 中止，旧条目原样，第一级已写"
GK3_PI_FAIL_MV=/loader/entries/gk3-android.conf go o8
chk "RC=1、旧条目原样、第一级在" '[ "$RC" = 1 ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ] && [ -f "$E/gk3boot-android-a+3.conf" ] && same "$STAGE1" "$GD/gk3boot.efi" && noleft'

echo "  O10 指针文件写失败 ⇒ 中止，之后的一步都不做"
GK3_PI_FAIL_MV=/EFI/gk3boot/current go o8
chk "RC=1、没有 current、登记文件、第一级，旧条目原样" '[ "$RC" = 1 ] && [ ! -e "$GD/current" ] && [ ! -e "$GD/trial" ] && [ ! -e "$GD/gk3boot.efi" ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ] && noleft'

echo "  O11 版本目录写失败 ⇒ 中止：指针已写，没有登记文件与第一级，旧条目原样"
GK3_PI_FAIL_CP=/$V1/gk3boot.efi.new go o8
chk "RC=1" '[ "$RC" = 1 ] && [ "$(cat "$GD/current")" = "$V0" ] && [ ! -e "$GD/trial" ] && [ ! -e "$GD/gk3boot.efi" ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ]'

echo "  O12 改写旧条目失败 ⇒ 中止（前面几步都已写好）"
GK3_PI_FAIL_MV=/loader/entries/gk3boot-android-a.conf go o8
chk "RC=1、指针、登记文件、第一级、gk3-android.conf 都在" '[ "$RC" = 1 ] && [ -f "$GD/current" ] && [ -f "$GD/trial" ] && [ -f "$GD/gk3boot.efi" ] && [ -f "$E/gk3-android.conf" ] && noleft'

echo "  O13 vendor 不带第一级 ⇒ 中止，旧条目原样；vendor 不带 gk3boot ⇒ 同步内核之前就中止"
sc o13 "$V1"; vendor o13 "$V1" no; oldent o13 gk3boot-android-b.conf "$V0" b; B0=$(md5q "$P/sc-o13/esp/loader/entries/gk3boot-android-b.conf"); go o13
chk "没有 gk3boot-stage1.efi ⇒ 同步内核之前就中止（RC=1、旧条目与内核副本原样）" '[ "$RC" = 1 ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ] && echo "$OUT" | grep -q "gk3boot-stage1.efi" && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = OLDIMG ]'
printf 'MZ not a stage1' > "$P/sc-o13/vendor/boot/gk3boot/gk3boot-stage1.efi"; go o13
chk "gk3boot-stage1.efi 没有第一级的标记 ⇒ 同样中止" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "no gk3boot-stage1 marker" && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = OLDIMG ]'
cp "$STAGE1" "$P/sc-o13/esp/EFI/gk3boot/gk3boot.efi"; go o13
chk "ESP 上已有第一级 ⇒ 不需要 vendor 的那一份，照常迁移" '[ "$RC" = 0 ] && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ]'
vendor o13 ""; go o13
chk "没有 boot/gk3boot ⇒ RC=1、内核没同步" '[ "$RC" = 1 ] && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = OLDIMG ]'

echo "  T 旧布局迁移时 loader.conf 一字不改（timeout 15、default 行都留着；default 行由 HAL 在迁移之后删）"
sc t1 "$V1"; mkdir -p "$P/sc-t1/esp/EFI/Microsoft/Boot"; printf 'MZwin' > "$P/sc-t1/esp/EFI/Microsoft/Boot/bootmgfw.efi"
LC0=$(md5q "$P/sc-t1/esp/loader/loader.conf"); go t1
chk "RC=0、loader.conf 不变" '[ "$RC" = 0 ] && [ "$(md5q "$P/run/esp/loader/loader.conf")" = "$LC0" ]'

# ── R：救援条目（v1.0 计划 OTA-10 / GUI-10 / INST-17）──────────────────────────────────
# 期望值按旧版安装器写救援条目的规则对同一份 cmdline 算一遍（postinstall 必须与它逐字相同）
RCL="androidboot.hardware=gaokun3 init=/init firmware_class.path=/vendor/firmware/ console=tty0 clk_ignore_unused gk3.x=1"
RWANT="$(printf '%s\n' "$RCL" | tr ' ' '\n' | grep -v -e '^androidboot\.' -e '^init=' -e '^firmware_class\.path=' -e '^$' | tr '\n' ' ')loglevel=3 panic=10 gk3.squash=/gaokun3/rescue.squashfs"
resc() {   # resc <场景> <文件名> <槽> <title> <options>：放一条安装器样式的救援条目
    printf 'title      %s\nversion    gaokun3-rescue\nsort-key   linux1\nlinux      /%s/android/slot_%s/Image\ndevicetree /%s/android/slot_%s/gaokun3.dtb\ninitrd     /%s/rescue/initramfs.img\noptions    %s\n' \
        "$4" "$MID" "$3" "$MID" "$3" "$MID" "$5" > "$P/sc-$1/esp/loader/entries/$2"
}
gor() { OUT=$(GK3_PI_CMDLINE="$RCL" bash "$H/harness.sh" "$SH" "$P/sc-$1" "$2" 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p'); }
opt() { sed -n 's/^options *//p' "$E/$1"; }

echo "  R1 老机器（v1.0 之前装的：只有借 slot_a 的 rescue.conf、旧标题、旧 options），OTA 到 b ⇒ 派生 rescue-b.conf"
sc r1 "$V1"; resc r1 "$MID-rescue.conf" a "gaokun3 rescue (runs from RAM)" "old loglevel=4 panic=10 gk3.squash=/gaokun3/rescue.squashfs"
gor r1 1
chk "RC=0、期望值算得出来（${RWANT}）" '[ "$RC" = 0 ] && [ -n "$RWANT" ] && ! echo "$RWANT" | grep -q androidboot'
chk "rescue-b.conf：借 slot_b 的内核与 dtb、initramfs 不变" 'grep -q "^linux      /$MID/android/slot_b/Image$" "$E/$MID-rescue-b.conf" && grep -q "^devicetree /$MID/android/slot_b/gaokun3.dtb$" "$E/$MID-rescue-b.conf" && grep -q "^initrd     /$MID/rescue/initramfs.img$" "$E/$MID-rescue-b.conf"'
chk "rescue-b.conf：options 按安装器的规则从新 cmdline 派生、标题 / version / sort-key 改好" '[ "$(opt "$MID-rescue-b.conf")" = "$RWANT" ] && grep -q "^title      gaokun3 rescue (slot b kernel)$" "$E/$MID-rescue-b.conf" && grep -q "^version    gaokun3-rescue-b$" "$E/$MID-rescue-b.conf" && grep -q "^sort-key   linux2$" "$E/$MID-rescue-b.conf"'
chk "rescue.conf（借 slot_a，内核没换）原样不动" '[ "$(opt "$MID-rescue.conf")" = "old loglevel=4 panic=10 gk3.squash=/gaokun3/rescue.squashfs" ] && grep -q "(runs from RAM)" "$E/$MID-rescue.conf"'
chk "没有留下 .new" 'noleft'
chk "改名之前都已 sync：直连条目 b、派生的 rescue-b.conf、再改写它的 options，以及迁移写入的 7 个文件（版本目录两个、登记文件、第一级、gk3-android.conf、两槽新建的入口条目），共 10 次" '[ "$(synced)" = 10 ]'

echo "  R2 两条都在，OTA 到 a ⇒ 只同步 rescue.conf（并把旧标题改成 slot a kernel），rescue-b.conf 不动"
sc r2 "$V1"; resc r2 "$MID-rescue.conf" a "gaokun3 rescue (runs from RAM)" "old gk3.squash=/gaokun3/rescue.squashfs"
resc r2 "$MID-rescue-b.conf" b "gaokun3 rescue (slot b kernel)" "oldb gk3.squash=/gaokun3/rescue.squashfs"
gor r2 0
chk "RC=0、rescue.conf 的 options = 安装器规则、标题改成 slot a kernel" '[ "$RC" = 0 ] && [ "$(opt "$MID-rescue.conf")" = "$RWANT" ] && grep -q "^title      gaokun3 rescue (slot a kernel)$" "$E/$MID-rescue.conf"'
chk "rescue-b.conf 不动、直连条目 a 照常同步" '[ "$(opt "$MID-rescue-b.conf")" = "oldb gk3.squash=/gaokun3/rescue.squashfs" ] && [ "$(opt "$MID-android-a.conf")" = "$RCL androidboot.slot_suffix=_a" ]'
chk "改名之前都已 sync：直连条目 a、rescue.conf，以及迁移写入的 7 个文件，共 9 次" '[ "$(synced)" = 9 ]'

echo "  R3 两条都在，OTA 到 b ⇒ 同步 rescue-b.conf，不再派生第二份"
sc r3 "$V1"; resc r3 "$MID-rescue.conf" a "gaokun3 rescue (slot a kernel)" "olda gk3.squash=/gaokun3/rescue.squashfs"
resc r3 "$MID-rescue-b.conf" b "gaokun3 rescue (slot b kernel)" "oldb gk3.squash=/gaokun3/rescue.squashfs"
gor r3 1
chk "rescue-b.conf 同步、rescue.conf 不动、条目数不变" '[ "$RC" = 0 ] && [ "$(opt "$MID-rescue-b.conf")" = "$RWANT" ] && [ "$(opt "$MID-rescue.conf")" = "olda gk3.squash=/gaokun3/rescue.squashfs" ] && [ "$(ls "$E" | grep -c rescue)" = 2 ]'
chk "改名之前都已 sync：直连条目 b、rescue-b.conf，以及迁移写入的 7 个文件，共 9 次" '[ "$(synced)" = 9 ]'

echo "  R4 不是安装器写的（手写的、没有 gk3.squash=/gaokun3/rescue.squashfs）⇒ 不碰、不派生"
sc r4 "$V1"; resc r4 "$MID-rescue.conf" a "my rescue" "console=tty0 gk3.squash=/my/own.squashfs"
gor r4 1
chk "RC=0、没有派生 rescue-b.conf、原条目不变" '[ "$RC" = 0 ] && [ ! -e "$E/$MID-rescue-b.conf" ] && [ "$(opt "$MID-rescue.conf")" = "console=tty0 gk3.squash=/my/own.squashfs" ]'
gor r4 0
chk "OTA 到 a 也不碰它" '[ "$RC" = 0 ] && [ "$(opt "$MID-rescue.conf")" = "console=tty0 gk3.squash=/my/own.squashfs" ]'

echo "  R5 没装救援系统 ⇒ 什么都不多出来"
sc r5 "$V1"; gor r5 1
chk "RC=0、没有任何 rescue 条目" '[ "$RC" = 0 ] && ! ls "$E" | grep -q rescue'
done

# ── X：postinstall → 第一级 → HAL（规格12.2 的交叉）──
D=$TO/boot_control/driver; GM=$TO/boot_control/gk3-misc
if [ -x "$D" ] && [ -x "$GM" ] && [ -n "${SH:-}" ]; then
    SH=$(for s in ${GK3_PI_SHELLS:-mksh dash ksh}; do command -v "$s" >/dev/null && { echo "$s"; break; }; done)
    echo "════════ 交叉：postinstall（$SH）→ 第一级采纳登记（gk3_s1_decide）→ HAL 开机完成（$D）"
    T=$P/x; HE=$T/esp
    hal() {   # hal <s1> <dir> <trial> <槽>：把 ESP 交给 HAL（ESP 挂载点与 misc 是 boot_control 测试换好的路径）
        B=$TO/boot_control/t; rm -rf "$B"; mkdir -p "$B/efivars"; cp -R "$HE" "$B/esp"; cp "$T/misc.img" "$B/misc.img"
        { [ -n "$1" ] && echo "ro.boot.gk3boot.s1=$1"; [ -n "$2" ] && echo "ro.boot.gk3boot.dir=$2"; [ "$3" = 1 ] && echo "ro.boot.gk3boot.trial=1"
          echo "ro.boot.slot_suffix=_$4"; } > "$B/props"
        OUT=$(GK3T_PROPS="$B/props" "$D" run 2>"$T/hal.log")
        rm -rf "$HE"; cp -R "$B/esp" "$HE"; cp "$B/misc.img" "$T/misc.img"
    }
    hp() { echo "$OUT" | sed -n "s/^bootentry\.$1=//p"; }
    tree() { (cd "$HE" && find . -type f | LC_ALL=C sort | tr '\n' ' '); }
    s2() { "$GM" dump "$T/misc.img" | sed -n 's/^ *s2: //p'; }
    pi() {   # pi [vendor 版本（默认 $V1）] [目标槽 0|1（默认 1）] [/dev/urandom 读出的字节（printf 的写法，默认 harness 的）]
        rm -rf "$P/sc-x"; mkdir -p "$P/sc-x"; cp -R "$HE" "$P/sc-x/esp"; vendor x "${1:-$V1}"
        [ -z "${3:-}" ] || printf "$3" > "$P/sc-x/urandom"
        OUT=$(bash "$H/harness.sh" "$SH" "$P/sc-x" "${2:-1}" 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p'); rm -rf "$HE"; cp -R "$P/run/esp" "$HE"; }
    boots() { for _i in $(seq "$1"); do "$D" s1 "$T/misc.img" "$HE"; done | tr '\n' '|'; }   # 第一级连续开机 n 次

    echo "  X1 新布局：安装器装的 Vi（gk3-misc init --s2ver Vi）→ OTA 带 $V1 → 第一级试启动 → 开机完成"
    rm -rf "$T"; mkdir -p "$T"; scn xn "" 0.3.9; cp -R "$P/sc-xn/esp" "$HE"
    head -c 65536 /dev/zero > "$T/misc.img"; "$GM" init "$T/misc.img" --slot a --s2ver 0.3.9 > "$T/init.log"
    pi
    chk "postinstall RC=0、写了 $V1 与登记文件" '[ "$RC" = 0 ] && [ -f "$HE/EFI/gk3boot/trial" ] && [ -f "$HE/EFI/gk3boot/$V1/gk3boot.efi" ]'
    S1OUT=$("$D" s1 "$T/misc.img" "$HE")
    chk "第一级采纳登记、试启动 $V1（left 3→2，cur_ver 仍是 0.3.9）" '[ "$S1OUT" = "load=$V1 trial=1 why=" ] && s2 | grep -q "cur_ver=\"0.3.9\" trial_state=pending trial_ver=\"$V1\" trial_left=2 trial_slot=_b"'
    hal 0.4.0 "$V1" 1 b
    chk "HAL 提交：cur_ver=$V1、没有进行中的试启动" 's2 | grep -q "cur_ver=\"$V1\" trial_state=none trial_ver=\"\""'
    chk "ESP 逐项：第一级、current、$V1 的两个文件、gk3-android.conf、BOOTAA64.EFI；没有登记文件与 0.3.9" '[ "$(tree)" = "./EFI/BOOT/BOOTAA64.EFI ./EFI/gk3boot/$V1/fastboot.img ./EFI/gk3boot/$V1/gk3boot.efi ./EFI/gk3boot/current ./EFI/gk3boot/gk3boot.efi ./loader/entries/gk3-android.conf " ] && [ "$(cat "$HE/EFI/gk3boot/current")" = "$V1" ] && same "$STAGE1" "$HE/EFI/gk3boot/gk3boot.efi"'
    chk "error 空" '[ -z "$(hp error)" ]'
    S1OUT=$("$D" s1 "$T/misc.img" "$HE"); hal 0.4.0 "$V1" 0 b
    chk "下一次开机：第一级按记录加载 $V1，HAL 只读挂、零写入" '[ "$S1OUT" = "load=$V1 trial=0 why=" ] && echo "$OUT" | grep -qx "mounts: ro=1 rw=0"'

    echo "  X2 旧布局迁移：0.3.0（gk3-misc init，没有版本块）→ OTA 带 $V1 → 第一级试启动 → 开机完成 → 迁移清理"
    rm -rf "$T"; mkdir -p "$T"; sc xo ""; oldent xo gk3boot-android-a.conf "$V0" a; cp -R "$P/sc-xo/esp" "$HE"
    head -c 65536 /dev/zero > "$T/misc.img"; "$GM" init "$T/misc.img" --slot a > "$T/init.log"
    LCW=$(grep -v '^default ' "$HE/loader/loader.conf")
    pi
    chk "postinstall RC=0：current=$V0、旧条目改指第一级、第一级与 gk3-android.conf 写好" '[ "$RC" = 0 ] && [ "$(cat "$HE/EFI/gk3boot/current")" = "$V0" ] && grep -qx "efi        /EFI/gk3boot/gk3boot.efi" "$HE/loader/entries/gk3boot-android-b.conf" && [ -f "$HE/EFI/gk3boot/gk3boot.efi" ]'
    S1OUT=$("$D" s1 "$T/misc.img" "$HE")
    chk "第一级：记录没有当前版本（no_cur），采纳登记后试启动 $V1" '[ "$S1OUT" = "load=$V1 trial=1 why=no_cur" ]'
    hal 0.4.0 "$V1" 1 b
    chk "HAL 提交 $V1" 's2 | grep -q "cur_ver=\"$V1\" trial_state=none"'
    chk "ESP 逐项：只剩 loader.conf（少了 default 行）、gk3-android.conf、第一级、current=$V1、$V1/；内核副本、旧条目、直连条目与 0.3.0 都没了" '[ "$(tree)" = "./EFI/gk3boot/$V1/fastboot.img ./EFI/gk3boot/$V1/gk3boot.efi ./EFI/gk3boot/current ./EFI/gk3boot/gk3boot.efi ./loader/entries/gk3-android.conf ./loader/loader.conf " ] && [ "$(cat "$HE/EFI/gk3boot/current")" = "$V1" ] && [ "$(cat "$HE/loader/loader.conf")" = "$LCW" ] && [ ! -e "$HE/$MID" ]'
    chk "error 空" '[ -z "$(hp error)" ]'
    hal 0.4.0 "$V1" 0 b
    chk "再开一次：只读挂、零写入" 'echo "$OUT" | grep -qx "mounts: ro=1 rw=0"'

    echo "  X3 旧布局迁移、$V1 加载后返回 ⇒ 第一级标失败、按指针加载 0.3.0（不经第一级的键）⇒ HAL 删登记文件与 $V1 目录，不清理旧布局"
    rm -rf "$T"; mkdir -p "$T"; sc xf ""; oldent xf gk3boot-android-b.conf "$V0" b; cp -R "$P/sc-xf/esp" "$HE"
    head -c 65536 /dev/zero > "$T/misc.img"; "$GM" init "$T/misc.img" --slot a > "$T/init.log"
    pi
    S1OUT=$("$D" s1 "$T/misc.img" "$HE" 3)
    chk "第一级：$V1 返回（aux 3）后按指针加载 $V0" '[ "$S1OUT" = "load=$V0 trial=0 why=trial_returned,no_cur,pointer" ] && s2 | grep -q "trial_state=failed trial_ver=\"$V1\""'
    "$GM" dump "$T/misc.img" > "$T/dump.before"
    hal "" "" 0 b
    "$GM" dump "$T/misc.img" > "$T/dump.after"
    chk "记录里的 FAILED 保留、没有当前版本（0.3.0 不传 s1，HAL 不提交、不接管）" 'grep -q "trial_state=failed trial_ver=\"$V1\"" "$T/dump.after" && grep -q "cur_ver=\"\"" "$T/dump.after"'
    chk "登记文件与失败的 $V1 目录删除；$V0 目录、current=$V0、旧条目、直连条目都还在（不回收别的、不清理）" '[ ! -e "$HE/EFI/gk3boot/trial" ] && [ ! -e "$HE/EFI/gk3boot/$V1" ] && [ -d "$HE/EFI/gk3boot/$V0" ] && [ "$(cat "$HE/EFI/gk3boot/current")" = "$V0" ] && [ -f "$HE/loader/entries/gk3boot-android-b.conf" ] && [ -f "$HE/loader/entries/$MID-android-a.conf" ]'
    S1OUT=$("$D" s1 "$T/misc.img" "$HE")
    chk "下一次开机：第一级仍按指针加载 $V0，不再试 $V1" '[ "$S1OUT" = "load=$V0 trial=0 why=no_cur,pointer" ]'
    rm "$HE/EFI/gk3boot/current"; S1OUT=$("$D" s1 "$T/misc.img" "$HE")
    chk "指针文件也没了：目录扫描选 $V0（$V1 的目录已删除）" '[ "$S1OUT" = "load=$V0 trial=0 why=no_cur,scan" ]'

    echo "  X4 从未部署过 gk3boot 的设备（旧布局、没有旧入口条目、misc 没有记录）：$V1 试启动失败后经直连条目进系统，再 OTA 带 0.4.1 也失败 ⇒ 第一级停在终止路径，不经扫描加载先前失败的 $V1"
    rm -rf "$T"; mkdir -p "$T"; sc x4 ""; cp -R "$P/sc-x4/esp" "$HE"; head -c 65536 /dev/zero > "$T/misc.img"
    pi "$V1" 1 '\001\001\001\001\001\001\001\001'
    chk "postinstall RC=0：没有旧入口条目 ⇒ 不写指针文件；两槽条目新建、登记 $V1" '[ "$RC" = 0 ] && [ ! -e "$HE/EFI/gk3boot/current" ] && grep -qx "version=$V1" "$HE/EFI/gk3boot/trial" && [ -f "$HE/loader/entries/gk3boot-android-a.conf" ]'
    S1OUT=$(boots 4)
    chk "第一级：试启动 $V1 三次，第 4 次次数用完、没有可加载的版本（终止路径）" '[ "$S1OUT" = "load=$V1 trial=1 why=no_cur|load=$V1 trial=1 why=no_cur|load=$V1 trial=1 why=no_cur|load=- trial=0 why=trial_exhausted,no_cur|" ]'
    hal "" "" 0 b
    chk "用户在菜单里选直连条目进入新系统（不经 gk3boot）⇒ HAL 删登记文件与 $V1 目录，记录里的 FAILED 保留" '[ ! -e "$HE/EFI/gk3boot/trial" ] && [ ! -e "$HE/EFI/gk3boot/$V1" ] && s2 | grep -q "cur_ver=\"\" trial_state=failed trial_ver=\"$V1\"" && [ -z "$(hp error)" ]'
    pi 0.4.1 0 '\002\002\002\002\002\002\002\002'
    chk "再 OTA（目标 a）带 0.4.1：RC=0、登记 0.4.1，仍没有指针文件" '[ "$RC" = 0 ] && grep -qx "version=0.4.1" "$HE/EFI/gk3boot/trial" && [ ! -e "$HE/EFI/gk3boot/current" ]'
    S1OUT=$(boots 5)
    chk "第一级：试启动 0.4.1 三次，之后每次开机都走终止路径（$V1 的目录已不在，扫描没有可选的）" '[ "$S1OUT" = "load=0.4.1 trial=1 why=no_cur|load=0.4.1 trial=1 why=no_cur|load=0.4.1 trial=1 why=no_cur|load=- trial=0 why=trial_exhausted,no_cur|load=- trial=0 why=no_cur|" ]'

    echo "  X5 新布局：安装器装的 $V1 是当前版本，OTA 带同一版本串的另一个构建 ⇒ postinstall 不覆盖、不登记；第一级照旧按记录加载原来那份 $V1"
    rm -rf "$T"; mkdir -p "$T"; scn x5 "" "$V1"; cp -R "$P/sc-x5/esp" "$HE"
    head -c 65536 /dev/zero > "$T/misc.img"; "$GM" init "$T/misc.img" --slot a --s2ver "$V1" > "$T/init.log"
    pi
    chk "postinstall RC=0、没有登记文件、$V1/gk3boot.efi 仍是原来的构建" '[ "$RC" = 0 ] && [ ! -e "$HE/EFI/gk3boot/trial" ] && same "$EFI2" "$HE/EFI/gk3boot/$V1/gk3boot.efi" && ! same "$EFI" "$EFI2"'
    M0=$(md5q "$T/misc.img"); S1OUT=$(boots 2)
    chk "第一级两次开机都按记录加载 $V1、不试启动，记录一字未改" '[ "$S1OUT" = "load=$V1 trial=0 why=|load=$V1 trial=0 why=|" ] && [ "$(md5q "$T/misc.img")" = "$M0" ]'
else
    echo "════════ 交叉：跳过（先运行 tests/boot_control/run.sh 编出 HAL 的主机测试程序与 gk3-misc）"
fi
echo "══ postinstall：通过 ${PASS}，失败 ${FAIL}"
[ "$FAIL" = 0 ]
