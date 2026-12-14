#!/bin/bash
# boot_control HAL（device/huawei/gaokun3/boot_control/）的主机场景测试。
#
#   bash tests/boot_control/run.sh
#
# libgk3core的源码：在crDroid源码树中为bootable/gk3boot；单独检出本仓库时用GK3BOOT=<gk3boot仓库>指定，
# 版本与prebuilt-gk3boot/gk3boot.lock的commit相同。
# 产物放在${GK3_TEST_OUT:-${TMPDIR:-/tmp}/gaokun3-tests}/boot_control（含gk3boot的gk3-misc），postinstall测试的交叉一节会用到。
#
# 做法：把 HAL 的源码原样编成主机程序 —— 只把设备路径（/dev/block/by-name/misc、ESP 挂载点 /mnt/gaokun3_esp、
# /sys/firmware/efi/efivars）用 sed 换成测试目录；libbase 用 stub/ 里的最小桩（属性是一张表，WaitForProperty 轮询它）；
# EspSlot 换成 espstub.cpp（不真挂载、只数挂了几次只读 / 读写）；主机 libc 可能没有的 O_DIRECT / TEMP_FAILURE_RETRY
# 由 shim.h 补。ASan + UBSan，报告写进 $B/san.*，最后检查一个也没有。HAL 用到 <linux/fs.h>，只能在 Linux 上编。
# 假 efivarfs 是一个目录（EfiVars.h 的 kEfiVarsDir 换成 $T/efivars），文件按"4 字节属性 + 数据"存放；shim.h 把
# FS_IOC_GETFLAGS / SETFLAGS 换成记录调用次数的桩，用文件的写权限位表示 immutable。
#
# 覆盖的内容：
# - 开机完成时 GK3 记录第二级版本块的判定（提交、作废后标失败并保留 trial_ver、不动、失败时不改记录且不论是否经第一级、
#   失败时照样接管、记录丢了版本块时接管），指针文件补写，登记文件按 req_id 删除或保留，版本目录回收（保留当前版本、
#   进行中的试启动、未采纳的登记、条目里任何地方提到的 /EFI/gk3boot/<ver>/；不经第一级时不回收），失败的试启动目录不论是否
#   经第一级都删除（当前版本、指针、未采纳的登记、条目提到的除外；记录里的 FAILED 保留），清 streak 与事件、通知名单，
#   正常开机只读挂一次、零写入。
# - 从旧布局迁移之后的清理（loader.conf 只删我们的 default 行且其余字节不变、先于删条目；旧条目、直连条目（linux 行
#   改过的保留）、救援与 recovery 条目、ESP 副本、空的 <mid>/、旧布局的 LoaderEntryDefault），gk3-android.conf 缺失或
#   不能经第一级启动时不清理（判定用例在 android-entry-cases.sh，与 postinstall 的测试共用），清理之后同一次开机回收旧版本目录。
# - 启动管理器变量：开机不写 OneShot、重启时只在必须交给 gk3boot（BCB 待执行、当前槽未标成功、下次开机启动另一槽）时写、
#   迁移清理删掉了这次开机的条目时回到 Android 改用 gk3-android、五类请求、android-pending（BCB 非空、当前槽未标成功）、
#   no-bli、缺功能位、序号越界、immutable 桩被调用、超过 91 字节的 ID 跳过、不认识的请求、写失败与 efivarfs 没挂上。
# - 属性导出（HAL 启动后与开机完成后），rc 的 35 个触发器与 on shutdown。
# - EfiVars（efivarfs 上的变量读写）；另编一个小程序测找 ESP 的规则（真的 EspSlot.cpp，块设备换成目录、
#   mount 换成 espshim.h 的桩）。
# ⚠️ 测的是逻辑，不是 Android：SELinux、真 vfat（大小写、rename 覆盖）、真 efivarfs、O_DIRECT 对齐、属性服务都要上机看。
set -eu
H=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DT=$(cd "$H/../.." && pwd)                                    # device/huawei/gaokun3
G=${GK3BOOT:-}
if [ -z "$G" ]; then
    c=$DT/../../../bootable/gk3boot
    [ -f "$c/core/include/gk3core.h" ] && G=$(cd "$c" && pwd)
fi
[ -n "$G" ] && [ -f "$G/core/include/gk3core.h" ] ||
    { echo "未找到gk3boot的源码（core/include/gk3core.h）：用GK3BOOT=<gk3boot仓库>指定，版本见prebuilt-gk3boot/gk3boot.lock"; exit 2; }
grep -q gk3_s1_decide "$G/core/include/gk3core.h" ||
    { echo "$G 的 libgk3core 没有两级加载的接口（gk3_s1_decide）：要 0.4.0 或更新的 gk3boot"; exit 2; }
