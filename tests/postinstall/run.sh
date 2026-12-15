#!/bin/bash
# OTA postinstall（device/huawei/gaokun3/bin/gaokun3-ota-postinstall.sh）的离线测试。
#
#   bash tests/postinstall/run.sh
#
# 做法（harness.sh）：脚本原样拷出来，只把 /dev/block/by-name/、/mnt/gaokun3_ota_esp、/mnt/gaokun3_esp_probe 换成测试目录；
# mount / umount / df / stat / sync / toybox 用桩（mount 不真挂，ESP 就是个目录），解包器换成写死内容的桩。sync 与 mv 的桩
# 把调用顺序记进 ops.log，synced 据此检查 ESP 上改名的每个 .new 都在写好之后、改名之前 sync 过。
# 第一级与第二级都是几 KB 的假 PE：脚本只看开头的 MZ 与标记"gk3boot-stage1 <版本> s1abi=2"。
# 每个场景用 mksh（设备上的 /system/bin/sh 是 mksh）、dash、ksh 各跑一遍 —— 找不到的 shell 跳过。
# GK3_PI_SHELLS="…" 换一组（可以是绝对路径，例如一个把脚本交给容器里 busybox sh 的包装脚本）。
#
# 覆盖的内容：
# - 旧布局选直连条目（只认 <32 位 hex>-android-<槽>.conf 且 linux 行恰为 /<同一 mid>/android/slot_<槽>/Image）、
#   force_normal_boot 与直连条目改名失败。
# - 第一级：ESP 上已是第一级 ABI 2（与 vendor 的构建不同也算）时一字不写，vendor 不带可用的第一级也照常成功；不是 ABI 2 时
#   （上一版设计的第一级、第二级、标记不全、不是 PE、空文件）经 .new、sync、比对之后改名，换成 vendor 的那一份，写失败中止且
#   原来的第一级不动；要换而 vendor 里没有可用的 ABI 2 第一级时，改动 ESP 之前就中止；空间检查算上被覆盖的旧第一级。
#   上一版设计留在 ESP 上的版本目录、current 与 trial 不碰，也不再写。
# - ESP 上既没有第一级也没有直连条目 ⇒ 两种布局都不是，中止。
# - 旧布局迁移（第一级只在不是 ABI 2 时写；gk3-android.conf 只在没有或不能经第一级启动时写（判定用例在
#   tests/boot_control/android-entry-cases.sh，与 HAL 的测试共用）；旧入口条目只换 efi 行、删 version 行；带计数的改名；
#   off 模式两槽新建；删 .staged；第一级与 gk3-android.conf 都早于改写；写失败中止且不改写旧条目；重复运行幂等；
#   空间检查只在要写第一级时算上它）。
# - 救援条目。
# - 旧布局迁移时 loader.conf 一概不改（迁移之后只由 HAL 删我们写的 default 行）。
# - 交叉（先运行过 tests/boot_control/run.sh 才有）：misc 用 gk3boot 的 gk3-misc init 初始化、dump 检查；postinstall 的输出交给
#   HAL 开机完成：上一版设计装的新布局换了第一级之后 HAL 只读挂、零写入；旧布局迁移之后不经第一级时 HAL 不动 ESP，经第一级时
#   清理旧布局、ESP 逐项比对；之后的 OTA 不再改 ESP。
#
# ⚠️ 测的是 shell 逻辑：真 vfat、toybox 的各命令细节、SELinux（postinstall 跑在旧槽策略下）要上机看。
set -u
H=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TO=${GK3_TEST_OUT:-${TMPDIR:-/tmp}/gaokun3-tests}            # 与 boot_control/run.sh 相同
export GK3_PI_WORK=$TO/postinstall
P=$GK3_PI_WORK; rm -rf "$P"; mkdir -p "$P"
mkpe() {   # mkpe <文件> <填充字符> <字节数> <串…>：开头 MZ，再是填充，各串以 NUL 结尾
    _f=$1; _c=$2; _n=$3; shift 3
    { printf 'MZ'; head -c "$_n" /dev/zero | tr '\0' "$_c"; for _m in "$@"; do printf '%s\0' "$_m"; done; } > "$_f"
}
# vendor 里的第一级（ABI 2；它也带着认第二级用的标记）
STAGE1=$P/stage1.efi; mkpe "$STAGE1" s 2000 'gk3boot-second s1abi=2 ' 'gk3boot-stage1 0.5.0 s1abi=2'
# ESP 上已有的另一个 ABI 2 第一级（与 vendor 的构建不同）
STAGE1E=$P/stage1-esp.efi; mkpe "$STAGE1E" e 1800 'gk3boot-stage1 0.5.0-rc1 s1abi=2'
# 上一版设计（第二级在 ESP 的版本目录里）的第一级：有 gk3boot-stage1 的标记，没有 s1abi=2
STAGE1O=$P/stage1-old.efi; mkpe "$STAGE1O" t 1500 'gk3boot-stage1 0.4.0' 'gk3.s1abi=1'
# 不是 ABI 2 第一级的其他文件：第二级（只有 gk3boot-second 的标记）、标记不全、ABI 1 的写法、不是 PE
SECOND=$P/second.efi; mkpe "$SECOND" x 3000 'gk3boot-second s1abi=2 0.5.0' 'androidboot.force_normal_boot'
NOVER=$P/nover.efi; mkpe "$NOVER" n 1000 'gk3boot-stage1 s1abi=2'
ABI1=$P/abi1.efi; mkpe "$ABI1" o 1000 'gk3boot-stage1 0.5.0 s1abi=1'
NOMZ=$P/nomz.efi; { printf 'XZ'; head -c 1000 /dev/zero | tr '\0' m; printf 'gk3boot-stage1 0.5.0 s1abi=2\0'; } > "$NOMZ"
EMPTY=$P/empty.efi; : > "$EMPTY"
# v1.0.0 的 HAL 部署的统一启动入口（旧布局的版本目录里）
EFIRAB=$P/old-rab.efi; mkpe "$EFIRAB" y 3000 'androidboot.force_normal_boot'
V0=0.2.0-e5.g1111111   # v1.0.0 的版本目录名（prebuilt-gk3boot/version）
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
pe() {   # pe <种类>：上面这些假文件按种类取
    case $1 in abi2) echo "$STAGE1" ;; esp) echo "$STAGE1E" ;; old) echo "$STAGE1O" ;; second) echo "$SECOND" ;;
        nover) echo "$NOVER" ;; abi1) echo "$ABI1" ;; nomz) echo "$NOMZ" ;; empty) echo "$EMPTY" ;; esac
}
pdesc() {
    case $1 in none) echo "没有" ;; nodir) echo "没有 boot/gk3boot/" ;; old) echo "上一版设计的第一级（没有 s1abi=2）" ;;
        second) echo "第二级（只有 gk3boot-second 的标记）" ;; nover) echo "标记里没有版本串" ;; abi1) echo "s1abi=1" ;;
        nomz) echo "有标记、开头不是 MZ" ;; empty) echo "空文件" ;; esac
}
vendor() {   # vendor <场景> [第一级的种类（默认 abi2）| none | nodir]：vendor 里的 boot/gk3boot/
    rm -rf "$P/sc-$1/vendor"
    case ${2:-abi2} in nodir) return 0 ;; esac
    mkdir -p "$P/sc-$1/vendor/boot/gk3boot"
    case ${2:-abi2} in none) ;; *) cp "$(pe "${2:-abi2}")" "$P/sc-$1/vendor/boot/gk3boot/gk3boot-stage1.efi" ;; esac
    return 0
}
sc() {   # sc <名字> [vendor 的第一级]：旧布局（安装器装出来的直连条目与内核副本）
    S=$P/sc-$1; rm -rf "$S"; mkdir -p "$S"; bash "$H/mkesp.sh" "$S"; vendor "$1" "${2:-abi2}"
}
scn() {   # scn <名字> <ESP 上的第一级的种类 | none> [vendor 的第一级]：新布局（安装器装的第一级、gk3-android.conf、BOOTAA64.EFI）
    S=$P/sc-$1; rm -rf "$S"; mkdir -p "$S/esp/loader/entries" "$S/esp/EFI/gk3boot" "$S/esp/EFI/BOOT"
    printf 'MZvisor' > "$S/esp/EFI/BOOT/BOOTAA64.EFI"; printf '%s' "$ANDROID_ENTRY" > "$S/esp/loader/entries/gk3-android.conf"
    [ "$2" = none ] || cp "$(pe "$2")" "$S/esp/EFI/gk3boot/gk3boot.efi"
    vendor "$1" "${3:-abi2}"
}
prev() {   # prev <名字>：上一版设计在新布局上留下的版本目录、指针文件与登记文件
    _g=$P/sc-$1/esp/EFI/gk3boot; mkdir -p "$_g/0.4.0"
    mkpe "$_g/0.4.0/gk3boot.efi" z 3000 'gk3.s1abi=' 'androidboot.force_normal_boot'; printf '\037\213 fastboot' > "$_g/0.4.0/fastboot.img"
    printf '0.4.0\n' > "$_g/current"; printf 'GK3TRIAL 1\nversion=0.4.1\nslot=b\ntries=3\nid=0123456789abcdef\n' > "$_g/trial"
}
oldent() {   # oldent <场景> <文件名> <版本> <槽>：v1.0.0 的 HAL 部署的旧入口条目，与它的版本目录
    S=$P/sc-$1; mkdir -p "$S/esp/EFI/gk3boot/$3"
    [ -f "$S/esp/EFI/gk3boot/$3/gk3boot.efi" ] || cp "$EFIRAB" "$S/esp/EFI/gk3boot/$3/gk3boot.efi"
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
noleft() { ! find "$P/run/esp" -name '*.new' | grep -q .; }
# ESP 上改名的每个 .new（第一级、gk3*.conf，以及旧布局的直连条目与救援条目），之前都有一次 sync 已经看到它、内容与改名时
# 相同（写好之后、改名之前 sync 过；harness 的 sync 桩与 mv 桩记在 ops.log）。打印这样的改名有几次；有没 sync 过的，先打印
# "unsynced <目标>"。
synced() {
    awk '$1 == "new" { seen[$2 " " $3 " " $4] = 1; next }
         $1 == "mv" && $2 ~ /\.new$/ {
             n++; if (!(($2 " " $4 " " $5) in seen)) print "unsynced " $3 }
         END { print n + 0 }' "$P/run/ops.log"
}
mvs() { awk '$1 == "mv" { printf "%s ", $3 }' "$P/run/ops.log"; }   # 依次改名到的目标（相对 ESP）
# gk3-android.conf 的判定用例（与 tests/boot_control/run.sh 共用）
. "$H/../boot_control/android-entry-cases.sh"
mkdir -p "$P/entry-cases"; CASES=()   # 不用 mapfile：bash 3.2（macOS 自带的 /bin/bash）没有它
while IFS= read -r c; do CASES+=("$c"); done < <(entry_cases "$P/entry-cases")
[ "${#CASES[@]}" -ge 30 ] || { echo "gk3-android.conf 的判定用例表没有生成（${#CASES[@]} 项）"; exit 1; }
# 新布局写第一级要的空间（KB）：第一级 + 64 KiB；被覆盖的旧第一级算作可用
NEEDN=$(( $(wc -c < "$STAGE1") / 1024 + 64 )); OLDK=$(( $(wc -c < "$STAGE1O") / 1024 ))
# 旧布局：内核副本 56 MiB + 64 KiB，要写第一级时再加它
NEED0=$((57344 + 64)); NEEDS1=$((NEED0 + $(wc -c < "$STAGE1") / 1024 + 1))

for SH in ${GK3_PI_SHELLS:-mksh dash ksh}; do
command -v "$SH" >/dev/null || { echo "════════ ${SH}：没装，跳过"; continue; }
echo "════════ $SH"

echo "  旧布局：直连 a/b + 一个前缀多一位的假直连条目（只认 <32 位 hex>）⇒ 选中 $MID-android-b.conf"
sc d1
cp "$P/sc-d1/esp/loader/entries/$MID-android-b.conf" "$P/sc-d1/esp/loader/entries/X$MID-android-b.conf"
go d1
chk "RC=0、选中的是直连条目" '[ "$RC" = 0 ] && echo "$OUT" | grep -q "entry = $MID-android-b.conf"'
chk "直连条目options同步（旧结构的ramdisk：不加force_normal_boot）、内核写进slot_b" 'grep -qx "options    console=tty0 foo=bar androidboot.slot_suffix=_b" "$E/$MID-android-b.conf" && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = IMAGE ]'

echo "  名字像直连条目、linux 行被用户改过的不算（也不因它中止）"
sc d1b
sed 's#slot_b/Image#slot_b/Image-custom#; s#'"$MID"'#'"$MID2"'#g' "$P/sc-d1b/esp/loader/entries/$MID-android-b.conf" > "$P/sc-d1b/esp/loader/entries/$MID2-android-b.conf"
go d1b
chk "RC=0、选中 $MID 的、用户的那个原样" '[ "$RC" = 0 ] && echo "$OUT" | grep -q "entry = $MID-android-b.conf" && grep -q "Image-custom" "$E/$MID2-android-b.conf" && grep -q "^options    old" "$E/$MID2-android-b.conf"'

echo "  解包器报first_stage_ramdisk=yes（recovery放在boot里）⇒ 直连条目多一项androidboot.force_normal_boot=1；已带的不重复"
sc d2
OUT=$(GK3_PI_FIRST_STAGE=yes bash "$H/harness.sh" "$SH" "$P/sc-d2" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、options = cmdline + slot_suffix + force_normal_boot" '[ "$RC" = 0 ] && grep -qx "options    console=tty0 foo=bar androidboot.slot_suffix=_b androidboot.force_normal_boot=1" "$E/$MID-android-b.conf"'
sc d2b
OUT=$(GK3_PI_FIRST_STAGE=yes GK3_PI_CMDLINE="console=tty0 androidboot.force_normal_boot=1" bash "$H/harness.sh" "$SH" "$P/sc-d2b" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、cmdline里已带force_normal_boot时不重复" '[ "$RC" = 0 ] && grep -qx "options    console=tty0 androidboot.force_normal_boot=1 androidboot.slot_suffix=_b" "$E/$MID-android-b.conf"'

echo "  直连条目改名失败 ⇒ 记 WARNING、原条目一字不改、不留 .new，OTA 照常完成"
sc d3; D0=$(md5q "$P/sc-d3/esp/loader/entries/$MID-android-b.conf")
GK3_PI_FAIL_MV=/$MID-android-b.conf go d3
chk "RC=0、日志有 WARNING、直连条目不变、没有 .new" '[ "$RC" = 0 ] && echo "$OUT" | grep -q "WARNING: could not sync the entry options" && [ "$(md5q "$E/$MID-android-b.conf")" = "$D0" ] && noleft'

echo "  新布局、ESP 上已是第一级 ABI 2（与 vendor 的构建不同也算）⇒ 一字不写；上一版设计留下的版本目录、current、trial 不碰"
scn n1 esp; prev n1; N0=$(snap "$P/sc-n1/esp"); go n1
chk "RC=0、ESP 一字未改、日志说第一级已是 ABI 2" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ] && echo "$OUT" | grep -q "first stage EFI/gk3boot/gk3boot.efi is already of ABI 2; leaving it"'
chk "没有改名、没有 .new、没有内核副本" '[ "$(synced)" = 0 ] && noleft && ! ls "$P/run/esp" | grep -q "$MID"'
for v in none nodir old; do
    vendor n1 $v; go n1
    chk "vendor 的第一级：$(pdesc $v) ⇒ 用不着它，RC=0、ESP 一字未改" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ]'
done

echo "  新布局、ESP 上是上一版设计的第一级（有 gk3boot-stage1 的标记、没有 s1abi=2）⇒ 经 .new、sync、比对后改名，换成 vendor 的那一份"
scn n2 old; prev n2; N0=$(snap "$P/sc-n2/esp"); go n2
chk "RC=0、第一级与 vendor 的逐字节相同、日志说明换掉的原因" '[ "$RC" = 0 ] && same "$STAGE1" "$GD/gk3boot.efi" && echo "$OUT" | grep -q "is not of ABI 2 (it cannot load the second stage from the boot image); replacing it" && echo "$OUT" | grep -q "wrote EFI/gk3boot/gk3boot.efi ($(wc -c < "$STAGE1") bytes, read back OK)"'
chk "只改名一次（gk3boot.efi.new → gk3boot.efi），之前已 sync；没有 .new" '[ "$(synced)" = 1 ] && [ "$(mvs)" = "EFI/gk3boot/gk3boot.efi " ] && grep -q "^mv EFI/gk3boot/gk3boot.efi.new EFI/gk3boot/gk3boot.efi " "$P/run/ops.log" && noleft'
chk "其余文件一个没变（版本目录、current、trial、gk3-android.conf、BOOTAA64.EFI）、不同步内核" '[ "$(snap "$P/run/esp" | grep -v " ./EFI/gk3boot/gk3boot.efi$")" = "$(echo "$N0" | grep -v " ./EFI/gk3boot/gk3boot.efi$")" ] && ! ls "$P/run/esp" | grep -q "$MID"'
rm -rf "$P/sc-n2/esp"; cp -R "$P/run/esp" "$P/sc-n2/esp"; N0=$(snap "$P/sc-n2/esp"); go n2
chk "在结果上再跑一次 ⇒ 已是 ABI 2，ESP 一字未改" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ] && [ "$(synced)" = 0 ]'

