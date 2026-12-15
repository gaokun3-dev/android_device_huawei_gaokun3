#!/system/bin/sh
# A/B OTA postinstall脚本：ESP上的gk3boot第一级不是这个ROM要的版本时换成vendor里的那一份；尚未迁移的旧布局上另把
# 目标槽的内核同步到ESP，并迁移到两级加载。
#
# gk3boot分两级（gk3boot仓库README.md）：ESP上固定路径的第一级EFI/gk3boot/gk3boot.efi选槽，再从这一槽boot镜像的
# second段加载第二级。第二级随boot镜像由update_engine写进目标槽，本脚本不管它。这个ROM的boot镜像里的第二级要求
# 第一级ABI 2：ESP上的第一级没有标记"gk3boot-stage1 <版本> s1abi=2"时（没有第一级，或是第二级放在ESP版本目录里
# 时期的旧第一级），写入vendor里的那一份。第一级只有这一份、不走A/B：只在缺失或ABI较旧时写，之后的OTA不再改写它。
#
# 两种布局：
#   新布局（安装器装的；外层启动管理器的条目loader/entries/gk3-android.conf指向第一级）：只在需要时换第一级。
#   旧布局（ESP上有<machine-id>-android-<x>.conf直连条目与内核副本）：照旧同步目标槽的内核副本、直连条目与救援条目，
#     再迁移：写第一级与gk3-android.conf，最后把两槽的旧入口条目改为指向第一级。
#     迁移之后的清理（loader.conf里我们的default行、旧条目、ESP副本）由新系统开机完成时的HAL做。
#
# 参数由update_engine传入（system/update_engine/payload_consumer/postinstall_runner_action.cc）：
#   argv[1] = target_slot（0对应_a，1对应_b），argv[2] = 状态fd
# 任何关键步骤失败均返回非0以中止OTA，避免新系统配上不能用的启动文件。
set -u

TARGET_SLOT="${1:-}"
case "$TARGET_SLOT" in
    0) SUFFIX=a; OTHER=b ;;
    1) SUFFIX=b; OTHER=a ;;
    *) echo "postinstall: invalid target slot argument '$TARGET_SLOT'"; exit 1 ;;
esac

# 脚本随新vendor分区挂载于/postinstall，同目录下的解包工具与新boot镜像格式一致；第一级在vendor的boot/gk3boot/。
HERE="$(dirname "$0")"
EXTRACT="$HERE/gaokun3-bootimg-extract"
GK3_SRC="$HERE/../boot/gk3boot"
BOOT_DEV="/dev/block/by-name/boot_$SUFFIX"
ESP_DEV=/dev/block/by-name/esp
MNT=/mnt/gaokun3_ota_esp
ENTDIR="$MNT/loader/entries"
GD="$MNT/EFI/gk3boot"

log()  { echo "postinstall: $*"; }
fail() { log "FAILED: $*"; [ -n "${MOUNTED:-}" ] && { sync; umount "$MNT" 2>/dev/null; }; exit 1; }

log "target slot = _$SUFFIX"

