#!/bin/bash
# 造一个假 ESP + 假 vendor，把 gaokun3-ota-postinstall.sh 换掉路径后用指定的 shell（mksh / dash / ksh）跑。
#   harness.sh <shell> <场景目录> [目标槽 0|1]
# 场景目录里：esp/（初始 ESP 内容）、vendor/（boot/gk3boot/…，可无）、urandom（/dev/urandom 读出的字节，可无；
# 内容为 none 时 /dev/urandom 不存在，脚本改用时间与 $RANDOM 生成登记文件的 id）。
# 环境变量：GK3_PI_CMDLINE / GK3_PI_FIRST_STAGE（解包器的输出）、FREE_KB（df 报的剩余空间）、
#           GK3_PI_FAIL_CP=<后缀>（目标以它结尾的 cp 失败）、GK3_PI_FAIL_MV=<后缀>（目标以它结尾的 mv 失败）。
# sync 与 mv 的调用顺序记在 $GK3_PI_WORK/run/ops.log（格式见 sync 桩）。
set -u
SH=$1; SC=$2; SLOT=${3:-1}
W=${GK3_PI_WORK:?}
DT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)        # device/huawei/gaokun3
R=$W/run; rm -rf "$R"; mkdir -p "$R/bin" "$R/stub" "$R/dev" "$R/mnt"
cp -R "$SC/esp" "$R/esp"
mkdir -p "$R/boot"; [ -d "$SC/vendor/boot" ] && cp -R "$SC/vendor/boot/." "$R/boot/"
# 假块设备：存在即可
touch "$R/dev/esp" "$R/dev/boot_a" "$R/dev/boot_b"
if [ ! -f "$SC/urandom" ]; then printf '\001\043\105\147\211\253\315\357' > "$R/dev/urandom"
elif [ "$(cat "$SC/urandom")" != none ]; then cp "$SC/urandom" "$R/dev/urandom"; fi
sed -e "s#/dev/block/by-name/#$R/dev/#g" \
    -e "s#/dev/urandom#$R/dev/urandom#g" \
    -e "s#/mnt/gaokun3_ota_esp#$R/esp#g" \
    -e "s#/mnt/gaokun3_esp_probe#$R/mnt/probe#g" \
    "$DT/bin/gaokun3-ota-postinstall.sh" > "$R/bin/gaokun3-ota-postinstall.sh"
# GK3_PI_CMDLINE：解包器"解出来"的 cmdline.txt（默认 console=tty0 foo=bar；救援条目的 R 组要带 androidboot.* 的）
printf '%s' "${GK3_PI_CMDLINE:-console=tty0 foo=bar}" > "$R/cmdline.src"
cat > "$R/bin/gaokun3-bootimg-extract" <<EOF
#!/bin/sh
d=\$2; printf 'IMAGE' > "\$d/Image"; printf 'RD' > "\$d/ramdisk.img"; printf 'DTB' > "\$d/gaokun3.dtb"
cat "$R/cmdline.src" > "\$d/cmdline.txt"
echo "first_stage_ramdisk=${GK3_PI_FIRST_STAGE:-no}"
EOF
chmod +x "$R/bin/gaokun3-bootimg-extract"
# 桩：mount 只在 -o ro 探测时"成功"并把探测挂载点链到假 ESP；真挂载是 no-op（MNT 已经是假 ESP）
cat > "$R/stub/mount" <<EOF
#!/bin/sh
for a in "\$@"; do last=\$a; done
case "\$last" in */mnt/probe) rm -rf "\$last"; ln -s "$R/esp" "\$last" ;; esac
exit 0
EOF
cat > "$R/stub/umount" <<EOF
#!/bin/sh
case "\$1" in */mnt/probe) rm -f "\$1"; mkdir -p "\$1" ;; esac
exit 0
EOF
FREE=${FREE_KB:-200000}
cat > "$R/stub/df" <<EOF
#!/bin/sh
echo "Filesystem 1K-blocks Used Available Use% Mounted"
echo "fake 300000 1 $FREE 1% /x"
EOF
cat > "$R/stub/stat" <<'EOF'
#!/bin/sh
# 只实现 stat -c%s FILE
f=$2; wc -c < "$f" | tr -d ' '
EOF
cat > "$R/stub/toybox" <<'EOF'
#!/bin/sh
exit 1
EOF
# 操作记录 $R/ops.log（run.sh 的 synced 据此检查改名之前已 sync）：sync 桩记一行 sync，再把当时 ESP 上的每个 *.new 记成
# "new <路径> <cksum>"；mv 桩记 "mv <源> <目标> <源的 cksum>"。路径相对 ESP。
cat > "$R/stub/sync" <<EOF
#!/bin/sh
echo sync >> "$R/ops.log"
find "$R/esp" -name '*.new' -type f | LC_ALL=C sort | while read -r f; do echo "new \${f#$R/esp/} \$(cksum < "\$f")"; done >> "$R/ops.log"
exit 0
EOF
# GK3_PI_FAIL_CP=<后缀>：目标以它结尾的 cp 失败（模拟 ESP 写满 / 介质出错），别的照常交给真 cp
if [ -n "${GK3_PI_FAIL_CP:-}" ]; then
    REALCP=$(command -v cp)
    cat > "$R/stub/cp" <<EOF
#!/bin/sh
for a in "\$@"; do last=\$a; done
case "\$last" in *"$GK3_PI_FAIL_CP") echo "cp: \$last: No space left on device" >&2; exit 1 ;; esac
exec "$REALCP" "\$@"
EOF
fi
# mv 桩：记进 ops.log 之后交给真 mv；GK3_PI_FAIL_MV=<后缀>：目标以它结尾的 mv 失败（改名时出错）
REALMV=$(command -v mv)
FAILMV=""
[ -n "${GK3_PI_FAIL_MV:-}" ] &&
    FAILMV="case \"\$dst\" in *\"$GK3_PI_FAIL_MV\") echo \"mv: \$dst: Input/output error\" >&2; exit 1 ;; esac"
cat > "$R/stub/mv" <<EOF
#!/bin/sh
for a in "\$@"; do src=\$dst; dst=\$a; done
echo "mv \${src#$R/esp/} \${dst#$R/esp/} \$([ -f "\$src" ] && cksum < "\$src")" >> "$R/ops.log"
$FAILMV
exec "$REALMV" "\$@"
EOF
chmod +x "$R/stub/"*
PATH="$R/stub:$PATH" "$SH" "$R/bin/gaokun3-ota-postinstall.sh" "$SLOT" 3>&1
echo "RC=$?"
echo "── ESP 之后："
(cd "$R/esp" && find . -type f -o -type l | LC_ALL=C sort)