echo "  新布局、ESP 上的 gk3boot.efi 不是 ABI 2 的第一级 ⇒ 同样换成 vendor 的那一份"
for k in second nover abi1 nomz empty; do
    scn n2b $k; go n2b
    chk "$(pdesc $k) ⇒ RC=0、换成 vendor 的、改名一次" '[ "$RC" = 0 ] && same "$STAGE1" "$GD/gk3boot.efi" && [ "$(synced)" = 1 ] && noleft'
done

echo "  新布局、ESP 上没有第一级（也没有直连条目）⇒ 两种布局都不是，中止、ESP 不变"
scn n3 none; N0=$(snap "$P/sc-n3/esp"); go n3
chk "RC=1、说明原因、ESP 一字未改" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "neither the gk3boot first stage" && [ "$(snap "$P/run/esp")" = "$N0" ]'
prev n3; N0=$(snap "$P/sc-n3/esp"); go n3
chk "只剩上一版设计的版本目录、current、trial 时也一样" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "neither the gk3boot first stage" && [ "$(snap "$P/run/esp")" = "$N0" ]'

echo "  新布局、第一级要换，vendor 里没有可用的 ABI 2 第一级 ⇒ 改动 ESP 之前就中止，原来的第一级不动"
for v in none nodir old second nover nomz; do
    scn n4 old "$v"; N0=$(snap "$P/sc-n4/esp"); go n4
    chk "vendor 的第一级：$(pdesc $v) ⇒ RC=1、说明原因、ESP 一字未改、没有改名" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "gk3boot-stage1.efi in the new vendor is missing or is not a gk3boot first stage of ABI 2" && [ "$(snap "$P/run/esp")" = "$N0" ] && [ "$(synced)" = 0 ]'