# 定位Android所在的ESP：内容判据为有第一级EFI/gk3boot/gk3boot.efi，或（旧布局）有loader/entries/*-android-*.conf。
# 优先检查by-name候选节点（esp与Windows共用的EFI_system_partition，均已在file_contexts标注），只读挂载按内容确认，
# 以区分独立的Windows ESP；候选均未命中时扫描全部vfat分区（enforcing模式下因domain.te限制通用block_device访问会失败），
# 最终回退至首个存在的命名候选。
android_esp() { [ -f "$1/EFI/gk3boot/gk3boot.efi" ] || ls "$1"/loader/entries/*-android-*.conf >/dev/null 2>&1; }
find_esp() {
    # stdout作为函数返回值（ESP_DEV=$(find_esp)），日志须输出至stderr。
    PROBE=/mnt/gaokun3_esp_probe; mkdir -p "$PROBE" || return 1
    NAMED=""
    for n in esp EFI_system_partition; do
        d=/dev/block/by-name/$n
        [ -e "$d" ] || continue
        [ -n "$NAMED" ] || NAMED=$d
        mount -o ro -t vfat "$d" "$PROBE" 2>/dev/null || continue
        if android_esp "$PROBE"; then
            umount "$PROBE"; echo "$d"; return 0
        fi
        umount "$PROBE"
    done
    log "no by-name candidate (esp / EFI_system_partition) holds the gk3boot first stage or android boot entries; probing all vfat partitions by content (fails under enforcing)" >&2
    for d in /dev/block/nvme*n*p* /dev/block/sd*[0-9] /dev/block/mmcblk*p*; do
        [ -b "$d" ] || continue
        toybox blkid "$d" 2>/dev/null | grep -q 'TYPE="vfat"' || continue
        mount -o ro -t vfat "$d" "$PROBE" 2>/dev/null || continue
        if android_esp "$PROBE"; then
            umount "$PROBE"; log "found the ESP by content: $d" >&2; echo "$d"; return 0
        fi
        umount "$PROBE"
    done
    # 回退策略：按内容未命中时使用首个存在的by-name候选。
    [ -n "$NAMED" ] && { log "content probe found nothing; falling back to $NAMED" >&2; echo "$NAMED"; return 0; }
    return 1
}
ESP_DEV=$(find_esp) || fail "cannot find the ESP: no /dev/block/by-name/esp (PARTLABEL=esp), and no vfat partition holds EFI/gk3boot/gk3boot.efi or loader/entries/*-android-*.conf"

mkdir -p "$MNT" || fail "mkdir $MNT"
mount -t vfat "$ESP_DEV" "$MNT" || fail "cannot mount the ESP"
MOUNTED=1

# BLS条目里第一行"<键> 值"的值（去掉CR与行尾空白）。
entry_value() { sed -n "s/^$2[[:space:]][[:space:]]*//p" "$1" | head -1 | tr -d '\r' | sed 's/[[:space:]]*$//'; }

# 直连条目（严格规则，与boot_control HAL迁移清理时删除的是同一个集合）：文件名<32位小写十六进制>-android-<槽>.conf，
# 且linux行恰为/<同一个machine-id>/android/slot_<同一槽>/Image。名字相同而linux行被用户改过的条目不算。
# $1=条目文件名（不含目录），$2=槽位字母；为直连条目时返回0。
is_direct_entry() {
    _id=${1%-android-"$2".conf}
    [ "$_id" != "$1" ] && [ "${#_id}" -eq 32 ] || return 1
    case "$_id" in *[!0-9a-f]*) return 1 ;; esac
    [ "$(entry_value "$ENTDIR/$1" linux)" = "/$_id/android/slot_$2/Image" ]
}

# 判定布局：有直连条目即旧布局（第一级与gk3-android.conf已存在也算，例如新槽回落到旧ROM后旧HAL把旧条目改了回去）；
# 没有直连条目而第一级存在即新布局。
NDIRECT=0
for sl in a b; do
    for e in "$ENTDIR"/*-android-"$sl".conf; do
        [ -f "$e" ] && is_direct_entry "${e##*/}" "$sl" && NDIRECT=$((NDIRECT + 1))
    done
done
if [ "$NDIRECT" -gt 0 ]; then
    LAYOUT=old
elif [ -f "$GD/gk3boot.efi" ]; then
    LAYOUT=new
else
    fail "the ESP holds neither the gk3boot first stage (EFI/gk3boot/gk3boot.efi) nor direct boot entries; reinstall with the installer"
fi
log "ESP layout: $LAYOUT"

# 第一级是不是本ROM要的（第一级ABI 2）：二进制里有ASCII标记"gk3boot-stage1 <版本> s1abi=2"。第一级里另有第二级的标记
# "gk3boot-second s1abi=2 "（它认第二级用），所以要连同"gk3boot-stage1 "一起认。
s1_abi2() { [ -f "$1" ] && [ "$(head -c 2 "$1")" = MZ ] && LC_ALL=C grep -aqE 'gk3boot-stage1 [A-Za-z0-9._+-]+ s1abi=2' "$1"; }
S1="$GK3_SRC/gk3boot-stage1.efi"
S1_WRITE=0
s1_abi2 "$GD/gk3boot.efi" || S1_WRITE=1
# 要写第一级时先确认vendor里的那一份可用，不在同步内核之后才发现。
if [ "$S1_WRITE" = 1 ]; then
    s1_abi2 "$S1" || fail "boot/gk3boot/gk3boot-stage1.efi in the new vendor is missing or is not a gk3boot first stage of ABI 2 (no 'gk3boot-stage1 <version> s1abi=2' marker)"