B=${GK3_TEST_OUT:-${TMPDIR:-/tmp}/gaokun3-tests}/boot_control; T=$B/t; D=$B/driver
rm -rf "$B"; mkdir -p "$B/src" "$B/core" "$B/misc"
BC=$DT/boot_control
sed -e "s#\"/dev/block/by-name/misc\"#\"$T/misc.img\"#" "$BC/Gk3Boot.cpp" > "$B/src/Gk3Boot.cpp"
grep -q "$T/misc.img" "$B/src/Gk3Boot.cpp" || { echo "Gk3Boot.cpp 的 misc 路径替换没生效（常量改名了？）"; exit 1; }
sed -e "s#\"/mnt/gaokun3_esp\"#\"$T/esp\"#" "$BC/EspSlot.h" > "$B/src/EspSlot.h"
grep -q "$T/esp" "$B/src/EspSlot.h" || { echo "EspSlot.h 的 kEspRoot 替换没生效"; exit 1; }
cp "$BC/Gk3Boot.h" "$B/src/"
sed -e "s#\"/sys/firmware/efi/efivars\"#\"$T/efivars\"#" "$BC/EfiVars.h" > "$B/src/EfiVars.h"
grep -q "$T/efivars" "$B/src/EfiVars.h" || { echo "EfiVars.h 的 kEfiVarsDir 替换没生效"; exit 1; }
cp "$BC/EfiVars.cpp" "$BC/Bli.cpp" "$BC/Bli.h" "$B/src/"
CF=(-std=gnu17 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -I"$G/core/include")
for f in "$G"/core/src/*.c; do
    clang "${CF[@]}" -c "$f" -o "$B/core/$(basename "$f" .c).o"
done
# gk3boot 的 gk3-misc（init / dump），postinstall 测试的交叉一节用它初始化与检查 misc
clang "${CF[@]}" -c "$G/misc/gk3-misc.c" -o "$B/misc/gk3-misc.o"
clang "$B/misc/gk3-misc.o" "$B"/core/*.o -o "$B/gk3-misc"
# 与 Soong 一样用 gnu++20（GNU 模式下 linux 等是预定义宏）
CXXF=(-std=gnu++20 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined
      -include "$H/shim.h" -I"$H/stub" -I"$B/src" -I"$G/core/include")
for f in "$B/src/Gk3Boot.cpp" "$B/src/EfiVars.cpp" "$B/src/Bli.cpp" "$H/espstub.cpp" "$H/driver.cpp"; do
    clang++ "${CXXF[@]}" -c "$f" -o "$B/$(basename "$f" .cpp).o"
done
clang++ -fsanitize=address,undefined "$B"/*.o "$B"/core/*.o -o "$D"
# 另编一个测试程序：真的 EspSlot.cpp（找 ESP 的规则），块设备与挂载点换成测试目录，mount / umount 换成 espshim.h 的桩
mkdir -p "$B/esrc"
sed -e "s#\"/dev/block#\"$T/dev/block#g" -e "s#\"/mnt/gaokun3_esp_probe\"#\"$T/mnt/probe\"#" "$BC/EspSlot.cpp" > "$B/esrc/EspSlot.cpp"
[ "$(grep -c "$T/" "$B/esrc/EspSlot.cpp")" -ge 5 ] || { echo "EspSlot.cpp 的路径替换没生效"; exit 1; }
sed -e "s#\"/mnt/gaokun3_esp\"#\"$T/mnt/esp\"#" "$BC/EspSlot.h" > "$B/esrc/EspSlot.h"
EXXF=(-std=gnu++20 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined
      -include "$H/espshim.h" -I"$H/stub" -I"$B/esrc")
clang++ "${EXXF[@]}" -c "$B/esrc/EspSlot.cpp" -o "$B/esrc/EspSlot.o"
clang++ "${EXXF[@]}" -c "$H/espdrv.cpp" -o "$B/esrc/espdrv.o"
clang++ -fsanitize=address,undefined "$B/esrc/EspSlot.o" "$B/esrc/espdrv.o" -o "$B/espdrv"
export ASAN_OPTIONS="log_path=$B/san" UBSAN_OPTIONS="log_path=$B/san:print_stacktrace=1"
set +e
PASS=0; FAIL=0
md5q() { md5sum "$1" | cut -d' ' -f1; }
ok()  { echo "  ✓ $*"; PASS=$((PASS+1)); }
bad() { echo "  ✗ $*"; FAIL=$((FAIL+1)); }
chk() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

MID=8a29534fa802480d9fbb71aa18c01d7b
S1=0.4.0                                   # 第一级的版本串（ro.boot.gk3boot.s1，非空即经第一级）
GD=$T/esp/EFI/gk3boot; TE=$T/esp/loader/entries
fresh() {   # 新布局：第一级、gk3-android.conf、版本目录 $@（各带 gk3boot.efi 与 fastboot.img），misc 全零（无记录）
    local v
    rm -rf "$T"; mkdir -p "$TE" "$GD" "$T/efivars"
    printf 'MZ gk3boot-stage1 %s' "$S1" > "$GD/gk3boot.efi"
    printf 'title      Android\nsort-key   0gk3\nefi        /EFI/gk3boot/gk3boot.efi\n' > "$TE/gk3-android.conf"
    for v in "$@"; do vdir "$v"; done
    "$D" nomisc "$T/misc.img"
}
vdir() { mkdir -p "$GD/$1"; printf 'MZ gk3boot %s gk3.s1abi=' "$1" > "$GD/$1/gk3boot.efi"; printf '\037\213 fastboot %s' "$1" > "$GD/$1/fastboot.img"; }
cur() { printf '%s\n' "$1" > "$GD/current"; }
trialf() { printf 'GK3TRIAL 1\nversion=%s\nslot=%s\ntries=3\nid=%s\n' "$1" "$2" "$3" > "$GD/trial"; }   # 登记文件（格式见 libgk3core 的 gk3_s2req_parse）
rec() { "$D" mkmisc "$T/misc.img" 0; "$D" s2set "$T/misc.img" "$@"; }
boot() {   # boot <s1> <dir> <trial 0|1> <a|b> [属性=值 …]：本次开机的 ro.boot.*，跑开机完成线程
    { [ -n "$1" ] && echo "ro.boot.gk3boot.s1=$1"; [ -n "$2" ] && echo "ro.boot.gk3boot.dir=$2"
      [ "$3" = 1 ] && echo "ro.boot.gk3boot.trial=1"; echo "ro.boot.slot_suffix=_$4"; shift 4; printf '%s\n' "$@"; } > "$T/props"
    OUT=$(GK3T_PROPS="$T/props" "$D" run 2>"$T/log"); RC=$?; echo "$OUT" | sed 's/^/    /'
}
p() { echo "$OUT" | sed -n "s/^bootentry\.$1=//p"; }
mounts() { echo "$OUT" | sed -n 's/^mounts: //p'; }
s2() { "$D" dump "$T/misc.img" | sed -n 's/^s2: //p'; }
s2f() { s2 | tr ' ' '\n' | sed -n "s/^$1=//p"; }
evs() { "$D" dump "$T/misc.img" | sed -n 's/^  ev //p'; }
gls() { (cd "$GD" && LC_ALL=C ls | tr '\n' ' '); }
snap() { (cd "$T/esp" && find . \( -type f -o -type l \) | LC_ALL=C sort | while read -r f; do md5q "$f"; echo " $f"; done; find . -type d | LC_ALL=C sort); }
efhex() { "$D" efv-hex "$1"; }

echo "═ 试启动 V1（登记 _b）经第一级走到开机完成 ⇒ 提交：cur_ver=V1、清空试启动；指针改成 V1、删登记文件、回收 V0"
fresh V0 V1; cur V0; trialf V1 b 1111111111111111
rec cur=V0 trial=V1 state=1 left=2 slot=b req=1111111111111111
boot $S1 V1 1 b
chk "版本块：cur=V1、state=none、trial 空、left 0、slot any、req_id 不变" '[ "$(s2)" = "cur=V1 state=none trial= left=0 slot=any req=1111111111111111 last=0" ]'
chk "指针文件 = \"V1\\n\"" '[ "$(od -An -c "$GD/current" | tr -d " ")" = "V1\\n" ]'
chk "登记文件删除、V0 回收、V1 与第一级在" '[ ! -e "$GD/trial" ] && [ "$(gls)" = "V1 current gk3boot.efi " ]'
chk "读写挂一次、notify 空、error 空、没有新事件" '[ "$(mounts)" = "ro=1 rw=1" ] && [ -z "$(p notify)" ] && [ -z "$(p error)" ] && [ -z "$(evs)" ]'

echo "═ 下一次开机（第一级加载当前版本 V1）⇒ 只读挂一次、ESP 与 misc 都没变"
S0=$(snap); M0=$(md5q "$T/misc.img"); boot $S1 V1 0 b
chk "只读挂一次、ESP 与 misc 都没变" '[ "$(mounts)" = "ro=1 rw=0" ] && [ "$(snap)" = "$S0" ] && [ "$(md5q "$T/misc.img")" = "$M0" ]'

echo "═ 登记的槽为“不限”（0xFF）⇒ 任一槽上都提交"
fresh V0 V1; cur V0; rec cur=V0 trial=V1 state=1 left=0 slot=any req=2222222222222222
boot $S1 V1 1 a
chk "cur=V1、state=none" '[ "$(s2f cur)" = V1 ] && [ "$(s2f state)" = none ]'

echo "═ 试启动开机，但加载的目录 V2 不是登记的 V1 ⇒ 作废：state=2、left=0、trial_ver 保留，事件 15（aux 6），通知 gk3boot_rollback"
fresh V0 V1 V2; cur V0; trialf V1 b 3333333333333333
rec cur=V0 trial=V1 state=1 left=2 slot=b req=3333333333333333
boot $S1 V2 1 b
chk "版本块：cur=V0 state=failed trial=V1 left=0 slot=b" '[ "$(s2)" = "cur=V0 state=failed trial=V1 left=0 slot=b req=3333333333333333 last=0" ]'
chk "事件 s2_trial_failed slot=1 aux=6、已通知；notify=gk3boot_rollback" '[ "$(evs)" = "seq=1 s2_trial_failed slot=1 aux=6 notified=1" ] && [ "$(p notify)" = gk3boot_rollback ]'
chk "登记文件删除（已采纳、没有进行中的试启动）；作废的 V1 目录删除，其余不回收（这次加载的不是当前版本）" '[ ! -e "$GD/trial" ] && [ "$(gls)" = "V0 V2 current gk3boot.efi " ]'

echo "═ 版本相符、槽不符（登记 _a、这次 _b）⇒ 同样作废"
fresh V0 V1; cur V0; rec cur=V0 trial=V1 state=1 left=1 slot=a req=3434343434343434
boot $S1 V1 1 b
chk "state=failed trial=V1、事件 slot=0 aux=6" '[ "$(s2f state)" = failed ] && [ "$(s2f trial)" = V1 ] && [ "$(evs)" = "seq=1 s2_trial_failed slot=0 aux=6 notified=1" ]'
chk "作废的 V1 目录删除（这次正是从它启动的）、V0 与指针不动" '[ "$(gls)" = "V0 current gk3boot.efi " ] && [ "$(cat "$GD/current")" = V0 ]'

echo "═ 试启动进行中、这次不经第一级（例如经旧条目进来的 0.3.0）⇒ 记录不动，登记文件与试启动目录都留着，零写入"
fresh V0 V1; cur V0; trialf V1 b 4444444444444444
rec cur=V0 trial=V1 state=1 left=1 slot=b req=4444444444444444
S0=$(snap); M0=$(md5q "$T/misc.img"); boot "" "" 0 b ro.boot.bootloader=gk3boot-0.3.0
chk "misc 与 ESP 都没变、只读挂一次" '[ "$(md5q "$T/misc.img")" = "$M0" ] && [ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'

echo "═ 试启动进行中、这次经第一级加载的是当前版本 V0（没有试启动）⇒ 不动试启动、不接管；回收时保留进行中的 V1"
boot $S1 V0 0 b
chk "misc 与 ESP 都没变、只读挂一次" '[ "$(md5q "$T/misc.img")" = "$M0" ] && [ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'
boot $S1 V2 0 b
chk "经第一级加载了别的目录 V2（不是试启动）⇒ 试启动进行中，不接管" '[ "$(md5q "$T/misc.img")" = "$M0" ]'

echo "═ 记录里是已失败的 V1（trial_state=2），经第一级加载当前版本 V0 ⇒ 记录不改；删登记文件、回收 V1 目录"
fresh V0 V1; cur V0; trialf V1 b 5555555555555555
rec cur=V0 trial=V1 state=2 left=0 slot=b req=5555555555555555
M0=$(md5q "$T/misc.img"); boot $S1 V0 0 b
chk "misc 逐字节不变（FAILED 与 trial_ver 保留）" '[ "$(md5q "$T/misc.img")" = "$M0" ] && [ "$(s2f state)" = failed ] && [ "$(s2f trial)" = V1 ]'
chk "登记文件删除、V1 目录回收" '[ ! -e "$GD/trial" ] && [ "$(gls)" = "V0 current gk3boot.efi " ]'

echo "═ 从 0.3.0 迁移时 V1 失败、第一级按指针回到 0.3.0（不传 s1）⇒ 记录不改；删登记文件与失败的 V1 目录，不回收别的、不动指针"
fresh 0.3.0 V1; cur 0.3.0; trialf V1 b 5656565656565656
rec trial=V1 state=2 left=0 slot=b req=5656565656565656
M0=$(md5q "$T/misc.img"); boot "" "" 0 b ro.boot.bootloader=gk3boot-0.3.0
chk "misc 不变、FAILED 保留" '[ "$(md5q "$T/misc.img")" = "$M0" ] && [ "$(s2f state)" = failed ] && [ "$(s2f trial)" = V1 ]'
chk "登记文件与 V1 目录删除；0.3.0 在、指针仍是 0.3.0；读写挂一次" '[ ! -e "$GD/trial" ] && [ "$(gls)" = "0.3.0 current gk3boot.efi " ] && [ "$(cat "$GD/current")" = 0.3.0 ] && [ "$(mounts)" = "ro=1 rw=1" ]'
S0=$(snap); boot "" "" 0 b ro.boot.bootloader=gk3boot-0.3.0
chk "下一次开机（仍经 0.3.0）⇒ 只读挂一次、ESP 与 misc 都没变" '[ "$(mounts)" = "ro=1 rw=0" ] && [ "$(snap)" = "$S0" ] && [ "$(md5q "$T/misc.img")" = "$M0" ]'

echo "═ 记录里是失败的 V1、这次经直连条目启动（不经 gk3boot）⇒ 同样删除 V1 目录；目录名只差大小写（v1）也算"
fresh V0 v1; cur V0; rec cur=V0 trial=V1 state=2 left=0 slot=b req=5757575757575757
boot "" "" 0 b
chk "v1 目录删除、V0 与指针不动、FAILED 保留" '[ "$(gls)" = "V0 current gk3boot.efi " ] && [ "$(s2f state)" = failed ] && [ "$(s2f trial)" = V1 ] && [ -z "$(p error)" ]'

echo "═ 失败的 V1 仍有用处时不删：是当前版本、是指针文件所指、是未采纳登记里的版本、被条目的 efi 行引用"
fresh V1; cur V1; rec cur=V1 trial=V1 state=2 left=0 slot=b req=5858585858585858
S0=$(snap); boot "" "" 0 b
chk "cur_ver = V1 ⇒ 保留、零写入" '[ -d "$GD/V1" ] && [ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'
fresh V0 V1; printf 'V1\n' > "$GD/current"; rec trial=V1 state=2 left=0 slot=b req=5858585858585858
S0=$(snap); boot "" "" 0 b
chk "记录没有当前版本、指针文件是 V1 ⇒ 保留、零写入" '[ -d "$GD/V1" ] && [ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'
fresh V0 V1; cur V0; trialf V1 a 5959595959595959; rec cur=V0 trial=V1 state=2 left=0 slot=b req=5858585858585858
S0=$(snap); boot "" "" 0 b
chk "postinstall 又登记了 V1（id 不等于 req_id，还没被采纳）⇒ 目录与登记文件都保留、零写入" '[ -d "$GD/V1" ] && [ -f "$GD/trial" ] && [ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'
fresh V0 V1; cur V0; rec cur=V0 trial=V1 state=2 left=0 slot=b req=5858585858585858
printf 'title test\nefi /EFI/gk3boot/V1/gk3boot.efi\n' > "$TE/my-v1.conf"
S0=$(snap); boot "" "" 0 b
chk "用户条目的 efi 行指向 V1 ⇒ 保留、零写入" '[ -d "$GD/V1" ] && [ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'
printf 'title test\nefi /EFI/gk3boot/V0/gk3boot.efi\nefi /EFI/gk3boot/V1/gk3boot.efi\n' > "$TE/my-v1.conf"
S0=$(snap); boot "" "" 0 b
chk "V1 在第二个 efi 行（systemd-boot 用最后一个）⇒ 同样保留、零写入" '[ -d "$GD/V1" ] && [ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'

echo "═ 记录没有当前版本、V1 已失败，第一级按指针或扫描加载 V0（经第一级、不是试启动）⇒ 接管 cur_ver=V0，FAILED 照旧"
fresh V0 V1; trialf V1 b 6666666666666666
rec trial=V1 state=2 left=0 slot=b req=6666666666666666
boot $S1 V0 0 a
chk "cur=V0、state=failed、trial=V1 保留" '[ "$(s2)" = "cur=V0 state=failed trial=V1 left=0 slot=b req=6666666666666666 last=0" ]'
chk "指针写成 V0（原来没有）、登记文件删除、V1 回收" '[ "$(cat "$GD/current")" = V0 ] && [ ! -e "$GD/trial" ] && [ "$(gls)" = "V0 current gk3boot.efi " ]'

echo "═ 记录有效但没有版本块（旧第二级重建过），经第一级加载 V0 ⇒ 接管：新建版本块（magic GK3V、layout 1、trial_slot 0xFF）"
fresh V0; cur V0; "$D" mkmisc "$T/misc.img" 0
boot $S1 V0 0 a
chk "s2: cur=V0 state=none slot=any" '[ "$(s2)" = "cur=V0 state=none trial= left=0 slot=any req=0000000000000000 last=0" ]'
chk "misc+8192+384 起：47 4b 33 56 01" '[ "$(od -An -tx1 -j $((8192 + 384)) -N 5 "$T/misc.img" | tr -d " ")" = 474b335601 ]'

echo "═ 指针文件与 cur_ver 不同 ⇒ 改写；只差结尾 LF 时不算不同"
fresh V0 V1; cur V0; rec cur=V1
boot $S1 V1 0 b
chk "current = V1、V0 回收" '[ "$(cat "$GD/current")" = V1 ] && [ "$(gls)" = "V1 current gk3boot.efi " ]'
printf V1 > "$GD/current"; S0=$(snap); boot $S1 V1 0 b
chk "内容是不带 LF 的 V1 ⇒ 不写" '[ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'

echo "═ 登记文件还没被第一级采纳（id 不等于 req_id）⇒ 不删；回收时保留它的版本目录"
fresh V0 V2 V3; cur V0; trialf V2 b 9999999999999999; rec cur=V0 req=1234123412341234
boot $S1 V0 0 b
chk "登记文件在、V2 保留、V3 回收" '[ -f "$GD/trial" ] && [ "$(gls)" = "V0 V2 current gk3boot.efi trial " ]'

echo "═ 用户条目引用的版本目录（反斜杠、大写、行首空白、相对路径、/./）不回收；log/ probe/ 等保留名、不合规的名字与文件都不碰"
fresh V0 V7 V8 V9 V11 V12; cur V0; rec cur=V0
printf 'title test\nefi /EFI/gk3boot/V7/gk3boot.efi\n' > "$TE/my-v7.conf"
printf 'title test\n  efi   \\EFI\\GK3BOOT\\v8\\gk3boot.efi\n' > "$TE/my-v8.conf"
printf 'title test\nefi EFI/gk3boot/V11/gk3boot.efi\n' > "$TE/my-v11.conf"
printf 'title test\nefi /EFI/gk3boot/./V12/gk3boot.efi\n' > "$TE/my-v12.conf"
mkdir -p "$GD/log" "$GD/probe" "$GD/bad name" "$GD/x.new"; echo l > "$GD/log/boot-0.txt"; echo x > "$GD/V10"; echo n > "$GD/current.new"
boot $S1 V0 0 a
chk "V7、V8、V11、V12 保留，V9 回收" '[ -d "$GD/V7" ] && [ -d "$GD/V8" ] && [ -d "$GD/V11" ] && [ -d "$GD/V12" ] && [ ! -e "$GD/V9" ]'
chk "log/、probe/、bad name/、x.new/、文件 V10 与 current.new 都在" '[ -f "$GD/log/boot-0.txt" ] && [ -d "$GD/probe" ] && [ -d "$GD/bad name" ] && [ -d "$GD/x.new" ] && [ -f "$GD/V10" ] && [ -f "$GD/current.new" ]'

echo "═ 不只第一个 efi 行：条目里任何地方出现 /EFI/gk3boot/<ver>/ 都保留（外层取的行不同）；没有条目提到的照常回收"
fresh V0 V1 V2 V3 V4 V5 V6; cur V0; rec cur=V0
printf 'title t\nefi /EFI/gk3boot/V1/gk3boot.efi\nefi /EFI/gk3boot/V2/gk3boot.efi\n' > "$TE/my-two.conf"        # systemd-boot 用最后一个 efi 行
printf 'title t\nlinux /EFI/gk3boot/V3/gk3boot.efi\n' > "$TE/my-linux.conf"                                    # linux 行照样加载
printf 'title t\nuki \\EFI\\gk3boot\\V4\\gk3boot.efi\n' > "$TE/my-uki.conf"                                     # Visor 把 uki 行当作 efi 行
printf 'title t\nefi "//EFI//gk3boot//v5//gk3boot.efi"\n' > "$TE/my-quoted.conf"                               # systemd-boot 去掉引号、合并斜杠
boot $S1 V0 0 a
chk "V1–V5 保留、V6 回收" '[ "$(gls)" = "V0 V1 V2 V3 V4 V5 current gk3boot.efi " ] && [ -z "$(p error)" ]'

echo "═ 正常开机（经第一级加载当前版本、指针一致、没有登记文件、没有旧布局）⇒ 只读挂一次、ESP 与 misc 都没变"
fresh V0; cur V0; rec cur=V0
S0=$(snap); M0=$(md5q "$T/misc.img"); boot $S1 V0 0 a
chk "只读挂一次、ESP 与 misc 都没变" '[ "$(mounts)" = "ro=1 rw=0" ] && [ "$(snap)" = "$S0" ] && [ "$(md5q "$T/misc.img")" = "$M0" ]'
chk "error 空、notify 空、streak=0" '[ -z "$(p error)" ] && [ -z "$(p notify)" ] && [ "$(p streak)" = 0 ]'

echo "═ 清 streak、取事件：通知名单只有 fallback、boot_corrupt、gk3boot_rollback、gk3boot_fallback（去重、按旧到新）"
fresh V0; cur V0
"$D" mkmisc "$T/misc.img" 3 bcb_ignored fallback:notified s2_fallback fallback boot_corrupt recovery_loop s2_trial_failed s2_fallback migrated
"$D" s2set "$T/misc.img" cur=V0
boot $S1 V0 0 a
chk "streak=3、notify=gk3boot_fallback,fallback,boot_corrupt,gk3boot_rollback" '[ "$(p streak)" = 3 ] && [ "$(p notify)" = "gk3boot_fallback,fallback,boot_corrupt,gk3boot_rollback" ]'
"$D" dump "$T/misc.img" > "$T/dump"
chk "misc：streak=0、事件全部已通知、同块里记录之后的字节原样" 'grep -q "streak=0" "$T/dump" && ! grep -q "notified=0" "$T/dump" && grep -q "preserved: yes" "$T/dump"'

echo "═ misc 无记录（观察模式）+ cmdline event=fallback ⇒ notify=fallback；没有记录就不动 ESP（不挂载）"
fresh V0; cur V0
boot $S1 V0 0 a ro.boot.gk3boot.event=fallback
chk "notify=fallback event=fallback、没有挂 ESP、misc 仍全零" '[ "$(p notify)" = fallback ] && [ "$(p event)" = fallback ] && [ "$(mounts)" = "ro=0 rw=0" ] && cmp -s "$T/misc.img" <(head -c 65536 /dev/zero)'

echo "═ ESP 挂不上 ⇒ error；记录照样提交、清 streak，登记文件留到下次"
fresh V0 V1; cur V0; trialf V1 a 1414141414141414
"$D" mkmisc "$T/misc.img" 2; "$D" s2set "$T/misc.img" cur=V0 trial=V1 state=1 left=2 slot=a req=1414141414141414
export GK3T_NOMOUNT=1; boot $S1 V1 1 a; unset GK3T_NOMOUNT
chk "error 提到 ESP、cur=V1、streak=0、登记文件在" 'echo "$(p error)" | grep -q "cannot mount ESP" && [ "$(s2f cur)" = V1 ] && "$D" dump "$T/misc.img" | grep -q "streak=0" && [ -f "$GD/trial" ]'
boot $S1 V1 0 a
chk "下一次开机 ESP 挂上了 ⇒ 补上指针、删登记文件、回收 V0" '[ "$(cat "$GD/current")" = V1 ] && [ ! -e "$GD/trial" ] && [ "$(gls)" = "V1 current gk3boot.efi " ]'

echo "═ misc 读不了 ⇒ error、不动 ESP"
fresh V0; cur V0; rm -f "$T/misc.img"
boot $S1 V0 0 a
chk "error 提到 misc、没有挂 ESP" 'echo "$(p error)" | grep -q "open misc" && [ "$(mounts)" = "ro=0 rw=0" ]'

echo "═ 记录的版本号是 2（以后的格式）⇒ 当作无效：不写、不动 ESP"
fresh V0 V1; cur V0; trialf V1 a 1616161616161616
rec cur=V0 trial=V1 state=1 left=1 slot=a req=1616161616161616; "$D" recver "$T/misc.img" 2
M0=$(md5q "$T/misc.img"); boot $S1 V1 1 a
chk "misc 不变、没有挂 ESP、登记文件在" '[ "$(md5q "$T/misc.img")" = "$M0" ] && [ "$(mounts)" = "ro=0 rw=0" ] && [ -f "$GD/trial" ]'

echo "═ executor：ro.boot.gk3boot.dispatch=1 且当前版本目录里有 fastboot.img ⇒ 1；否则 0"
fresh V0; cur V0; rec cur=V0
boot $S1 V0 0 a ro.boot.gk3boot.dispatch=1
chk "executor=1" '[ "$(p executor)" = 1 ]'
boot $S1 V0 0 a
chk "dispatch 不是 1 ⇒ 0" '[ "$(p executor)" = 0 ]'
rm "$GD/V0/fastboot.img"; boot $S1 V0 0 a ro.boot.gk3boot.dispatch=1
chk "当前版本目录里没有 fastboot.img ⇒ 0" '[ "$(p executor)" = 0 ]'

echo "═ 导出 version（ro.boot.bootloader 去掉 gk3boot-）与 stage1；via/mode/bypassed/windows/default_pending/menu 不再导出"
boot $S1 V0 0 a ro.boot.bootloader=gk3boot-0.4.0-rc1
chk "version=0.4.0-rc1、stage1=$S1、done 有值" '[ "$(p version)" = 0.4.0-rc1 ] && [ "$(p stage1)" = "$S1" ] && [ -n "$(p done)" ]'
chk "旧属性都没有" '( for k in via mode bypassed windows default_pending menu; do [ "$(p $k)" = "<unset>" ] || exit 1; done )'

echo "═ ro.boot.gk3boot.dir 不是合规的版本串 ⇒ 不接管"
fresh V0; cur V0; rec cur=V0; M0=$(md5q "$T/misc.img")
boot $S1 '../x' 0 a
chk "misc 不变、只读挂" '[ "$(md5q "$T/misc.img")" = "$M0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'

echo "═ 目录名只差大小写（cur_ver=V1、这次 dir=v1）⇒ 视为同一个：不接管、零写入"
fresh V1; cur V1; rec cur=V1; S0=$(snap); M0=$(md5q "$T/misc.img")
boot $S1 v1 0 a
chk "misc 与 ESP 都没变" '[ "$(md5q "$T/misc.img")" = "$M0" ] && [ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'

# ── 从旧布局迁移之后的清理 ──
MID2=0123456789abcdef0123456789abcdef; MID3=fedcba9876543210fedcba9876543210
MID4=00112233445566778899aabbccddeeff; MID6=ffeeddccbbaa99887766554433221100
old_entry() { printf 'title      Android\nsort-key   0gk3\nefi        /EFI/gk3boot/gk3boot.efi\noptions    gk3.observe=0 gk3.hint=%s gk3.dispatch=1\n' "$1"; }
direct() { printf 'title      crDroid\nversion    gaokun3-slot-%s\nsort-key   zandroid%s\noptions    console=tty0 androidboot.slot_suffix=_%s\nlinux      /%s/android/slot_%s/Image\ninitrd     /%s/android/slot_%s/ramdisk.img\n' "$2" "$2" "$2" "$1" "$2" "$1" "$2"; }
LC0='timeout 5\nconsole-mode keep\neditor no\n'
mfresh() {   # 从 0.3.0 迁移：postinstall 已运行（旧入口条目改指第一级、V1 与登记文件、current=0.3.0），第一次经第一级试启动 V1
    fresh 0.3.0 V1; cur 0.3.0; trialf V1 b aaaaaaaaaaaaaaaa
    rec trial=V1 state=1 left=2 slot=b req=aaaaaaaaaaaaaaaa
    printf "${LC0}default *-android-b.conf\n" > "$T/esp/loader/loader.conf"
    old_entry a > "$TE/gk3boot-android-a.conf"; old_entry b > "$TE/gk3boot-android-b.conf"
    printf 'efi /EFI/gk3boot/0.3.0/gk3boot.efi\n' > "$TE/gk3boot-android-a.conf.staged"
    printf 'title      Android (previous loader)\nsort-key   0gk3prev\nefi        /EFI/gk3boot/0.3.0/gk3boot.efi\n' > "$TE/gk3prev-android-b.conf"
    printf 'title      Android fastboot / boot menu\nsort-key   0gk3tools\nefi        /EFI/gk3boot/0.3.0/gk3boot.efi\noptions    gk3.action=fastboot\n' > "$TE/gk3boot-tools.conf"
    for s in a b; do direct $MID $s > "$TE/$MID-android-$s.conf"; mkdir -p "$T/esp/$MID/android/slot_$s"; printf IMG > "$T/esp/$MID/android/slot_$s/Image"; done
    direct $MID2 a | sed 's#slot_a/Image$#slot_a/Image-custom#' > "$TE/$MID2-android-a.conf"     # 名字像直连条目、linux 行被用户改过
    mkdir -p "$T/esp/$MID2/android/slot_a"; printf IMG > "$T/esp/$MID2/android/slot_a/Image-custom"
    direct $MID3 b > "$TE/$MID3-android-b.conf.disabled"; mkdir -p "$T/esp/$MID3/android/slot_b"; printf IMG > "$T/esp/$MID3/android/slot_b/Image"
    printf 'title      gaokun3 rescue (slot a kernel)\nlinux      /%s/android/slot_a/Image\ninitrd     /%s/rescue/initramfs.img\noptions    loglevel=3 panic=10 gk3.squash=/gaokun3/rescue.squashfs\n' $MID $MID > "$TE/$MID-rescue.conf"
    sed 's/slot_a/slot_b/' "$TE/$MID-rescue.conf" > "$TE/$MID-rescue-b.conf"
    printf 'title recovery\nlinux /%s/android/slot_a/Image\ninitrd /%s/android/slot_a/recovery-ramdisk.img\n' $MID $MID > "$TE/$MID-recovery-a.conf"
    mkdir -p "$T/esp/$MID/rescue"; printf SQ > "$T/esp/$MID/rescue/rescue.squashfs"
    printf 'title my rescue\nlinux /%s/android/slot_a/Image\noptions console=tty0\n' $MID4 > "$TE/$MID4-rescue.conf"   # 不是安装器写的
    mkdir -p "$T/esp/$MID6/6.12.0-1-arm64"; printf K > "$T/esp/$MID6/6.12.0-1-arm64/linux"
    printf 'title Debian\nlinux /%s/6.12.0-1-arm64/linux\n' $MID6 > "$TE/$MID6-6.12.0-1-arm64.conf"
    "$D" efv-set LoaderEntryDefault 7 gk3boot-android-a.conf; "$D" efv-set LoaderEntryOneShot 7 gk3boot-android-b.conf
}
els() { (cd "$TE" && LC_ALL=C ls | tr '\n' ' '); }
ENTRIES_AFTER="$MID4-rescue.conf $MID2-android-a.conf $MID6-6.12.0-1-arm64.conf gk3-android.conf "
ENTRIES_OLD="$MID4-rescue.conf $MID2-android-a.conf $MID-android-a.conf $MID-android-b.conf $MID-recovery-a.conf $MID-rescue-b.conf $MID-rescue.conf $MID3-android-b.conf.disabled $MID6-6.12.0-1-arm64.conf gk3-android.conf gk3boot-android-a.conf gk3boot-android-a.conf.staged gk3boot-android-b.conf gk3boot-tools.conf gk3prev-android-b.conf "

echo "═ 迁移后第一次经第一级试启动 V1 成功 ⇒ 提交，并在同一次开机清理旧布局、回收 0.3.0"
mfresh; OS0=$(efhex LoaderEntryOneShot)
boot $S1 V1 1 b
chk "提交：cur=V1、state=none" '[ "$(s2f cur)" = V1 ] && [ "$(s2f state)" = none ]'
printf "$LC0" > "$T/lc.want"
chk "loader.conf 只少了 default 行，其余字节不变" 'cmp -s "$T/lc.want" "$T/esp/loader/loader.conf"'
chk "条目只剩 gk3-android.conf 与用户的（linux 行改过的、不是安装器写的救援、别的发行版）" '[ "$(els)" = "$ENTRIES_AFTER" ]'
chk "/$MID/（内核副本与救援系统）与 /$MID3/ 删除；/$MID2/ 仍被条目引用，保留；/$MID6/ 不碰" '[ ! -e "$T/esp/$MID" ] && [ ! -e "$T/esp/$MID3" ] && [ -f "$T/esp/$MID2/android/slot_a/Image-custom" ] && [ -f "$T/esp/$MID6/6.12.0-1-arm64/linux" ]'
chk "EFI/gk3boot：0.3.0 回收（引用它的旧条目已删）、登记文件删除、current=V1" '[ "$(gls)" = "V1 current gk3boot.efi " ] && [ "$(cat "$GD/current")" = V1 ]'
chk "LoaderEntryDefault（gk3boot-android-a.conf）删除、LoaderEntryOneShot 不动" '[ "$(efhex LoaderEntryDefault)" = absent ] && [ "$(efhex LoaderEntryOneShot)" = "$OS0" ]'
chk "error 空、日志记下保留了 linux 行改过的条目" '[ -z "$(p error)" ] && grep -q "keeping $MID2-android-a.conf" "$T/log"'

echo "═ 清理之后再开一次 ⇒ 只读挂一次、零写入"
S0=$(snap); boot $S1 V1 0 b
chk "只读挂一次、ESP 没变" '[ "$(mounts)" = "ro=1 rw=0" ] && [ "$(snap)" = "$S0" ]'

echo "═ 删掉 loader.conf 的 default 行之后、删除条目之前断电（loader.conf 改写完即退出）⇒ default 行已没有、条目都还在；下次开机接着清理"
mfresh; printf "$LC0" > "$T/lc.want"
export GK3T_STOP_AFTER_RENAME=/loader/loader.conf; boot $S1 V1 1 b; unset GK3T_STOP_AFTER_RENAME
chk "进程在 rename 之后退出（99）" '[ "$RC" = 99 ]'
chk "loader.conf 已没有 default 行" 'cmp -s "$T/lc.want" "$T/esp/loader/loader.conf"'
chk "旧条目、直连条目、ESP 副本都还在" '[ "$(els)" = "$ENTRIES_OLD" ] && [ -f "$T/esp/$MID/android/slot_a/Image" ]'
boot $S1 V1 0 b
chk "下一次开机：清理做完、0.3.0 回收" '[ "$(els)" = "$ENTRIES_AFTER" ] && [ ! -e "$T/esp/$MID" ] && [ "$(gls)" = "V1 current gk3boot.efi " ] && [ "$(efhex LoaderEntryDefault)" = absent ]'

echo "═ gk3-android.conf 不在 ⇒ 不清理、error 记 entry-missing；提交照做，0.3.0 仍被旧条目引用、不回收"
mfresh; rm "$TE/gk3-android.conf"; printf "${LC0}default *-android-b.conf\n" > "$T/lc.old"
boot $S1 V1 1 b
chk "error 含 entry-missing、cur=V1" 'echo "$(p error)" | grep -q entry-missing && [ "$(s2f cur)" = V1 ]'
chk "loader.conf、条目、ESP 副本都没动；LoaderEntryDefault 还在" 'cmp -s "$T/lc.old" "$T/esp/loader/loader.conf" && [ -f "$TE/gk3boot-android-a.conf" ] && [ -f "$TE/$MID-android-b.conf" ] && [ -d "$T/esp/$MID/android" ] && [ "$(efhex LoaderEntryDefault)" != absent ]'
chk "0.3.0 保留、V1 在" '[ "$(gls)" = "0.3.0 V1 current gk3boot.efi " ]'

# gk3-android.conf 的各种写法（用例表在 android-entry-cases.sh，与 tests/postinstall/run.sh 共用）。能经第一级启动的照常清理；
# 不能的（空的、写到一半断电留下的、被改过的）不清理、error 记 entry-unusable，旧条目照旧能启动 Android
. "$H/android-entry-cases.sh"
mkdir -p "$B/entry-cases"; CASES=()   # 与 postinstall 的测试相同，不用 mapfile
while IFS= read -r c; do CASES+=("$c"); done < <(entry_cases "$B/entry-cases")
[ "${#CASES[@]}" -ge 30 ] || bad "gk3-android.conf 的判定用例表没有生成（${#CASES[@]} 项）"
for c in "${CASES[@]}"; do
    read -r name want what <<< "$c"
    mfresh; cp "$B/entry-cases/$name.conf" "$TE/gk3-android.conf"; printf "${LC0}default *-android-b.conf\n" > "$T/lc.old"
    if [ "$want" = 1 ]; then
        echo "═ gk3-android.conf：${what}（$name）⇒ 能经第一级启动，照常清理"
        boot $S1 V1 1 b
        chk "清理做完、error 空、gk3-android.conf 原样" '[ ! -e "$TE/gk3boot-android-a.conf" ] && [ ! -e "$T/esp/$MID" ] && [ -z "$(p error)" ] && cmp -s "$B/entry-cases/$name.conf" "$TE/gk3-android.conf"'
    else
        echo "═ gk3-android.conf：${what}（$name）⇒ 不能经第一级启动，不清理、error 记 entry-unusable"
        boot $S1 V1 1 b
        chk "error 含 entry-unusable、日志说明原因、提交照做（cur=V1）" 'echo "$(p error)" | grep -q entry-unusable && grep -q "gk3-android.conf would not boot Android through the first stage" "$T/log" && [ "$(s2f cur)" = V1 ]'
        chk "loader.conf、旧条目、直连条目、ESP 副本都没动" 'cmp -s "$T/lc.old" "$T/esp/loader/loader.conf" && [ -f "$TE/gk3boot-android-a.conf" ] && [ -f "$TE/$MID-android-b.conf" ] && [ -d "$T/esp/$MID/android" ]'
    fi
done

echo "═ gk3-android.conf 的后一个 efi 行指向 0.3.0（systemd-boot 用最后一个）、别的条目都不引用 0.3.0 ⇒ 不清理，0.3.0 也不回收"
mfresh; rm "$TE/gk3prev-android-b.conf" "$TE/gk3boot-tools.conf"
printf 'title      Android\nsort-key   0gk3\nefi        /EFI/gk3boot/gk3boot.efi\nefi        /EFI/gk3boot/0.3.0/gk3boot.efi\n' > "$TE/gk3-android.conf"
boot $S1 V1 1 b
chk "error 含 entry-unusable、旧条目在、0.3.0 与 V1 都在" 'echo "$(p error)" | grep -q entry-unusable && [ -f "$TE/gk3boot-android-a.conf" ] && [ "$(gls)" = "0.3.0 V1 current gk3boot.efi " ]'

echo "═ loader.conf 是 CRLF、default 行前后有空白、最后一行没有换行 ⇒ 只删两行我们的 default，其余字节不变"
fresh V0; cur V0; rec cur=V0
printf 'timeout 5\r\n  default *-android-a.conf  \r\n#default *-android-b.conf\r\ndefault *-android-c.conf\r\ndefault *-android-b.conf' > "$T/esp/loader/loader.conf"
printf 'timeout 5\r\n#default *-android-b.conf\r\ndefault *-android-c.conf\r\n' > "$T/lc.want4"
boot $S1 V0 0 a
chk "逐字节符合" 'cmp -s "$T/lc.want4" "$T/esp/loader/loader.conf"'
boot $S1 V0 0 a
chk "再开一次：没有我们的 default 行 ⇒ 不写" '[ "$(mounts)" = "ro=1 rw=0" ]'

echo "═ 不经第一级（0.3.0）⇒ 不清理"
mfresh; S0=$(snap); boot "" "" 0 b ro.boot.bootloader=gk3boot-0.3.0
chk "ESP 没变、只读挂" '[ "$(snap)" = "$S0" ] && [ "$(mounts)" = "ro=1 rw=0" ]'

echo "═ LoaderEntryDefault：旧布局特有的值（旧入口、上一版、直连、*-android-[ab].conf，不分大小写）删除，其余不动"
for v in auto-windows windows-boot-manager gk3-android gk3-android.conf "$MID-android-b.conf" GK3PREV-ANDROID-A.CONF gk3boot-android-b+2-1.conf my-android-a.conf; do
    fresh V0; cur V0; rec cur=V0; "$D" efv-set LoaderEntryDefault 7 "$v"; boot $S1 V0 0 a >/dev/null
    case $v in auto-windows|windows-boot-manager|gk3-android|gk3-android.conf) want=keep ;; *) want=delete ;; esac
    if [ $want = keep ]; then chk "$v ⇒ 保留" '[ "$(efhex LoaderEntryDefault)" != absent ]'
    else chk "$v ⇒ 删除" '[ "$(efhex LoaderEntryDefault)" = absent ]'; fi
done

fresh V0; cur V0; rec cur=V0; "$D" efv-set LoaderEntrySelected 6 gk3-android.conf
"$D" efv-set LoaderEntries 6 gk3-android.conf my-android-a.conf auto-windows; "$D" efv-set LoaderEntryDefault 7 my-android-a.conf
boot $S1 V0 0 a >/dev/null
chk "外层还列出的 my-android-a.conf（用户的条目，名字凑巧相像）⇒ 保留" '[ "$(efhex LoaderEntryDefault)" != absent ]'
fresh V0; cur V0; rec cur=V0; "$D" efv-set LoaderEntrySelected 6 gk3-android.conf
"$D" efv-set LoaderEntries 6 gk3-android.conf auto-windows; "$D" efv-set LoaderEntryDefault 7 "$MID-android-b.conf"
boot $S1 V0 0 a >/dev/null
chk "外层已不列出的 $MID-android-b.conf（清理过的直连条目）⇒ 删除" '[ "$(efhex LoaderEntryDefault)" = absent ]'

echo "═ 用户把直连条目 a 的 linux、devicetree、initrd 改成反斜杠写法（照样能启动）⇒ 条目保留，它用的 /$MID/android/ 也保留"
mfresh
printf 'title      crDroid\nsort-key   zandroida\noptions    console=tty0 androidboot.slot_suffix=_a\nlinux      \\%s\\android\\slot_a\\Image\ndevicetree \\%s\\android\\slot_a\\gaokun3.dtb\ninitrd     \\%s\\android\\slot_a\\ramdisk.img\n' $MID $MID $MID > "$TE/$MID-android-a.conf"
grep -q '^linux      \\' "$TE/$MID-android-a.conf" || bad "直连条目 a 没写成反斜杠写法"
boot $S1 V1 1 b
chk "反斜杠写法的直连条目保留、b 的直连条目删除，日志记下保留的原因" '[ -f "$TE/$MID-android-a.conf" ] && [ ! -e "$TE/$MID-android-b.conf" ] && grep -q "keeping $MID-android-a.conf" "$T/log"'
chk "/$MID/android/ 保留（slot_a 的内核在），没人用的 /$MID/rescue/ 照样删除" '[ -f "$T/esp/$MID/android/slot_a/Image" ] && [ ! -e "$T/esp/$MID/rescue" ] && grep -q "keeping /$MID/android/: an entry still uses it" "$T/log"'
chk "其余清理照做：0.3.0 回收、error 空" '[ "$(gls)" = "V1 current gk3boot.efi " ] && [ ! -e "$TE/gk3boot-android-a.conf" ] && [ -z "$(p error)" ]'

echo "═ 用户自己的条目用相对路径与 /./ 引用 /$MID/rescue/ ⇒ rescue/ 保留，没人用的 /$MID/android/ 照样删除"
mfresh
printf 'title my rescue\nlinux %s/./rescue/initrd\n' $MID > "$TE/my-rescue.conf"
boot $S1 V1 1 b
chk "/$MID/rescue/ 保留、/$MID/android/ 删除，用户条目还在" '[ -d "$T/esp/$MID/rescue" ] && [ ! -e "$T/esp/$MID/android" ] && [ -f "$TE/my-rescue.conf" ]'

# ── 启动管理器变量；属性导出与 rc 触发器 ──
EVF=$T/efivars; GUID=4a67b082-0a4c-41cf-b6c7-440b29bb8c4f
ENTRIES=(gk3-android windows-boot-manager debian-12.conf)
bfresh() {   # bfresh <LoaderFeatures 十六进制>：外层写的三个变量；misc 有记录、当前槽 _b 已标成功、BCB 空
    fresh V0; cur V0; rec cur=V0; "$D" bcab "$T/misc.img" b 1
    "$D" efv-set LoaderEntrySelected 6 gk3-android
    "$D" efv-set LoaderEntries 6 "${ENTRIES[@]}"
    "$D" efv-set-u64 LoaderFeatures "$1"
    printf 'ro.boot.slot_suffix=_b\n' > "$T/props"
}
blis() { OUT=$(GK3T_PROPS="$T/props" "$D" bli 2>>"$T/log"); echo "$OUT" | sed 's/^/    /'; }
req() { OUT=$(GK3T_PROPS="$T/props" "$D" request "$1" 2>>"$T/log"); echo "$OUT" | sed 's/^/    /'; }
ack() { echo "$OUT" | sed -n 's/^ack=//p'; }
u16() { printf '%s' "$1" | iconv -f ascii -t utf-16le | od -An -tx1 | tr -d ' \n'; }
var() { echo "07000000$(u16 "$1")0000"; }       # 我们写的变量：属性 NV|BS|RT + UTF-16LE + 结尾 NUL
vmode() { stat -c %a "$EVF/$1-$GUID"; }
efsnap() { (cd "$EVF" && for f in $(LC_ALL=C ls); do echo "$f $(md5q "$f")"; done); }
sets() { echo "$OUT" | sed -n 's/^ioctl get=[0-9]* set=//p'; }

echo "═ 开机时不写 LoaderEntryOneShot（只在必须交给 gk3boot 的重启时写）"
bfresh 7f; blis
chk "bli=1、oneshot_ok=1、LoaderEntryOneShot 不存在" '[ "$(p bli)" = 1 ] && [ "$(p oneshot_ok)" = 1 ] && [ "$(efhex LoaderEntryOneShot)" = absent ]'
bfresh 07; blis
chk "没有 bit3 ⇒ oneshot_ok=0" '[ "$(efhex LoaderEntryOneShot)" = absent ] && [ "$(p oneshot_ok)" = 0 ]'
bfresh 7f; rm "$EVF/LoaderEntrySelected-$GUID"; blis
chk "没有 LoaderEntrySelected ⇒ bli=0、不写、error 空" '[ "$(p bli)" = 0 ] && [ "$(efhex LoaderEntryOneShot)" = absent ] && [ "$(efsnap | grep -c .)" = 2 ]'

echo "═ 重启（--gk3-shutdown）：BCB 待执行、当前槽未标成功、下次开机启动另一槽时写 LoaderEntryOneShot = LoaderEntrySelected"
# 关机钩子按 sys.shutdown.requested 区分关机与重启（init 不把 sys.powerctl 写进属性区，钩子读到的总是空串）：
# 经框架时 ShutdownThread 写 "1"+原因（重启）或 "0"+原因（关机）；adb reboot、reboot 命令直接设 sys.powerctl，没有这个属性。
# sd <sys.shutdown.requested 的值>，"-" 表示不设（直接设 sys.powerctl 的情形）。与真机一样，属性里没有 sys.powerctl。
# 其后的参数是另加的属性（属性=值）。
sd() { { [ "$1" = - ] || printf 'sys.shutdown.requested=%s\n' "$1"; printf 'ro.boot.slot_suffix=_b\n'; shift; [ $# = 0 ] || printf '%s\n' "$@"; } > "$T/props"; OUT=$(GK3T_PROPS="$T/props" "$D" shutdown 2>>"$T/log"); }
bfresh 7f; sd 1
chk "经框架的普通重启（没有待办）⇒ 不写、rc=0：进外层的默认项" '[ "$OUT" = rc=0 ] && [ "$(efhex LoaderEntryOneShot)" = absent ]'
bfresh 7f; sd -
chk "adb reboot（没有 sys.shutdown.requested，没有待办）⇒ 不写" '[ "$OUT" = rc=0 ] && [ "$(efhex LoaderEntryOneShot)" = absent ]'
bfresh 7f; "$D" bcb "$T/misc.img" boot-recovery; sd -
chk "adb reboot recovery（init 写好了 BCB，没有 sys.shutdown.requested）⇒ 写 gk3-android、0444" '[ "$OUT" = rc=0 ] && [ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ] && [ "$(vmode LoaderEntryOneShot)" = 444 ]'
bfresh 7f; "$D" bcb "$T/misc.img" boot-recovery; sd 1recovery
chk "经框架重启到 recovery（1recovery）⇒ 写" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ]'
bfresh 7f; "$D" bcb "$T/misc.img" bootonce-bootloader; sd -
chk "adb reboot bootloader ⇒ 写" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ]'
bfresh 7f; "$D" ota "$T/misc.img" a; sd 1
chk "OTA 装好、下次开机启动 _a ⇒ 写" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ]'
bfresh 7f; "$D" bcab "$T/misc.img" b 0; sd 1userrequested
chk "当前槽 _b 未标成功（新槽验证中）⇒ 写" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ]'
bfresh 7f; "$D" bcb "$T/misc.img" boot-recovery; "$D" efv-set LoaderEntryOneShot 7 windows-boot-manager; sd -
chk "已有别的 OneShot（重启到指定的系统）⇒ 保留" '[ "$(efhex LoaderEntryOneShot)" = "$(var windows-boot-manager)" ]'
bfresh 7f; "$D" bcb "$T/misc.img" boot-recovery; sd 0userrequested
chk "经框架关机（0userrequested，即使 BCB 待执行）⇒ 不写：开机进外层的默认项" '[ "$OUT" = rc=0 ] && [ "$(efhex LoaderEntryOneShot)" = absent ]'
bfresh 7f; "$D" ota "$T/misc.img" a; sd 0
chk "经框架关机（0，OTA 装好等着启动）⇒ 不写" '[ "$(efhex LoaderEntryOneShot)" = absent ]'
bfresh 7f; "$D" bcb "$T/misc.img" boot-recovery; sd -
chk "已知限制：reboot -p（直接设 sys.powerctl 关机）无法与重启区分，有待办时按重启写" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ]'
bfresh 07; "$D" bcb "$T/misc.img" boot-recovery; sd -
chk "外层没有 bit3 ⇒ 不写" '[ "$(efhex LoaderEntryOneShot)" = absent ]'
bfresh 7f; rm "$EVF/LoaderEntrySelected-$GUID"; "$D" bcb "$T/misc.img" boot-recovery; sd -
chk "没有 LoaderEntrySelected ⇒ 不写" '[ "$(efhex LoaderEntryOneShot)" = absent ]'
bfresh 7f; "$D" bcb "$T/misc.img" boot-recovery; export GK3T_NO_EFIVARFS=1; sd -; unset GK3T_NO_EFIVARFS
chk "efivarfs 没挂上 ⇒ 什么都不做、rc=0" '[ "$OUT" = rc=0 ] && [ "$(efhex LoaderEntryOneShot)" = absent ]'

echo "═ 开机完成：LoaderEntryOneShot 等于 LoaderEntrySelected（gk3boot 为还在验证的开机写下的）时删除"
bfresh 7f; "$D" efv-set LoaderEntryOneShot 7 gk3-android; boot V0 V0 0 b
chk "等于 self ⇒ 删除、error 空" '[ "$(efhex LoaderEntryOneShot)" = absent ] && [ -z "$(p error)" ]'
bfresh 7f; "$D" efv-set LoaderEntryOneShot 7 windows-boot-manager; boot V0 V0 0 b
chk "别的条目（重启到指定的系统）⇒ 保留" '[ "$(efhex LoaderEntryOneShot)" = "$(var windows-boot-manager)" ]'
bfresh 7f; boot V0 V0 0 b
chk "没有 OneShot ⇒ 什么都不做" '[ "$(efhex LoaderEntryOneShot)" = absent ] && [ -z "$(p error)" ]'
bfresh 7f; "$D" efv-set LoaderEntryOneShot 7 gk3-android; "$D" ota "$T/misc.img" a; boot V0 V0 0 b
chk "等于 self，但下次开机要启动另一槽（OTA 装好了）⇒ 保留" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ] && [ -z "$(p error)" ]'
bfresh 7f; "$D" efv-set LoaderEntryOneShot 7 gk3-android; "$D" bcb "$T/misc.img" bootonce-bootloader; boot V0 V0 0 b
chk "等于 self，但 BCB 待执行（init 已为重启写好）⇒ 保留" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ]'

echo "═ 开机完成时的删除与关机钩子在 misc 的 flock 下串行"
bfresh 7f; "$D" bcb "$T/misc.img" boot-recovery
"$D" lockmisc 1500 > "$T/lockout" & LP=$!
for i in $(seq 100); do grep -q locked "$T/lockout" 2>/dev/null && break; sleep 0.02; done
t0=$(date +%s%N); sd -; t1=$(date +%s%N); wait $LP
chk "另一进程持锁时关机钩子等它放锁（≥1 s）之后才读写，照常写 gk3-android" '[ "$(cat "$T/lockout")" = locked=1 ] && [ $(( (t1 - t0) / 1000000 )) -ge 1000 ] && [ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ]'
bfresh 7f; "$D" efv-set LoaderEntryOneShot 7 gk3-android
"$D" lockmisc 1500 > "$T/lockout" & LP=$!
for i in $(seq 100); do grep -q locked "$T/lockout" 2>/dev/null && break; sleep 0.02; done
t0=$(date +%s%N); boot V0 V0 0 b; t1=$(date +%s%N); wait $LP
chk "另一进程持锁时开机完成线程等它放锁（≥1 s）之后才删除" '[ $(( (t1 - t0) / 1000000 )) -ge 1000 ] && [ "$(efhex LoaderEntryOneShot)" = absent ] && [ -z "$(p error)" ]'

echo "═ 迁移后的第一次开机：systemd-boot 选的 gk3boot-android-b.conf 被开机完成时的清理删掉 ⇒ 回到 Android 改用 gk3-android.conf"
mold() {   # mold <b 槽已标成功 0|1>：mfresh 再加上 systemd-boot 写的变量（OneShot 是 gk3boot 为这次开机写下的 gk3boot-android-b.conf）
    mfresh; "$D" bcab "$T/misc.img" b "$1"
    "$D" efv-set LoaderEntrySelected 6 gk3boot-android-b.conf
    "$D" efv-set LoaderEntries 6 gk3-android.conf gk3boot-android-a.conf gk3boot-android-b.conf auto-windows
    "$D" efv-set-u64 LoaderFeatures 7f
}
mold 0; boot $S1 V1 1 b
chk "新槽还在验证（下一次重启仍要交给 gk3boot）⇒ 条目删了、OneShot 改写成 gk3-android.conf、导出 android、error 空" '[ ! -e "$TE/gk3boot-android-b.conf" ] && [ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android.conf)" ] && [ "$(p android)" = gk3-android.conf ] && [ -z "$(p error)" ]'
mold 1; boot $S1 V1 1 b; A=$(p android)
chk "新槽已标成功 ⇒ OneShot 照常删除" '[ "$(efhex LoaderEntryOneShot)" = absent ] && [ "$A" = gk3-android.conf ]'
"$D" bcb "$T/misc.img" boot-recovery; sd - "vendor.gaokun3.bootentry.android=$A"
chk "同一次开机里 adb reboot recovery ⇒ 关机钩子写 gk3-android.conf" '[ "$OUT" = rc=0 ] && [ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android.conf)" ]'
mold 1; export GK3T_REQUEST=default_android; boot $S1 V1 1 b; unset GK3T_REQUEST
chk "同一次开机里 default_android ⇒ LoaderEntryDefault = gk3-android.conf" '[[ "$(ack)" =~ ^default_android:ok: ]] && [ "$(efhex LoaderEntryDefault)" = "$(var gk3-android.conf)" ]'
mold 0; "$D" efv-set LoaderEntrySelected 6 gk3boot-android-b; "$D" efv-set LoaderEntries 6 gk3-android gk3boot-android-b
"$D" efv-set LoaderEntryOneShot 7 gk3boot-android-b; boot $S1 V1 1 b
chk "Visor 给的 ID（不带 .conf）⇒ 改用 gk3-android" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android)" ] && [ "$(p android)" = gk3-android ]'
mold 0; "$D" efv-set LoaderEntries 6 gk3boot-android-b.conf auto-windows; boot $S1 V1 1 b
chk "LoaderEntries 里没有 gk3-android ⇒ 不改、记警告" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3boot-android-b.conf)" ] && [ "$(p android)" = "<unset>" ] && grep -q "lists no gk3-android entry" "$T/log"'
mold 0; rm "$TE/gk3-android.conf"; boot $S1 V1 1 b
chk "没有清理（gk3-android.conf 不在）⇒ 条目还在，不改" '[ -f "$TE/gk3boot-android-b.conf" ] && [ "$(efhex LoaderEntryOneShot)" = "$(var gk3boot-android-b.conf)" ] && [ "$(p android)" = "<unset>" ]'

echo "═ 迁移清理删掉了这次开机的条目、之后删除 ESP 上的内核副本时失败 ⇒ 照样改用 gk3-android.conf；HAL 重启后 default_android 同样用它"
mold 0; chmod 555 "$T/esp/$MID/android/slot_b"; boot $S1 V1 1 b; chmod 755 "$T/esp/$MID/android/slot_b"
chk "清理失败（error 非空）而条目已删 ⇒ OneShot 改写成 gk3-android.conf、导出 android" '[ ! -e "$TE/gk3boot-android-b.conf" ] && [ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android.conf)" ] && [ "$(p android)" = gk3-android.conf ] && [ -n "$(p error)" ]'
mold 1; export GK3T_REQUEST=default_android
boot $S1 V1 1 b vendor.gaokun3.bootentry.done=1-1 vendor.gaokun3.bootentry.android=gk3-android.conf; unset GK3T_REQUEST
chk "HAL 在同一次开机里重启（done 已在，开机完成线程不再运行）⇒ default_android 从 android 属性取回 gk3-android.conf" '[[ "$(ack)" =~ ^default_android:ok: ]] && [ "$(efhex LoaderEntryDefault)" = "$(var gk3-android.conf)" ]'

echo "═ 迁移清理在删掉这次开机的条目之后、各步之间进程被杀（HAL 重启，属性区还在）⇒ 重跑后照样回到 gk3-android"
rerun() {   # rerun <s1> <dir> <trial> <slot>：同 boot，另并入被杀进程设过的属性
    { [ -n "$1" ] && echo "ro.boot.gk3boot.s1=$1"; [ -n "$2" ] && echo "ro.boot.gk3boot.dir=$2"
      [ "$3" = 1 ] && echo "ro.boot.gk3boot.trial=1"; echo "ro.boot.slot_suffix=_$4"; cat "$T/plog"; } > "$T/props"
    OUT=$(GK3T_PROPS="$T/props" "$D" run 2>"$T/log"); RC=$?
}
kill1() {  # kill1 <unlink 的后缀> <b 槽已标成功 0|1>：删掉以它结尾的文件之后进程退出
    mold "$2"; rm -f "$T/plog"; export GK3T_PROPS_LOG=$T/plog GK3T_STOP_AFTER_UNLINK=$1; boot $S1 V1 1 b
    unset GK3T_PROPS_LOG GK3T_STOP_AFTER_UNLINK
}
for pt in /gk3boot-android-b.conf /android/slot_b/Image /0.3.0/gk3boot.efi; do
    kill1 $pt 0
    chk "[$pt] 进程在删除之后退出（98），这时 OneShot 已不指向删掉的 gk3boot-android-b.conf" '[ "$RC" = 98 ] && [ ! -e "$TE/gk3boot-android-b.conf" ] && [ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android.conf)" ]'
    rerun $S1 V1 1 b
    chk "[$pt] 重跑：OneShot 仍是 gk3-android.conf（新槽还在验证）、导出 android" '[ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android.conf)" ] && [ "$(p android)" = gk3-android.conf ]'
    kill1 $pt 1; rerun $S1 V1 1 b; A=$(p android)
    "$D" bcb "$T/misc.img" boot-recovery; sd - "vendor.gaokun3.bootentry.android=${A/<unset>/}"
    chk "[$pt] 新槽已标成功：重跑后 OneShot 删除，之后 adb reboot recovery 写 gk3-android.conf" '[ "$A" = gk3-android.conf ] && [ "$(efhex LoaderEntryOneShot)" = "$(var gk3-android.conf)" ]'
    kill1 $pt 1; export GK3T_REQUEST=default_android; rerun $S1 V1 1 b; unset GK3T_REQUEST
    chk "[$pt] 重跑后 default_android ⇒ gk3-android.conf" '[[ "$(ack)" =~ ^default_android:ok: ]] && [ "$(efhex LoaderEntryDefault)" = "$(var gk3-android.conf)" ]'
done

echo "═ 五类请求：ack = <请求>:ok:<pid>-<序号>；写的变量一律 NV|BS|RT，写完置回 immutable"
bfresh 7f
req menu
chk "menu ⇒ LoaderConfigTimeoutOneShot = menu-force（数据 22 字节）" '[[ "$(ack)" =~ ^menu:ok:[0-9]+-1$ ]] && [ "$(efhex LoaderConfigTimeoutOneShot)" = "$(var menu-force)" ] && h=$(efhex LoaderConfigTimeoutOneShot) && [ $(( ${#h} / 2 - 4 )) = 22 ]'
chk "ring 清回 0" '[ "$(echo "$OUT" | sed -n "s/^ring=//p")" = 0 ]'
req oneshot_1
chk "oneshot_1 ⇒ LoaderEntryOneShot = windows-boot-manager" '[[ "$(ack)" =~ ^oneshot_1:ok: ]] && [ "$(efhex LoaderEntryOneShot)" = "$(var windows-boot-manager)" ]'
req default_2
chk "default_2 ⇒ LoaderEntryDefault = debian-12.conf、0444；default 与 default_index 跟着更新" '[[ "$(ack)" =~ ^default_2:ok: ]] && [ "$(efhex LoaderEntryDefault)" = "$(var debian-12.conf)" ] && [ "$(vmode LoaderEntryDefault)" = 444 ] && [ "$(p default)" = debian-12.conf ] && [ "$(p default_index)" = 2 ]'
req default_android
chk "default_android ⇒ LoaderEntryDefault = LoaderEntrySelected 的值（改写已有的 immutable 变量）" '[[ "$(ack)" =~ ^default_android:ok: ]] && [ "$(efhex LoaderEntryDefault)" = "$(var gk3-android)" ] && [ "$(p default_index)" = 0 ] && [ "$(sets)" -ge 2 ]'
req default_clear
chk "default_clear ⇒ 删除；default 空、default_index=-1" '[[ "$(ack)" =~ ^default_clear:ok: ]] && [ "$(efhex LoaderEntryDefault)" = absent ] && [ -z "$(p default)" ] && [ "$(p default_index)" = -1 ]'

echo "═ Android 待办（BCB 非空、当前槽未标成功）时拒绝 oneshot，其余请求照常"
bfresh 7f; "$D" bcb "$T/misc.img" boot-recovery; blis >/dev/null; OS0=$(efhex LoaderEntryOneShot)
req oneshot_1
chk "BCB 的 command 非空 ⇒ error:android-pending、OneShot 不变" '[[ "$(ack)" =~ ^oneshot_1:error:android-pending: ]] && [ "$(efhex LoaderEntryOneShot)" = "$OS0" ]'
bfresh 7f; "$D" bcab "$T/misc.img" b 0
req oneshot_1
chk "当前槽 _b 未标成功（OTA 新槽验证中）⇒ error:android-pending" '[[ "$(ack)" =~ ^oneshot_1:error:android-pending: ]] && [ "$(efhex LoaderEntryOneShot)" = absent ]'
req default_1
chk "default_1 不受限 ⇒ ok" '[[ "$(ack)" =~ ^default_1:ok: ]]'
req menu
chk "menu 不受限 ⇒ ok" '[[ "$(ack)" =~ ^menu:ok: ]]'

echo "═ 外层没有导出 LoaderEntrySelected ⇒ 一律 error:no-bli，不写任何变量"
bfresh 7f; rm "$EVF/LoaderEntrySelected-$GUID"; E0=$(efsnap)
for r in menu oneshot_0 default_0 default_android default_clear; do
    req $r >/dev/null; chk "$r ⇒ error:no-bli" '[[ "$(ack)" =~ ^$r:error:no-bli: ]]'
done
chk "变量一个没动" '[ "$(efsnap)" = "$E0" ]'

echo "═ LoaderFeatures 缺对应的位 ⇒ error:feature"
bfresh 1; E0=$(efsnap)
for r in menu oneshot_0 default_0 default_android default_clear; do
    req $r >/dev/null; chk "只有 bit0：$r ⇒ error:feature" '[[ "$(ack)" =~ ^$r:error:feature: ]]'
done
chk "变量一个没动" '[ "$(efsnap)" = "$E0" ]'
bfresh 2
req menu >/dev/null; chk "只有 bit1：menu ⇒ ok" '[[ "$(ack)" =~ ^menu:ok: ]]'
req oneshot_0 >/dev/null; chk "只有 bit1：oneshot_0 ⇒ error:feature" '[[ "$(ack)" =~ ^oneshot_0:error:feature: ]]'
req default_0 >/dev/null; chk "只有 bit1：default_0 ⇒ error:feature" '[[ "$(ack)" =~ ^default_0:error:feature: ]]'

echo "═ 序号越界 ⇒ error:index"
bfresh 7f
req oneshot_3 >/dev/null; chk "3 个条目、oneshot_3 ⇒ error:index" '[[ "$(ack)" =~ ^oneshot_3:error:index: ]]'
req default_15 >/dev/null; chk "default_15 ⇒ error:index" '[[ "$(ack)" =~ ^default_15:error:index: ]]'

echo "═ 超过 91 字节的 ID 跳过、不占序号；最多导出 16 个"
LONG=$(printf 'x%.0s' $(seq 1 92))
bfresh 7f; "$D" efv-set LoaderEntries 6 gk3-android "$LONG" windows-boot-manager; blis
chk "entries=2、entry.0=gk3-android、entry.1=windows-boot-manager、没有 entry.2" '[ "$(p entries)" = 2 ] && [ "$(p entry.0)" = gk3-android ] && [ "$(p entry.1)" = windows-boot-manager ] && [ -z "$(p entry.2)" ]'
req default_1 >/dev/null
chk "default_1 ⇒ windows-boot-manager" '[ "$(efhex LoaderEntryDefault)" = "$(var windows-boot-manager)" ]'
bfresh 7f; "$D" efv-set LoaderEntries 6 $(seq -f 'e%g' 0 17); blis
chk "18 个条目 ⇒ entries=16、entry.15=e15、没有 entry.16" '[ "$(p entries)" = 16 ] && [ "$(p entry.15)" = e15 ] && [ -z "$(p entry.16)" ]'

echo "═ 不认识的请求 ⇒ error:unknown-request"
bfresh 7f
for r in bogus oneshot_16 oneshot_01 default_x next_windows default_windows; do
    req $r >/dev/null; chk "$r ⇒ error:unknown-request" '[[ "$(ack)" =~ ^$r:error:unknown-request: ]]'
done

echo "═ 写变量失败 ⇒ error:efivars；efivarfs 没挂上 ⇒ bli=0、error 记 efivars"
bfresh 7f; chmod 0555 "$EVF"
req menu >/dev/null; chk "新建变量失败 ⇒ menu:error:efivars" '[[ "$(ack)" =~ ^menu:error:efivars: ]]'
chmod 0755 "$EVF"
export GK3T_NO_EFIVARFS=1; blis; req menu >/dev/null; R0=$(ack); boot $S1 V0 0 b >/dev/null; unset GK3T_NO_EFIVARFS
chk "bli=0、请求 error:no-bli、开机完成时 error 含 efivars" '[ "$(p bli)" = 0 ] && [[ "$R0" =~ ^menu:error:no-bli: ]] && echo "$(p error)" | grep -q efivars'

echo "═ HAL 启动后导出：bli、self、entries、entry.<i>、menu_ok/oneshot_ok/default_ok、default、default_index"
bfresh 7fff; "$D" efv-set LoaderEntryDefault 7 auto-windows; blis
chk "bli=1 self=gk3-android entries=3、entry.0–2 按原顺序" '[ "$(p bli)" = 1 ] && [ "$(p self)" = gk3-android ] && [ "$(p entries)" = 3 ] && [ "$(p entry.0) $(p entry.1) $(p entry.2)" = "gk3-android windows-boot-manager debian-12.conf" ]'
chk "三个 _ok 都是 1；default=auto-windows 不在条目里 ⇒ default_index=-1" '[ "$(p menu_ok)$(p oneshot_ok)$(p default_ok)" = 111 ] && [ "$(p default)" = auto-windows ] && [ "$(p default_index)" = -1 ]'
bfresh 2; "$D" efv-set LoaderEntryDefault 7 WINDOWS-BOOT-MANAGER; blis
chk "LoaderFeatures=0x2 ⇒ menu_ok=1 oneshot_ok=0 default_ok=0；ID 不分大小写 ⇒ default_index=1" '[ "$(p menu_ok)$(p oneshot_ok)$(p default_ok)" = 100 ] && [ "$(p default)" = WINDOWS-BOOT-MANAGER ] && [ "$(p default_index)" = 1 ]'

echo "═ 开机完成后 HAL 的属性齐全（done 最后写）"
bfresh 7fff; printf 'ro.boot.gk3boot.s1=%s\nro.boot.gk3boot.dir=V0\nro.boot.slot_suffix=_b\nro.boot.bootloader=gk3boot-0.4.0\nro.boot.gk3boot.dispatch=1\n' "$S1" > "$T/props"
OUT=$(GK3T_PROPS="$T/props" "$D" run 2>"$T/log")
chk "bli、self、entries、version、stage1、executor、streak、error、done 都有值" '[ "$(p bli)" = 1 ] && [ "$(p self)" = gk3-android ] && [ "$(p entries)" = 3 ] && [ "$(p version)" = 0.4.0 ] && [ "$(p stage1)" = "$S1" ] && [ "$(p executor)" = 1 ] && [ "$(p streak)" = 0 ] && [ -z "$(p error)" ] && [ -n "$(p done)" ]'

echo "═ rc：35 个请求值逐一按字面值转写并置 ring；on shutdown 调 --gk3-shutdown"
RCF=$BC/android.hardware.boot-service.gaokun3.rc
want=$(printf '%s\n' menu oneshot_{0..15} default_{0..15} default_android default_clear | LC_ALL=C sort)
got=$(sed -n 's/^on property:sys.gaokun3.bootreq=//p' "$RCF" | LC_ALL=C sort)
chk "触发器正好是这 35 个值" '[ "$got" = "$want" ] && [ "$(echo "$got" | grep -c .)" = 35 ]'
chk "每个触发器下面两行：request <同一个值>、ring 1" 'awk '"'"'/^on property:sys.gaokun3.bootreq=/ { v = substr($0, index($0, "=") + 1); getline a; getline b; if (a != "    setprop vendor.gaokun3.bootentry.request " v || b != "    setprop vendor.gaokun3.bootentry.ring 1") bad = 1; n++ } END { exit !(n == 35 && !bad) }'"'"' "$RCF"'
chk "persist.vendor.gaokun3.gk3boot 的 off 与空值各有一个触发器，都改回 action（回滚到旧 ROM 时不删版本目录）" '( for v in off ""; do grep -A1 -xF "on property:persist.vendor.gaokun3.gk3boot=$v" "$RCF" | tail -1 | grep -qxF "    setprop persist.vendor.gaokun3.gk3boot action" || exit 1; done )'
chk "on shutdown 调 --gk3-shutdown，不再有 --gk3-mark-poweroff" 'grep -qx "    exec - root root -- /vendor/bin/hw/android.hardware.boot-service.gaokun3 --gk3-shutdown" "$RCF" && ! grep -q mark-poweroff "$RCF"'

echo "═ rc 里的每个值 HAL 都认得（16 个条目、全部功能位、没有待办 ⇒ 全部 ok）"
bfresh 7fff; "$D" efv-set LoaderEntries 6 $(seq -f 'e%g' 0 15); NOK=0
for r in $got; do req $r >/dev/null; [[ "$(ack)" =~ ^$r:ok: ]] || { NOK=$((NOK + 1)); echo "    $r ⇒ $(ack)"; }; done
chk "35 个请求都回 ok" '[ "$NOK" = 0 ]'

# ── EfiVars（efivarfs 上的变量读写）：假 efivarfs 是 $T/efivars 目录，immutable 用文件的写权限位表示（shim.h）──
EV=$T/efivars
efv() { OUT=$("$D" "$@" 2>>"$T/log"); }
evp() { echo "$OUT" | tr ' ' '\n' | sed -n "s/^$1=//p" | head -1; }
evmode() { stat -c %a "$EV/$1-4a67b082-0a4c-41cf-b6c7-440b29bb8c4f"; }
U16_ANDROID=67006b0033002d0061006e00640072006f0069006400   # "gk3-android" 的 UTF-16LE

echo "═ 新建变量：属性 07 00 00 00 + UTF-16LE + 00 00，一次写入；写完读回、置回 immutable"
rm -rf "$T"; mkdir -p "$EV"
efv efv-write LoaderEntryOneShot gk3-android
chk "ok=1、文件字节 = 07000000 + gk3-android 的 UTF-16LE + 0000" '[ "$(evp ok)" = 1 ] && [ "$("$D" efv-hex LoaderEntryOneShot)" = "07000000${U16_ANDROID}0000" ]'
chk "写完置回 immutable（0444）、SETFLAGS 调过" '[ "$(evmode LoaderEntryOneShot)" = 444 ] && [ "$(echo "$OUT" | sed -n "s/^ioctl get=[0-9]* set=//p")" -ge 1 ]'

echo "═ 改写已有的 immutable 变量：先清 immutable 再写，之后照样 immutable"
efv efv-write LoaderEntryOneShot auto-windows
chk "ok=1、读出来是新值、仍是 0444" '[ "$(evp ok)" = 1 ] && [ "$("$D" efv-read LoaderEntryOneShot | sed -n "s/^ok=1 value=//p")" = auto-windows ] && [ "$(evmode LoaderEntryOneShot)" = 444 ]'
chk "GETFLAGS ≥ 2 次、SETFLAGS ≥ 2 次（清、设回）" '[ "$(echo "$OUT" | sed -n "s/^ioctl get=\([0-9]*\) .*/\1/p")" -ge 2 ] && [ "$(echo "$OUT" | sed -n "s/^ioctl get=[0-9]* set=//p")" -ge 2 ]'

echo "═ 删除 immutable 变量：清 immutable 后 unlink，确认已不存在；不存在的变量算删除成功"
efv efv-delete LoaderEntryOneShot
chk "ok=1、文件没了、SETFLAGS 调过" '[ "$(evp ok)" = 1 ] && [ "$("$D" efv-hex LoaderEntryOneShot)" = absent ] && [ "$(echo "$OUT" | sed -n "s/^ioctl get=[0-9]* set=//p")" -ge 1 ]'
efv efv-delete LoaderEntryOneShot
chk "再删一次：ok=1、没有调 ioctl" '[ "$(evp ok)" = 1 ] && [ "$(echo "$OUT" | sed -n "s/^ioctl //p")" = "get=0 set=0" ]'

echo "═ 读：外层写的易失变量（属性 06）、LoaderEntries 列表、LoaderFeatures、非 ASCII 的 ID"
"$D" efv-set LoaderEntrySelected 6 gk3-android
"$D" efv-set LoaderEntries 6 gk3-android windows-boot-manager "Linux 系统" auto-reboot-to-firmware-setup
"$D" efv-set-u64 LoaderFeatures 7fff
efv efv-read LoaderEntrySelected
chk "LoaderEntrySelected = gk3-android" '[ "$(evp ok)" = 1 ] && [ "$(echo "$OUT" | sed -n "s/^ok=1 value=//p")" = gk3-android ]'
efv efv-list LoaderEntries
chk "LoaderEntries 四项、按原顺序、UTF-8 解码正确" '[ "$(echo "$OUT" | sed -n "s/^ok=1 n=//p")" = 4 ] && [ "$(echo "$OUT" | sed -n "s/^item=//p" | tr "\n" "|")" = "gk3-android|windows-boot-manager|Linux 系统|auto-reboot-to-firmware-setup|" ]'
efv efv-u64 LoaderFeatures
chk "LoaderFeatures = 0x7fff" '[ "$(echo "$OUT" | sed -n "s/^ok=1 value=//p")" = 0x7fff ]'
efv efv-read LoaderEntryDefault
chk "不存在的变量 ⇒ ok=0" '[ "$(evp ok)" = 0 ]'
: > "$EV/LoaderEntryDefault-4a67b082-0a4c-41cf-b6c7-440b29bb8c4f"; efv efv-read LoaderEntryDefault
chk "空文件（尚未提交的变量）⇒ ok=0" '[ "$(evp ok)" = 0 ]'
printf '\006\000\000\000a\000b' > "$EV/LoaderEntryDefault-4a67b082-0a4c-41cf-b6c7-440b29bb8c4f"; efv efv-read LoaderEntryDefault
chk "数据为奇数长度 ⇒ ok=0" '[ "$(evp ok)" = 0 ]'

echo "═ 写失败：目录不可写（新建失败）⇒ ok=0；efivarfs 没挂上 ⇒ Mounted()=0"
rm -rf "$EV"; mkdir -p "$EV"; chmod 0555 "$EV"
efv efv-write LoaderConfigTimeoutOneShot menu-force
chk "ok=0、没有留下文件" '[ "$(evp ok)" = 0 ] && [ "$("$D" efv-hex LoaderConfigTimeoutOneShot)" = absent ]'
chmod 0755 "$EV"
efv efv-mounted
chk "假 efivarfs ⇒ mounted=1" '[ "$(evp mounted)" = 1 ]'
OUT=$(GK3T_NO_EFIVARFS=1 "$D" efv-mounted 2>>"$T/log")
chk "GK3T_NO_EFIVARFS ⇒ mounted=0" '[ "$(evp mounted)" = 0 ]'

# ── 找 ESP（EspSlot.cpp）：EFI/gk3boot/gk3boot.efi 是普通文件，或 loader/entries 里有 *-android-*.conf ──
ED=$T/dev/block
esp_new() { mkdir -p "$ED/$1/EFI/gk3boot"; printf 'MZstage1' > "$ED/$1/EFI/gk3boot/gk3boot.efi"; }
esp_old() { mkdir -p "$ED/$1/loader/entries"; printf 'linux /%s/android/slot_a/Image\n' $MID > "$ED/$1/loader/entries/$MID-android-a.conf"; }
esp_win() { mkdir -p "$ED/$1/EFI/Microsoft/Boot"; printf 'MZwin' > "$ED/$1/EFI/Microsoft/Boot/bootmgfw.efi"; }
efresh() { rm -rf "$T"; mkdir -p "$ED/by-name" "$T/mnt"; }
ego() { OUT=$(GK3T_MOUNT_LOG="$T/mlog" "$B/espdrv" 2>>"$T/log"); echo "$OUT" | sed 's/^/    /'; }

echo "═ by-name/esp 是新布局（只有第一级，没有 loader/entries）⇒ 用它"
efresh; esp_new nvme0n1p5; ln -s ../nvme0n1p5 "$ED/by-name/esp"; ego
chk "ok=1 dev=by-name/esp、两次都是只读挂（先探测、再正式挂）、内容判据当场认出（不是按名字退回）" '[ "$OUT" = "ok=1 dev=$ED/by-name/esp" ] && [ "$(grep -c "^ro vfat $ED/by-name/esp " "$T/mlog")" = 2 ] && ! grep -q "falling back" "$T/log"'

echo "═ by-name/esp 是 Windows 自己的 ESP，by-name/EFI_system_partition 是旧布局（只有直连条目）⇒ 用后者"
efresh; esp_win nvme0n1p1; esp_old nvme0n1p6; ln -s ../nvme0n1p1 "$ED/by-name/esp"; ln -s ../nvme0n1p6 "$ED/by-name/EFI_system_partition"; ego
chk "ok=1 dev=by-name/EFI_system_partition" '[ "$OUT" = "ok=1 dev=$ED/by-name/EFI_system_partition" ]'

echo "═ by-name 只有 Windows 的 ESP，另一个分区是新布局 ⇒ 按内容找到它"
efresh; esp_win nvme0n1p1; esp_new nvme0n1p5; ln -s ../nvme0n1p1 "$ED/by-name/EFI_system_partition"; ego
chk "ok=1 dev=nvme0n1p5" '[ "$OUT" = "ok=1 dev=$ED/nvme0n1p5" ]'

echo "═ by-name/esp 上的 EFI/gk3boot/gk3boot.efi 是个目录（不是第一级）⇒ 不算，按内容找到真正的那个"
efresh; mkdir -p "$ED/nvme0n1p7/EFI/gk3boot/gk3boot.efi"; esp_new nvme0n1p5; ln -s ../nvme0n1p7 "$ED/by-name/esp"; ego
chk "ok=1 dev=nvme0n1p5" '[ "$OUT" = "ok=1 dev=$ED/nvme0n1p5" ]'

echo "═ by-name/esp 上只有 gk3-android.conf、没有第一级（不匹配 *-android-*.conf）⇒ 内容不符，最后仍退回 by-name/esp"
efresh; mkdir -p "$ED/nvme0n1p5/loader/entries"; printf 'title Android\n' > "$ED/nvme0n1p5/loader/entries/gk3-android.conf"; ln -s ../nvme0n1p5 "$ED/by-name/esp"; ego
chk "ok=1 dev=by-name/esp、日志说按名字退回" '[ "$OUT" = "ok=1 dev=$ED/by-name/esp" ] && grep -q "falling back to $ED/by-name/esp" "$T/log"'

echo "═ 没有 by-name、也没有哪个分区像 ⇒ 挂不上"
efresh; esp_win nvme0n1p1; ego
chk "ok=0" '[ "$OUT" = "ok=0 dev=-" ]'

echo "═ ASan/UBSan 报告"
chk "没有 sanitizer 报告（$B/san.*）" '! ls "$B"/san.* >/dev/null 2>&1'
echo "══ 通过 ${PASS}，失败 ${FAIL}"
[ "$FAIL" = 0 ]