done

echo "  新布局、写第一级失败 ⇒ 中止 OTA，原来的第一级不动、不留 .new"
scn n5 old; GK3_PI_FAIL_CP=/EFI/gk3boot/gk3boot.efi.new go n5
chk "cp 失败 ⇒ RC=1、说明原因、仍是原来的第一级" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "writing the first stage EFI/gk3boot/gk3boot.efi failed" && same "$STAGE1O" "$GD/gk3boot.efi" && noleft'
GK3_PI_FAIL_MV=/EFI/gk3boot/gk3boot.efi go n5
chk "改名失败 ⇒ RC=1、仍是原来的第一级" '[ "$RC" = 1 ] && same "$STAGE1O" "$GD/gk3boot.efi" && noleft'

echo "  新布局、空间不够：要 ${NEEDN} KB（第一级 + 64 KiB），被覆盖的旧第一级（${OLDK} KB）算作可用 ⇒ 中止，原来的第一级不动"
scn n6 old; FREE_KB=$((NEEDN - OLDK)) go n6
chk "剩 $((NEEDN - OLDK)) KB ⇒ RC=1、说明原因" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "not enough space on the ESP for the gk3boot first stage" && same "$STAGE1O" "$GD/gk3boot.efi"'
FREE_KB=$((NEEDN - OLDK + 1)) go n6
chk "多 1 KB ⇒ 够" '[ "$RC" = 0 ] && same "$STAGE1" "$GD/gk3boot.efi"'