fi

# 拷一个文件：<目标>.new → sync → 比对 → 改名；内容已相同时不写。
put_file() {   # $1=源 $2=目标
    cmp -s "$1" "$2" 2>/dev/null && return 0
    if cp "$1" "$2.new" && sync && cmp -s "$1" "$2.new" && mv -f "$2.new" "$2"; then
        log "wrote ${2#"$MNT"/} ($(stat -c%s "$2") bytes, read back OK)"
        return 0
    fi
    rm -f "$2.new"
    return 1
}

# 写一个小文本文件：<目标>.new → sync → 改名；内容已相同时不写。$2为内容。改名之前先sync：vfat不保证先后，改名先于
# 数据到达介质时断电，目标就成了空的或半截的文件（gk3-android.conf如此，旧外层就无法经它启动Android）。
put_text() {   # $1=目标 $2=内容
    [ -f "$1" ] && [ "$(cat "$1"; echo x)" = "${2}x" ] && return 0
    if printf '%s' "$2" > "$1.new" && sync && mv -f "$1.new" "$1"; then return 0; fi
    rm -f "$1.new"
    return 1
}

# ── 旧布局：同步目标槽的ESP副本、直连条目options与救援条目 ──
# 本机原先由systemd-boot经直连条目直接启动内核，postinstall把boot_<slot>解包到ESP上对应槽位的目录（boot分区为源，
# ESP文件为派生副本）。迁移完成、HAL清理之前，直连条目仍是systemd-boot菜单里的后备项，照旧同步。
# 改写条目都是先写.new、sync之后再改名（理由同put_text）：直连条目成了空文件，is_direct_entry就不认它，之后以这一槽为
# 目标的OTA都会中止；救援条目成了空文件，菜单里的救援系统就无法启动。
old_sync() {
    [ -x "$EXTRACT" ] || fail "$EXTRACT is missing or not executable"
    [ -e "$BOOT_DEV" ] || fail "$BOOT_DEV does not exist (are there boot_a/boot_b partitions?)"
    # 从目标槽位的直连条目反推<machine-id>目录，避免与其他systemd-boot系统共用ESP时写错目录：
    # 目标槽的直连条目必须恰好存在一个，否则中止OTA。
    ENTS=""; NENT=0
    for e in "$ENTDIR"/*-android-"$SUFFIX".conf; do
        [ -f "$e" ] || continue
        is_direct_entry "${e##*/}" "$SUFFIX" || continue
        ENTS="$ENTS ${e##*/}"; NENT=$((NENT + 1)); ENT=$e
    done
    [ "$NENT" = 1 ] || fail "found $NENT <machine-id>-android-$SUFFIX.conf direct entries (${ENTS:- none}); exactly one is needed to know where the kernel goes. Remove the extra one with the Live installer (or rename it to .conf.disabled)"
    MID=${ENT##*/}; MID=${MID%%-*}
    [ -d "$MNT/$MID" ] || fail "directory /$MID used by entry ${ENT##*/} does not exist on the ESP"
    DEST="$MNT/$MID/android/slot_$SUFFIX"
    mkdir -p "$DEST" || fail "mkdir $DEST"
    log "entry = ${ENT##*/} -> target directory = $DEST"

    # 清理旧版本部署在ESP上的recovery（单独的recovery-ramdisk.img与<MID>-recovery-<槽>.conf，调试用，默认未开启）：
    # recovery已放进boot镜像。在空间检查前删除目标槽的旧recovery条目及所有不再被启动项引用的recovery-ramdisk.img；
    # 另一槽的条目及其引用的文件保留至该槽下次更新，不触碰Image/ramdisk.img/gaokun3.dtb，确保回滚不受影响。
    REC_ENT_T="$ENTDIR/$MID-recovery-$SUFFIX.conf"
    [ -f "$REC_ENT_T" ] && rm -f "$REC_ENT_T" && log "recovery is in the boot image now; removed the old ${REC_ENT_T##*/}"
    for sl in a b; do
        r="$MNT/$MID/android/slot_$sl/recovery-ramdisk.img"
        [ -f "$r" ] || continue
        if grep -qs "slot_$sl/recovery-ramdisk.img" "$ENTDIR"/*.conf; then
            log "recovery-ramdisk.img in slot_$sl is still used by an entry; keeping it"
        else
            rm -f "$r" && log "recovery is in the boot image now; removed the unused recovery-ramdisk.img in slot_$sl"
        fi
    done

    # 写入前校验ESP剩余空间（300MiB ESP还需容纳约73MiB的固件Persisted_Capsules.bin），空间不足则立即中止，
    # 避免写出截断的内核镜像。目标槽将被覆盖的旧文件计入可用空间。
    avail_kb=$(df -k "$MNT" | tail -1 | awk '{print $4}')
    for f in Image ramdisk.img gaokun3.dtb; do
        [ -f "$DEST/$f" ] && avail_kb=$((avail_kb + $(stat -c%s "$DEST/$f") / 1024))
    done
    log "about ${avail_kb} KB available (counting the files that get overwritten)"
    # zboot内核(约16MB)+ramdisk(含recovery，约29MB)+dtb(0.2MB)约45MB，按56MiB预留
    # （与安装器的GK3W_ESP_OTA_NEED_KIB相同，installer/backend/src/esp.h）；
    # 再加要写的第一级与64 KiB余量（gk3-android.conf与改写的条目只有几百字节）。
    need_kb=$((57344 + 64))
    [ "$S1_WRITE" = 1 ] && need_kb=$((need_kb + $(stat -c%s "$S1") / 1024 + 1))
    [ "$avail_kb" -gt "$need_kb" ] || \
        fail "not enough space on the ESP (about $((need_kb / 1024)) MB needed); remove *.bak-* under <ESP>/$MID/android/ and retry"

    # 解包工具内部采用临时文件原子替换，并逐段校验长度。输出中的first_stage_ramdisk=yes表示recovery放在boot里
    # （ramdisk带first_stage_ramdisk/，判据与gk3boot相同），直连条目正常启动须带androidboot.force_normal_boot=1。
    XOUT=$("$EXTRACT" "$BOOT_DEV" "$DEST"); XRC=$?
    printf '%s\n' "$XOUT"
    [ "$XRC" = 0 ] || fail "unpacking $BOOT_DEV failed"
    FNB=0
    case "$XOUT" in *first_stage_ramdisk=yes*) FNB=1 ;; esac

    # 将boot.img中的cmdline同步至目标槽直连条目的options行，保证BOARD_KERNEL_CMDLINE变更随OTA生效。
    # 采用临时文件原子替换；若cmdline.txt缺失或为空则保留原options。
    if [ -s "$DEST/cmdline.txt" ] && [ -f "$ENT" ]; then
        NEWCMD=$(tr -d '\r\n' < "$DEST/cmdline.txt")
        case " $NEWCMD " in
            *" androidboot.slot_suffix="*) ;;                       # 避免重复添加slot_suffix
            *) NEWCMD="$NEWCMD androidboot.slot_suffix=_$SUFFIX" ;;
        esac
        # 直连条目不经过gk3boot，由条目自身携带正常启动参数（与gk3boot、gk3-fastbootd、安装器相同）
        if [ "$FNB" = 1 ]; then
            case " $NEWCMD " in
                *" androidboot.force_normal_boot="*) ;;
                *) NEWCMD="$NEWCMD androidboot.force_normal_boot=1" ;;
            esac
        fi
        if awk -v cmd="$NEWCMD" '/^options[[:space:]]/ { print "options    " cmd; next } { print }'            "$ENT" > "$ENT.new" && grep -q "^options " "$ENT.new" &&
           sync && mv -f "$ENT.new" "$ENT"; then
            log "entry options synced with the boot.img cmdline ($(wc -c < "$DEST/cmdline.txt") bytes)"
        else
            rm -f "$ENT.new"
            log "WARNING: could not sync the entry options; keeping the old entry (the kernel still boots, cmdline changes do not take effect)"
        fi
    else
        log "WARNING: no cmdline.txt or no $ENT; entry options not updated"
    fi

    # 同步旧版安装器创建的救援条目options（<MID>-rescue.conf复用slot_a内核，<MID>-rescue-b.conf复用slot_b内核）：
    # 去除androidboot.*、init=*、firmware_class.path=*，追加loglevel=3 panic=10 gk3.squash=/gaokun3/rescue.squashfs
    # （与tests/postinstall/run.sh校验规则一致）。
    # 仅处理linux行指向本槽Image且含gk3.squash=/gaokun3/rescue.squashfs的条目；若目标为b槽且缺少rescue-b条目则自动派生，
    # 同时将旧标题"(runs from RAM)"修正为"(slot <槽> kernel)"。本节失败仅记日志，不中止OTA。
    rescue_cmdline() {   # $1=Android cmdline
        _rk=""
        set -f
        for _t in $1; do
            case "$_t" in androidboot.*|init=*|firmware_class.path=*) ;; *) _rk="$_rk$_t " ;; esac
        done
        set +f
        echo "${_rk}loglevel=3 panic=10 gk3.squash=/gaokun3/rescue.squashfs"
    }
    rescue_ours() {   # $1=条目路径 $2=槽位字母；匹配安装器生成且复用该槽内核的救援条目时返回0
        [ "$(entry_value "$1" linux)" = "/$MID/android/slot_$2/Image" ] || return 1
        grep -qE '^options[[:space:]].*gk3\.squash=/gaokun3/rescue\.squashfs([[:space:]]|$)' "$1"
    }
    RESC_OLD_TITLE="gaokun3 rescue (runs from RAM)"
    RA="$ENTDIR/$MID-rescue.conf"; RB="$ENTDIR/$MID-rescue-b.conf"
    if [ -s "$DEST/cmdline.txt" ] && [ -f "$RA" ]; then
        RCMD=$(rescue_cmdline "$(tr -d '\r\n' < "$DEST/cmdline.txt")")
        if [ "$SUFFIX" = b ] && [ ! -e "$RB" ] && rescue_ours "$RA" a; then
            if sed -e "s|^title .*|title      gaokun3 rescue (slot b kernel)|" -e "s|^version .*|version    gaokun3-rescue-b|" \
                   -e "s|^sort-key .*|sort-key   linux2|" -e "s|^\(linux[[:space:]].*\)/android/slot_a/|\1/android/slot_b/|" \
                   -e "s|^\(devicetree[[:space:]].*\)/android/slot_a/|\1/android/slot_b/|" "$RA" > "$RB.new" &&
               grep -q "^linux .*/android/slot_b/Image" "$RB.new" && sync && mv -f "$RB.new" "$RB"; then
                log "rescue entry: derived ${RB##*/} (slot_b kernel) from ${RA##*/}"
            else
                rm -f "$RB.new"; log "WARNING: could not derive ${RB##*/} (the rescue system still starts from ${RA##*/})"
            fi
        fi
        for e in "$ENTDIR/$MID"-rescue*.conf; do
            [ -f "$e" ] || continue
            rescue_ours "$e" "$SUFFIX" || continue
            if awk -v cmd="$RCMD" -v old="$RESC_OLD_TITLE" -v sl="$SUFFIX" '
                   /^options[[:space:]]/ { print "options    " cmd; next }
                   /^title[[:space:]]/ { t = $0; sub(/^title[[:space:]]+/, "", t); if (t == old) { print "title      gaokun3 rescue (slot " sl " kernel)"; next } }
                   { print }' "$e" > "$e.new" && grep -q "^options " "$e.new"; then
                if cmp -s "$e.new" "$e"; then rm -f "$e.new"
                elif sync && mv -f "$e.new" "$e"; then log "rescue entry ${e##*/}: options synced with the boot.img cmdline (installer rules)"
                else rm -f "$e.new"; log "WARNING: could not sync the options of rescue entry ${e##*/} (it keeps working with the old cmdline)"; fi
            else
                rm -f "$e.new"; log "WARNING: could not sync the options of rescue entry ${e##*/} (it keeps working with the old cmdline)"
            fi
        done
    fi
}