echo "  旧布局迁移（目标 b）：b 有旧入口条目、a 只有 +3 的、另有 .staged、gk3prev、gk3boot-tools.conf"
sc o1; oldent o1 gk3boot-android-b.conf "$V0" b; oldent o1 gk3boot-android-a+3.conf "$V0" a
printf 'efi /EFI/gk3boot/%s/gk3boot.efi\n' "$V0" > "$P/sc-o1/esp/loader/entries/gk3boot-android-a.conf.staged"
printf 'title      Android (previous loader)\nsort-key   0gk3prev\nefi        /EFI/gk3boot/0.2.9/gk3boot.efi\n' > "$P/sc-o1/esp/loader/entries/gk3prev-android-b.conf"
printf 'title      Android fastboot / boot menu\nsort-key   0gk3tools\nefi        /EFI/gk3boot/%s/gk3boot.efi\noptions    gk3.action=fastboot\n' "$V0" > "$P/sc-o1/esp/loader/entries/gk3boot-tools.conf"
LC0=$(md5q "$P/sc-o1/esp/loader/loader.conf"); PR0=$(md5q "$P/sc-o1/esp/loader/entries/gk3prev-android-b.conf"); TL0=$(md5q "$P/sc-o1/esp/loader/entries/gk3boot-tools.conf")
V00=$(md5q "$P/sc-o1/esp/EFI/gk3boot/$V0/gk3boot.efi"); A30=$(md5q "$P/sc-o1/esp/loader/entries/gk3boot-android-a+3.conf")
OUT=$(GK3_PI_FIRST_STAGE=yes bash "$H/harness.sh" "$SH" "$P/sc-o1" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、内核副本与直连条目照常同步" '[ "$RC" = 0 ] && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = IMAGE ] && grep -q "androidboot.force_normal_boot=1" "$E/$MID-android-b.conf"'
chk "第一级 = vendor 的 gk3boot-stage1.efi；gk3-android.conf 是 71 字节的正文" 'same "$STAGE1" "$GD/gk3boot.efi" && [ "$(cat "$E/gk3-android.conf"; echo x)" = "${ANDROID_ENTRY}x" ] && [ $(($(wc -c < "$E/gk3-android.conf"))) = 71 ]'
chk "EFI/gk3boot 下只多了第一级：没有新的版本目录、current、trial；$V0/ 原样" '[ "$(gls)" = "$V0 gk3boot.efi " ] && [ "$(md5q "$GD/$V0/gk3boot.efi")" = "$V00" ]'
chk "gk3boot-android-b.conf 只换 efi 行、删 version 行，其余逐字节" '[ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ]'
chk "当前槽 a 的旧入口条目（+3）与它的 .staged 一字未改：OTA 中断或不切槽时旧 ROM 照常经它启动" '[ "$(md5q "$E/gk3boot-android-a+3.conf")" = "$A30" ] && [ -f "$E/gk3boot-android-a.conf.staged" ]'
chk "条目 = gk3-android、a 的 +3 与 .staged、b、tools、gk3prev" '[ "$(gk)" = "gk3-android.conf gk3boot-android-a+3.conf gk3boot-android-a.conf.staged gk3boot-android-b.conf gk3boot-tools.conf gk3prev-android-b.conf " ]'
chk "gk3prev、gk3boot-tools.conf、loader.conf 一字未改；没有 .new" '[ "$(md5q "$E/gk3prev-android-b.conf")" = "$PR0" ] && [ "$(md5q "$E/gk3boot-tools.conf")" = "$TL0" ] && [ "$(md5q "$P/run/esp/loader/loader.conf")" = "$LC0" ] && noleft'
chk "改名之前都已 sync：直连条目、第一级、gk3-android.conf、目标槽的旧入口条目，共 4 次" '[ "$(synced)" = 4 ]'
chk "顺序：直连条目、第一级、gk3-android.conf，最后才是目标槽的旧入口条目" '[ "$(mvs)" = "loader/entries/$MID-android-b.conf EFI/gk3boot/gk3boot.efi loader/entries/gk3-android.conf loader/entries/gk3boot-android-b.conf " ]'
rm -rf "$P/o1-esp"; cp -R "$P/run/esp" "$P/o1-esp"

echo "  在上一项的结果上再跑一次（同一份 vendor）⇒ 幂等：ESP 一字不变"
rm -rf "$P/sc-o1/esp"; cp -R "$P/o1-esp" "$P/sc-o1/esp"; N0=$(snap "$P/o1-esp")
OUT=$(GK3_PI_FIRST_STAGE=yes bash "$H/harness.sh" "$SH" "$P/sc-o1" 1 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p')
chk "RC=0、ESP 与第一次的结果相同（内核副本照旧重写成同样的内容）、第一级不再写" '[ "$RC" = 0 ] && [ "$(snap "$P/run/esp")" = "$N0" ] && echo "$OUT" | grep -q "already of ABI 2; leaving it"'

echo "  目标槽 b 没有旧入口条目、a 有 ⇒ b 新建、a 不动"
sc o2; oldent o2 gk3boot-android-a.conf 0.2.8 a; A0=$(md5q "$P/sc-o2/esp/loader/entries/gk3boot-android-a.conf"); go o2
chk "RC=0、b 是新建的四行（options 带 gk3.hint=b gk3.dispatch=1）、a 一字未改" '[ "$RC" = 0 ] && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ] && [ "$(md5q "$E/gk3boot-android-a.conf")" = "$A0" ]'

echo "  off 模式 / 从未部署过 gk3boot（没有旧入口条目）⇒ 只新建目标槽 b 的"
sc o5; go o5
chk "RC=0、b 是新建的、没有 a 的、EFI/gk3boot 下只有第一级" '[ "$RC" = 0 ] && [ ! -e "$E/gk3boot-android-a.conf" ] && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ] && [ "$(gls)" = "gk3boot.efi " ]'

echo "  ESP 上已是 ABI 2 的第一级、gk3-android.conf 已在（内容不同、能经第一级启动）⇒ 都不动"
sc o6; oldent o6 gk3boot-android-b.conf "$V0" b; cp "$STAGE1E" "$P/sc-o6/esp/EFI/gk3boot/gk3boot.efi"
printf 'title      Android (mine)\nefi        /EFI/gk3boot/gk3boot.efi\n' > "$P/sc-o6/esp/loader/entries/gk3-android.conf"; go o6
chk "RC=0、两个都原样、旧条目照常改写" '[ "$RC" = 0 ] && same "$STAGE1E" "$GD/gk3boot.efi" && grep -q "(mine)" "$E/gk3-android.conf" && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ]'

echo "  ESP 上已有上一版设计的第一级（没有 s1abi=2）⇒ 换成 vendor 的那一份，照常迁移"
sc o6c; oldent o6c gk3boot-android-b.conf "$V0" b; cp "$STAGE1O" "$P/sc-o6c/esp/EFI/gk3boot/gk3boot.efi"; go o6c
chk "RC=0、第一级换成 vendor 的、旧条目照常改写" '[ "$RC" = 0 ] && same "$STAGE1" "$GD/gk3boot.efi" && echo "$OUT" | grep -q "replacing it" && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ]'

echo "  gk3-android.conf 已在：能经第一级启动的不动；不能的（空的、写到一半断电留下的、被改过的）重写成正文，记 WARNING（用例与 HAL 的测试共用）"
for c in "${CASES[@]}"; do
    read -r name want what <<< "$c"
    sc o6b; oldent o6b gk3boot-android-b.conf "$V0" b; cp "$P/entry-cases/$name.conf" "$P/sc-o6b/esp/loader/entries/gk3-android.conf"
    go o6b
    if [ "$want" = 1 ]; then
        chk "${what}（$name）⇒ RC=0、原样、没有 WARNING；其余 3 次改名之前都已 sync" '[ "$RC" = 0 ] && cmp -s "$P/entry-cases/$name.conf" "$E/gk3-android.conf" && ! echo "$OUT" | grep -q "WARNING: loader/entries/gk3-android.conf" && [ "$(synced)" = 3 ]'
    else
        chk "${what}（$name）⇒ RC=0、换成 71 字节的正文、日志有 WARNING；连同它 4 次改名之前都已 sync" '[ "$RC" = 0 ] && [ "$(cat "$E/gk3-android.conf"; echo x)" = "${ANDROID_ENTRY}x" ] && echo "$OUT" | grep -q "WARNING: loader/entries/gk3-android.conf would not boot Android through the first stage" && [ "$(synced)" = 4 ]'
    fi
done

echo "  用完计数的 +0-3 与 +3 并存（b）、a 是不带计数的 ⇒ b 以任一份为原件改名，带计数的都删"
sc o7; oldent o7 gk3boot-android-a.conf "$V0" a; oldent o7 gk3boot-android-b+0-3.conf "$V0" b; oldent o7 gk3boot-android-b+3.conf "$V0" b; go o7
chk "RC=0、只剩 gk3boot-android-{a,b}.conf，正文对" '[ "$RC" = 0 ] && [ "$(gk)" = "gk3-android.conf gk3boot-android-a.conf gk3boot-android-b.conf " ] && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ]'

echo "  第一级与 gk3-android.conf 都早于改写旧条目：第一级写失败（cp）⇒ 中止，旧条目原样、没有 gk3-android.conf"
sc o8; oldent o8 gk3boot-android-b.conf "$V0" b; oldent o8 gk3boot-android-a+3.conf "$V0" a; B0=$(md5q "$P/sc-o8/esp/loader/entries/gk3boot-android-b.conf")
GK3_PI_FAIL_CP=/EFI/gk3boot/gk3boot.efi.new go o8
chk "RC=1、旧条目原样（b 未改写、a+3 还在）、没有第一级与 gk3-android.conf、没有 .new" '[ "$RC" = 1 ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ] && [ -f "$E/gk3boot-android-a+3.conf" ] && [ ! -e "$GD/gk3boot.efi" ] && [ ! -e "$E/gk3-android.conf" ] && noleft'

echo "  第一级改名失败 ⇒ 中止，之后的一步都不做"
GK3_PI_FAIL_MV=/EFI/gk3boot/gk3boot.efi go o8
chk "RC=1、没有第一级与 gk3-android.conf、旧条目原样、没有 .new" '[ "$RC" = 1 ] && [ ! -e "$GD/gk3boot.efi" ] && [ ! -e "$E/gk3-android.conf" ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ] && noleft'

echo "  gk3-android.conf 写失败 ⇒ 中止，旧条目原样，第一级已写"
GK3_PI_FAIL_MV=/loader/entries/gk3-android.conf go o8
chk "RC=1、旧条目原样、第一级在" '[ "$RC" = 1 ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ] && [ -f "$E/gk3boot-android-a+3.conf" ] && same "$STAGE1" "$GD/gk3boot.efi" && noleft'

echo "  改写目标槽的旧条目失败 ⇒ 中止（前面几步都已写好），当前槽的旧条目原样"
GK3_PI_FAIL_MV=/loader/entries/gk3boot-android-b.conf go o8
chk "RC=1、第一级、gk3-android.conf 都在；b 未改写、a+3 原样" '[ "$RC" = 1 ] && [ -f "$GD/gk3boot.efi" ] && [ -f "$E/gk3-android.conf" ] && [ "$(md5q "$E/gk3boot-android-b.conf")" = "$B0" ] && [ -f "$E/gk3boot-android-a+3.conf" ] && noleft'

echo "  旧布局、vendor 里没有可用的 ABI 2 第一级 ⇒ 同步内核之前就中止，ESP 一字未改"
for v in none nodir old second nover nomz; do
    sc o13 "$v"; oldent o13 gk3boot-android-b.conf "$V0" b; N0=$(snap "$P/sc-o13/esp"); go o13
    chk "vendor 的第一级：$(pdesc $v) ⇒ RC=1、说明原因、ESP 一字未改（内核副本仍是旧的）" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "gk3boot-stage1.efi in the new vendor is missing or is not a gk3boot first stage of ABI 2" && [ "$(snap "$P/run/esp")" = "$N0" ] && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = OLDIMG ]'
done
sc o13 none; oldent o13 gk3boot-android-b.conf "$V0" b; cp "$STAGE1O" "$P/sc-o13/esp/EFI/gk3boot/gk3boot.efi"; N0=$(snap "$P/sc-o13/esp"); go o13
chk "ESP 上是上一版设计的第一级（要换）⇒ 同样中止、ESP 一字未改" '[ "$RC" = 1 ] && [ "$(snap "$P/run/esp")" = "$N0" ]'
cp "$STAGE1E" "$P/sc-o13/esp/EFI/gk3boot/gk3boot.efi"; go o13
chk "ESP 上已是 ABI 2 ⇒ 用不着 vendor 的那一份，照常迁移" '[ "$RC" = 0 ] && same "$STAGE1E" "$GD/gk3boot.efi" && [ "$(cat "$E/gk3boot-android-b.conf")" = "$(migrated b)" ]'

echo "  旧布局的空间检查：内核副本 ${NEED0} KB，要写第一级时另加它（共 ${NEEDS1} KB）⇒ 不够时同步内核之前就中止"
sc o14; FREE_KB=$NEEDS1 go o14
chk "要写第一级、剩 ${NEEDS1} KB ⇒ RC=1、说明原因、内核副本仍是旧的" '[ "$RC" = 1 ] && echo "$OUT" | grep -q "not enough space on the ESP (about" && [ "$(cat "$P/run/esp/$MID/android/slot_b/Image")" = OLDIMG ]'
FREE_KB=$((NEEDS1 + 1)) go o14
chk "多 1 KB ⇒ 够" '[ "$RC" = 0 ] && same "$STAGE1" "$GD/gk3boot.efi"'
mkdir -p "$P/sc-o14/esp/EFI/gk3boot"; cp "$STAGE1E" "$P/sc-o14/esp/EFI/gk3boot/gk3boot.efi"; FREE_KB=$((NEED0 + 1)) go o14
chk "ESP 上已是 ABI 2（不写第一级）⇒ 不算第一级，剩 $((NEED0 + 1)) KB 就够" '[ "$RC" = 0 ] && same "$STAGE1E" "$GD/gk3boot.efi"'

echo "  旧布局迁移时 loader.conf 一字不改（timeout 15、default 行都留着；default 行由 HAL 在迁移之后删）"
sc t1; mkdir -p "$P/sc-t1/esp/EFI/Microsoft/Boot"; printf 'MZwin' > "$P/sc-t1/esp/EFI/Microsoft/Boot/bootmgfw.efi"
LC0=$(md5q "$P/sc-t1/esp/loader/loader.conf"); go t1
chk "RC=0、loader.conf 不变" '[ "$RC" = 0 ] && [ "$(md5q "$P/run/esp/loader/loader.conf")" = "$LC0" ]'

# ── 救援条目 ──
# 期望值按旧版安装器写救援条目的规则对同一份 cmdline 算一遍（postinstall 必须与它逐字相同）
RCL="androidboot.hardware=gaokun3 init=/init firmware_class.path=/vendor/firmware/ console=tty0 clk_ignore_unused gk3.x=1"
RWANT="$(printf '%s\n' "$RCL" | tr ' ' '\n' | grep -v -e '^androidboot\.' -e '^init=' -e '^firmware_class\.path=' -e '^$' | tr '\n' ' ')loglevel=3 panic=10 gk3.squash=/gaokun3/rescue.squashfs"
resc() {   # resc <场景> <文件名> <槽> <title> <options>：放一条安装器样式的救援条目
    printf 'title      %s\nversion    gaokun3-rescue\nsort-key   linux1\nlinux      /%s/android/slot_%s/Image\ndevicetree /%s/android/slot_%s/gaokun3.dtb\ninitrd     /%s/rescue/initramfs.img\noptions    %s\n' \
        "$4" "$MID" "$3" "$MID" "$3" "$MID" "$5" > "$P/sc-$1/esp/loader/entries/$2"
}
gor() { OUT=$(GK3_PI_CMDLINE="$RCL" bash "$H/harness.sh" "$SH" "$P/sc-$1" "$2" 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p'); }
opt() { sed -n 's/^options *//p' "$E/$1"; }

echo "  老机器（v1.0 之前装的：只有借 slot_a 的 rescue.conf、旧标题、旧 options），OTA 到 b ⇒ 派生 rescue-b.conf"
sc r1; resc r1 "$MID-rescue.conf" a "gaokun3 rescue (runs from RAM)" "old loglevel=4 panic=10 gk3.squash=/gaokun3/rescue.squashfs"
gor r1 1
chk "RC=0、期望值算得出来（${RWANT}）" '[ "$RC" = 0 ] && [ -n "$RWANT" ] && ! echo "$RWANT" | grep -q androidboot'
chk "rescue-b.conf：借 slot_b 的内核与 dtb、initramfs 不变" 'grep -q "^linux      /$MID/android/slot_b/Image$" "$E/$MID-rescue-b.conf" && grep -q "^devicetree /$MID/android/slot_b/gaokun3.dtb$" "$E/$MID-rescue-b.conf" && grep -q "^initrd     /$MID/rescue/initramfs.img$" "$E/$MID-rescue-b.conf"'
chk "rescue-b.conf：options 按安装器的规则从新 cmdline 派生、标题 / version / sort-key 改好" '[ "$(opt "$MID-rescue-b.conf")" = "$RWANT" ] && grep -q "^title      gaokun3 rescue (slot b kernel)$" "$E/$MID-rescue-b.conf" && grep -q "^version    gaokun3-rescue-b$" "$E/$MID-rescue-b.conf" && grep -q "^sort-key   linux2$" "$E/$MID-rescue-b.conf"'
chk "rescue.conf（借 slot_a，内核没换）原样不动" '[ "$(opt "$MID-rescue.conf")" = "old loglevel=4 panic=10 gk3.squash=/gaokun3/rescue.squashfs" ] && grep -q "(runs from RAM)" "$E/$MID-rescue.conf"'
chk "没有留下 .new" 'noleft'
chk "改名之前都已 sync：直连条目 b、派生的 rescue-b.conf、再改写它的 options，以及迁移写入的 3 个文件（第一级、gk3-android.conf、目标槽新建的入口条目），共 6 次" '[ "$(synced)" = 6 ]'

echo "  两条都在，OTA 到 a ⇒ 只同步 rescue.conf（并把旧标题改成 slot a kernel），rescue-b.conf 不动"
sc r2; resc r2 "$MID-rescue.conf" a "gaokun3 rescue (runs from RAM)" "old gk3.squash=/gaokun3/rescue.squashfs"
resc r2 "$MID-rescue-b.conf" b "gaokun3 rescue (slot b kernel)" "oldb gk3.squash=/gaokun3/rescue.squashfs"
gor r2 0
chk "RC=0、rescue.conf 的 options = 安装器规则、标题改成 slot a kernel" '[ "$RC" = 0 ] && [ "$(opt "$MID-rescue.conf")" = "$RWANT" ] && grep -q "^title      gaokun3 rescue (slot a kernel)$" "$E/$MID-rescue.conf"'
chk "rescue-b.conf 不动、直连条目 a 照常同步" '[ "$(opt "$MID-rescue-b.conf")" = "oldb gk3.squash=/gaokun3/rescue.squashfs" ] && [ "$(opt "$MID-android-a.conf")" = "$RCL androidboot.slot_suffix=_a" ]'
chk "改名之前都已 sync：直连条目 a、rescue.conf，以及迁移写入的 3 个文件，共 5 次" '[ "$(synced)" = 5 ]'

echo "  两条都在，OTA 到 b ⇒ 同步 rescue-b.conf，不再派生第二份"
sc r3; resc r3 "$MID-rescue.conf" a "gaokun3 rescue (slot a kernel)" "olda gk3.squash=/gaokun3/rescue.squashfs"
resc r3 "$MID-rescue-b.conf" b "gaokun3 rescue (slot b kernel)" "oldb gk3.squash=/gaokun3/rescue.squashfs"
gor r3 1
chk "rescue-b.conf 同步、rescue.conf 不动、条目数不变" '[ "$RC" = 0 ] && [ "$(opt "$MID-rescue-b.conf")" = "$RWANT" ] && [ "$(opt "$MID-rescue.conf")" = "olda gk3.squash=/gaokun3/rescue.squashfs" ] && [ "$(ls "$E" | grep -c rescue)" = 2 ]'
chk "改名之前都已 sync：直连条目 b、rescue-b.conf，以及迁移写入的 3 个文件，共 5 次" '[ "$(synced)" = 5 ]'

echo "  不是安装器写的（手写的、没有 gk3.squash=/gaokun3/rescue.squashfs）⇒ 不碰、不派生"
sc r4; resc r4 "$MID-rescue.conf" a "my rescue" "console=tty0 gk3.squash=/my/own.squashfs"
gor r4 1
chk "RC=0、没有派生 rescue-b.conf、原条目不变" '[ "$RC" = 0 ] && [ ! -e "$E/$MID-rescue-b.conf" ] && [ "$(opt "$MID-rescue.conf")" = "console=tty0 gk3.squash=/my/own.squashfs" ]'
gor r4 0
chk "OTA 到 a 也不碰它" '[ "$RC" = 0 ] && [ "$(opt "$MID-rescue.conf")" = "console=tty0 gk3.squash=/my/own.squashfs" ]'

echo "  没装救援系统 ⇒ 什么都不多出来"
sc r5; gor r5 1
chk "RC=0、没有任何 rescue 条目" '[ "$RC" = 0 ] && ! ls "$E" | grep -q rescue'
done

# ── 交叉：postinstall → HAL ──
D=$TO/boot_control/driver; GM=$TO/boot_control/gk3-misc
if [ -x "$D" ] && [ -x "$GM" ] && [ -n "${SH:-}" ]; then
    SH=$(for s in ${GK3_PI_SHELLS:-mksh dash ksh}; do command -v "$s" >/dev/null && { echo "$s"; break; }; done)
    echo "════════ 交叉：postinstall（$SH）→ HAL 开机完成（$D）；misc 由 gk3boot 的 gk3-misc init 初始化"
    T=$P/x; HE=$T/esp
    hal() {   # hal <s1> <槽>：把 ESP 交给 HAL（ESP 挂载点与 misc 是 boot_control 测试换好的路径）
        B=$TO/boot_control/t; rm -rf "$B"; mkdir -p "$B/efivars"; cp -R "$HE" "$B/esp"; cp "$T/misc.img" "$B/misc.img"
        { [ -n "$1" ] && echo "ro.boot.gk3boot.s1=$1"; echo "ro.boot.slot_suffix=_$2"; } > "$B/props"
        OUT=$(GK3T_PROPS="$B/props" "$D" run 2>"$T/hal.log")
        rm -rf "$HE"; cp -R "$B/esp" "$HE"; cp "$B/misc.img" "$T/misc.img"
    }
    hp() { echo "$OUT" | sed -n "s/^bootentry\.$1=//p"; }
    tree() { (cd "$HE" && find . -type f | LC_ALL=C sort | tr '\n' ' '); }
    gkd() { "$GM" dump "$T/misc.img"; }
    unnotified() { gkd | grep -E '^ +#[0-9]+ ' | grep -cv '(notified)'; }
    pi() {   # pi [目标槽 0|1（默认 1）]：用 vendor 的 ABI 2 第一级跑 postinstall，结果写回 $HE
        rm -rf "$P/sc-x"; mkdir -p "$P/sc-x"; cp -R "$HE" "$P/sc-x/esp"; vendor x abi2
        OUT=$(bash "$H/harness.sh" "$SH" "$P/sc-x" "${1:-1}" 2>&1); RC=$(echo "$OUT" | LC_ALL=C sed -n 's/^RC=//p'); rm -rf "$HE"; cp -R "$P/run/esp" "$HE"; }
    minit() { head -c 65536 /dev/zero > "$T/misc.img"; "$GM" init "$T/misc.img" --slot a > "$T/init.log"; }

    echo "  新布局（上一版设计的安装器装的：ABI 1 的第一级、版本目录、current、trial）→ OTA → postinstall 换第一级 → 经第一级开机完成"
    rm -rf "$T"; mkdir -p "$T"; scn xn old; prev xn; cp -R "$P/sc-xn/esp" "$HE"; minit; IR=$?
    chk "gk3-misc init（不再带 --s2ver）成功：记录有效、只有一条未通知的 migrated" '[ "$IR" = 0 ] && grep -q "^MISCINIT slot=a " "$T/init.log" && gkd | grep -q "^GK3      valid " && [ "$(unnotified)" = 1 ] && gkd | grep -qE "^ +#1 migrated "'
    pi
    chk "postinstall RC=0、第一级换成 vendor 的；版本目录、current、trial 原样" '[ "$RC" = 0 ] && same "$STAGE1" "$HE/EFI/gk3boot/gk3boot.efi" && [ "$(tree)" = "./EFI/BOOT/BOOTAA64.EFI ./EFI/gk3boot/0.4.0/fastboot.img ./EFI/gk3boot/0.4.0/gk3boot.efi ./EFI/gk3boot/current ./EFI/gk3boot/gk3boot.efi ./EFI/gk3boot/trial ./loader/entries/gk3-android.conf " ]'
    hal 0.5.0 b
    chk "HAL：读写挂一次，删掉没有条目引用的版本目录 0.4.0/，其余文件原样；error 空、notify 空" 'echo "$OUT" | grep -qx "mounts: ro=1 rw=1" && [ "$(tree)" = "./EFI/BOOT/BOOTAA64.EFI ./EFI/gk3boot/current ./EFI/gk3boot/gk3boot.efi ./EFI/gk3boot/trial ./loader/entries/gk3-android.conf " ] && [ -z "$(hp error)" ] && [ -z "$(hp notify)" ]'
    chk "misc：记录仍有效、boot_streak=0、migrated 已标为已通知" 'gkd | grep -q "^GK3      valid .*boot_streak=0" && [ "$(unnotified)" = 0 ]'
    X0=$(snap "$HE"); M0=$(md5q "$T/misc.img"); hal 0.5.0 b
    chk "下一次开机：只读挂、ESP 与 misc 都不写" 'echo "$OUT" | grep -qx "mounts: ro=1 rw=0" && [ "$(snap "$HE")" = "$X0" ] && [ "$(md5q "$T/misc.img")" = "$M0" ]'
    pi 0
    chk "下一次 OTA（目标 a）：第一级已是 ABI 2 ⇒ RC=0、ESP 一字未改" '[ "$RC" = 0 ] && [ "$(snap "$HE")" = "$X0" ]'

    echo "  旧布局迁移：v1.0.0（gk3-misc init）→ OTA → postinstall 迁移 → 开机完成 → 迁移清理"
    rm -rf "$T"; mkdir -p "$T"; sc xo nodir; oldent xo gk3boot-android-a.conf "$V0" a; cp -R "$P/sc-xo/esp" "$HE"; minit
    LCW=$(grep -v '^default ' "$HE/loader/loader.conf")
    pi
    chk "postinstall RC=0：旧条目改指第一级、第一级与 gk3-android.conf 写好；EFI/gk3boot 下没有新的版本目录、current、trial" '[ "$RC" = 0 ] && grep -qx "efi        /EFI/gk3boot/gk3boot.efi" "$HE/loader/entries/gk3boot-android-b.conf" && same "$STAGE1" "$HE/EFI/gk3boot/gk3boot.efi" && [ "$(cd "$HE/EFI/gk3boot" && LC_ALL=C ls | tr "\n" " ")" = "$V0 gk3boot.efi " ]'
    X0=$(snap "$HE"); hal "" b
    chk "新系统经直连条目进来（不经第一级）⇒ HAL 不挂 ESP、不清理" 'echo "$OUT" | grep -qx "mounts: ro=0 rw=0" && [ "$(snap "$HE")" = "$X0" ]'
    hal 0.5.0 b
    chk "经第一级开机完成 ⇒ ESP 逐项只剩 loader.conf（少了 default 行）、gk3-android.conf 与第一级；$V0 的版本目录、内核副本、旧条目、直连条目都没了" '[ "$(tree)" = "./EFI/gk3boot/gk3boot.efi ./loader/entries/gk3-android.conf ./loader/loader.conf " ] && [ "$(cat "$HE/loader/loader.conf")" = "$LCW" ] && [ ! -e "$HE/$MID" ]'
    chk "读写挂一次、error 空；misc 里 boot_streak=0、事件都已通知" 'echo "$OUT" | grep -qx "mounts: ro=1 rw=1" && [ -z "$(hp error)" ] && gkd | grep -q "^GK3      valid .*boot_streak=0" && [ "$(unnotified)" = 0 ]'
    X0=$(snap "$HE"); hal 0.5.0 b
    chk "再开一次：只读挂、零写入" 'echo "$OUT" | grep -qx "mounts: ro=1 rw=0" && [ "$(snap "$HE")" = "$X0" ]'
    pi 0
    chk "下一次 OTA（目标 a）：已是新布局、第一级已是 ABI 2 ⇒ RC=0、ESP 一字未改" '[ "$RC" = 0 ] && echo "$OUT" | grep -q "ESP layout: new" && [ "$(snap "$HE")" = "$X0" ]'
else
    echo "════════ 交叉：跳过（先运行 tests/boot_control/run.sh 编出 HAL 的主机测试程序与 gk3-misc）"
fi
echo "══ postinstall：通过 ${PASS}，失败 ${FAIL}"
[ "$FAIL" = 0 ]