# ── 第一级（缺失或不是ABI 2时写）──
stage1() {
    if [ "$S1_WRITE" = 0 ]; then
        log "first stage EFI/gk3boot/gk3boot.efi is already of ABI 2; leaving it"
        return 0
    fi
    if [ "$LAYOUT" = new ]; then
        avail_kb=$(df -k "$MNT" | tail -1 | awk '{print $4}')
        [ -f "$GD/gk3boot.efi" ] && avail_kb=$((avail_kb + $(stat -c%s "$GD/gk3boot.efi") / 1024))
        need_kb=$(($(stat -c%s "$S1") / 1024 + 64))
        [ "$avail_kb" -gt "$need_kb" ] || fail "not enough space on the ESP for the gk3boot first stage (${need_kb} KB needed, ${avail_kb} KB free)"
    fi
    mkdir -p "$GD" || fail "mkdir EFI/gk3boot"
    if [ -f "$GD/gk3boot.efi" ]; then
        log "first stage EFI/gk3boot/gk3boot.efi is not of ABI 2 (it cannot load the second stage from the boot image); replacing it"
    fi
    put_file "$S1" "$GD/gk3boot.efi" || fail "writing the first stage EFI/gk3boot/gk3boot.efi failed"
}

# ── 旧布局：gk3-android.conf（不存在或不能经第一级启动Android时写）──
ANDROID_ENTRY='title      Android
sort-key   0gk3
efi        /EFI/gk3boot/gk3boot.efi
'
# 条目能经第一级启动Android（判定同HAL的AndroidEntryUsable，各条的理由见那里；HAL据此才做迁移清理）：文件里没有NUL；
# 以LF分行、去掉行尾的一个CR之后行内没有CR；各行去掉首尾的空格与Tab，空行、#开头的行与没有值的行不算，其余的不得整行
# 加双引号，键是第一个空格或Tab之前的部分。要有title行、至少一个efi行，每个efi行都指向/EFI/gk3boot/gk3boot.efi
# （反斜杠按斜杠算、不分大小写），没有linux、uki、devicetree、initrd行，architecture行都是aa64（不分大小写）。
android_entry_ok() {   # $1=条目文件
    LC_ALL=C od -An -c "$1" | grep -qF '\0' && return 1
    LC_ALL=C awk '{ sub(/\r$/, "") }
        /\r/ { bad = 1 }
        { sub(/^[ \t]+/, ""); sub(/[ \t]+$/, "") }
        /^#/ || !/[ \t]/ { next }
        /^"/ && /"$/ { bad = 1 }
        { k = $0; sub(/[ \t].*/, "", k); v = $0; sub(/^[^ \t]*[ \t]+/, "", v) }
        k == "title" { t = 1 }
        k == "efi" { gsub(/\\/, "/", v); if (tolower(v) != "/efi/gk3boot/gk3boot.efi") bad = 1; n++ }
        k == "linux" || k == "uki" || k == "devicetree" || k == "initrd" { bad = 1 }
        k == "architecture" && tolower(v) != "aa64" { bad = 1 }
        END { exit !(t && n && !bad) }' "$1"
}
old_entry() {
    if [ -f "$ENTDIR/gk3-android.conf" ] && android_entry_ok "$ENTDIR/gk3-android.conf"; then
        log "loader/entries/gk3-android.conf is already there; leaving it"
    else
        # 已有但不能经第一级启动（空的、写到一半断电留下的、被改过的）：重写。留着它，HAL就一直不做迁移清理
        [ -f "$ENTDIR/gk3-android.conf" ] &&
            log "WARNING: loader/entries/gk3-android.conf would not boot Android through the first stage; rewriting it"
        put_text "$ENTDIR/gk3-android.conf" "$ANDROID_ENTRY" || fail "writing loader/entries/gk3-android.conf failed"
        log "wrote loader/entries/gk3-android.conf"
    fi
}

# ── 旧布局：改写目标槽的旧入口条目（必须在第一级与gk3-android.conf都写好之后）──
# 有旧入口条目gk3boot-android-<x>.conf或gk3boot-android-<x>+N[-M].conf时，以不带计数的那份为原件（没有就取任一份），
# 只把efi行换成第一级、删去version行，其余各行（title、sort-key、options）逐字节保留，写成不带计数的
# gk3boot-android-<x>.conf，再删除该槽其余带计数的文件名与.staged。options里的gk3.hint、gk3.dispatch第一级与第二级照样认。
# 去掉计数：用完计数的条目systemd-boot会排到最后，default改为命中直连条目，第一级就不运行了；新HAL也不再祝福条目。
# 目标槽没有旧入口条目时（persist.vendor.gaokun3.gk3boot=off，或旧ROM从未部署过gk3boot）新建，否则这次OTA之后
# systemd-boot仍按default经直连条目启动旧槽，更新被静默撤销。
# 只改目标槽：update_engine切槽（旧ROM的HAL把loader.conf的default改成目标槽）之前，default命中的是当前槽的旧入口条目。
# 当前槽的boot镜像没有second段，改指第一级的话，这次OTA中断、失败或不切槽时第一级会拒绝它；留着它，旧ROM照常启动。
# 当前槽的旧入口条目、gk3prev与gk3boot-tools.conf不动，迁移清理时由HAL删除。
old_rewrite() {
    for _x in "$SUFFIX"; do
        _base="$ENTDIR/gk3boot-android-$_x.conf"
        _orig=""
        if [ -f "$_base" ]; then
            _orig=$_base
        else
            for _e in "$ENTDIR/gk3boot-android-$_x"+*.conf; do
                [ -f "$_e" ] && { _orig=$_e; break; }
            done
        fi
        if [ -n "$_orig" ]; then
            awk 'BEGIN { done = 0 }
                 /^efi[[:space:]]/ && !done { print "efi        /EFI/gk3boot/gk3boot.efi"; done = 1; next }
                 /^version[[:space:]]/ { next }
                 { print }
                 END { if (!done) print "efi        /EFI/gk3boot/gk3boot.efi" }' "$_orig" > "$_base.new" ||
                { rm -f "$_base.new"; fail "rewriting ${_orig##*/} failed"; }
        else
            printf 'title      Android\nsort-key   0gk3\nefi        /EFI/gk3boot/gk3boot.efi\noptions    gk3.observe=0 gk3.hint=%s gk3.dispatch=1\n' \
                "$_x" > "$_base.new" || { rm -f "$_base.new"; fail "creating ${_base##*/} failed"; }
        fi
        if cmp -s "$_base.new" "$_base"; then
            rm -f "$_base.new"
        else
            { sync && mv -f "$_base.new" "$_base"; } || { rm -f "$_base.new"; fail "writing ${_base##*/} failed"; }
            if [ -n "$_orig" ]; then log "old entry ${_orig##*/} -> ${_base##*/} (efi points to the first stage; boot counter and version line removed)"
            else log "created ${_base##*/} (efi points to the first stage)"; fi
        fi
        for _e in "$ENTDIR/gk3boot-android-$_x"+*.conf "$ENTDIR/gk3boot-android-$_x.conf.staged"; do
            [ -f "$_e" ] || continue
            rm -f "$_e" || fail "removing ${_e##*/} failed"
        done
    done
}

if [ "$LAYOUT" = old ]; then
    old_sync
    stage1
    old_entry
    old_rewrite
    log "migrated to the two-stage gk3boot: the old entry of _$SUFFIX points to the first stage; the HAL cleans up the old layout once the new system finishes booting"
else
    stage1
fi

sync
umount "$MNT" || log "WARNING: umount failed (data already synced)"
log "done: the boot files for slot _$SUFFIX are in place"
exit 0
