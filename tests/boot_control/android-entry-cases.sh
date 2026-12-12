# gk3-android.conf 能否经第一级启动 Android 的判定用例，由 tests/boot_control/run.sh（HAL 的 AndroidEntryUsable，M3b）与
# tests/postinstall/run.sh（postinstall 的 android_entry_ok，O6b）共用：两边对同一组用例期望相同，判定因此一致。
#
#   entry_cases <目录>：在目录里写 <名字>.conf，每个用例打印一行"<名字> <1|0> <说明>"（1 = 能经第一级启动）
#
# 期望值按两个外层读条目与启动条目的方式定，两个都会经第一级启动 Android 的才是 1：systemd-boot 257（src/boot/boot.c 的
# 条目解析与 image_start，src/boot/efi-string.c 的 line_get_key_value，src/boot/devicetree.c）与 Visor（src/config/config_bls.c、
# config_util.c 的 trim，src/boot/linux_boot.c、linux_dtb.c），第二级的交接见 gk3boot 的 efi/boot/handoff.c。
entry_cases() {
    local d=$1
    _ec() { printf "$3" > "$d/$1.conf"; printf '%s %s %s\n' "$1" "$2" "$4"; }
    _ec canonical 1 'title      Android\nsort-key   0gk3\nefi        /EFI/gk3boot/gk3boot.efi\n' "安装器写的正文"
    _ec backslash 1 'title      Android\nsort-key   0gk3\nefi        \\EFI\\GK3BOOT\\GK3BOOT.EFI\n' "反斜杠、大写"
    _ec crlf 1 'title      Android (mine)\r\nefi        \\EFI\\GK3BOOT\\GK3BOOT.EFI\r\n' "CRLF"
    _ec crlf-cut 1 'title Android\r\nefi /EFI/gk3boot/gk3boot.efi\r' "CRLF、最后少了 LF"
    _ec no-lf 1 'title Android\nefi /EFI/gk3boot/gk3boot.efi' "最后一行没有换行"
    _ec blanks 1 ' \t title\tAndroid \n\t efi \t/EFI/gk3boot/gk3boot.efi\t \n' "行首行尾的空格与 Tab、Tab 分隔"
    _ec efi-twice 1 'title Android\nefi /EFI/gk3boot/gk3boot.efi\nefi \\EFI\\gk3boot\\gk3boot.efi\n' "两个 efi 行都指向第一级"
    _ec efi-novalue 1 'title Android\nefi   \nefi /EFI/gk3boot/gk3boot.efi\n' "只有键的 efi 行（外层不读）"
    _ec dt-novalue 1 'title Android\nefi /EFI/gk3boot/gk3boot.efi\ndevicetree \t\n' "只有键的 devicetree 行（外层不读）"
    _ec comment 1 'title Android\n# efi /EFI/gk3boot/0.3.0/gk3boot.efi\n  #linux /x/Image\nefi /EFI/gk3boot/gk3boot.efi\n' "注释掉的 efi、linux 行"
    _ec arch-aa64 1 'title Android\narchitecture AA64\nefi /EFI/gk3boot/gk3boot.efi\n' "architecture AA64"
    _ec other-keys 1 'title Android (mine)\nefi /EFI/gk3boot/gk3boot.efi\noptions gk3.observe=1\nEFI /EFI/gk3boot/0.3.0/gk3boot.efi\nefi-x /y\n' "options、大写的 EFI 与 efi-x（外层不认这两个键）"
    _ec empty 0 '' "空文件"
    _ec partial 0 'title      Android\nsort-key   0gk3\nef' "写到一半断电"
    _ec cut-path 0 'title      Android\nsort-key   0gk3\nefi        /EFI/gk3boot/gk3bo' "efi 行写到一半"
    _ec no-efi 0 'title      Android\nsort-key   0gk3\n' "没有 efi 行"
    _ec other 0 'title      Android\nefi        /EFI/gk3boot/0.3.0/gk3boot.efi\n' "efi 行指向别处"
    _ec no-title 0 'sort-key   0gk3\nefi        /EFI/gk3boot/gk3boot.efi\n' "没有 title（Visor 丢弃）"
    _ec efi-last-other 0 'title Android\nefi /EFI/gk3boot/gk3boot.efi\nefi /EFI/gk3boot/0.3.0/gk3boot.efi\n' "后一个 efi 行指向别处（systemd-boot 用最后一个）"
    _ec efi-first-other 0 'title Android\nefi /EFI/gk3boot/0.3.0/gk3boot.efi\nefi /EFI/gk3boot/gk3boot.efi\n' "前一个 efi 行指向别处（Visor 用第一个）"
    _ec linux-after 0 'title Android\nefi /EFI/gk3boot/gk3boot.efi\nlinux /EFI/gk3boot/0.3.0/gk3boot.efi\n' "efi 行之后有 linux 行（systemd-boot 改按 linux 行加载）"
    _ec linux-before 0 'title Android\nlinux /x/Image\nefi /EFI/gk3boot/gk3boot.efi\n' "efi 行之前有 linux 行（Visor 只用 linux 行）"
    _ec uki 0 'title Android\nuki /EFI/Linux/other.efi\nefi /EFI/gk3boot/gk3boot.efi\n' "有 uki 行（Visor 当作 efi 行）"
    _ec devicetree 0 'title      Android\nsort-key   0gk3\nefi        /EFI/gk3boot/gk3boot.efi\ndevicetree /dtbs/missing.dtb\n' "有 devicetree 行（两个外层装不上 DTB 时都不启动条目）"
    _ec initrd 0 'title Android\nefi /EFI/gk3boot/gk3boot.efi\ninitrd /EFI/gk3boot/initrd.img\n' "有 initrd 行（Visor 读得到时装上 LoadFile2，第二级不交接）"
    _ec arch-x64 0 'title Android\nefi /EFI/gk3boot/gk3boot.efi\narchitecture x64\n' "architecture x64（两个外层都丢弃）"
    _ec quoted-path 0 'title Android\nefi "/EFI/gk3boot/gk3boot.efi"\n' "路径加了引号（Visor 不去引号）"
    _ec quoted-line 0 'title Android\n"efi /EFI/gk3boot/0.3.0/gk3boot.efi"\nefi /EFI/gk3boot/gk3boot.efi\n' "整行加了双引号（Visor 去掉之后照常读）"
    _ec efi-cr 0 'title Android\nefi\r/EFI/gk3boot/gk3boot.efi\n' "efi 之后紧跟 CR（两个外层都读不出 efi 行）"
    _ec efi-vt 0 'title Android\nefi\v/EFI/gk3boot/gk3boot.efi\n' "efi 之后紧跟 VT"
    _ec cr-inside 0 'title Android\nefi /EFI/gk3boot/gk3boot.efi\ntitle X\refi /EFI/gk3boot/0.3.0/gk3boot.efi\n' "行内的 CR 之后另有 efi 行（systemd-boot 当作换行）"
    _ec cr-only 0 'title Android\rsort-key 0gk3\refi /EFI/gk3boot/gk3boot.efi\r' "只用 CR 换行（Visor 只读到 title）"
    _ec nul 0 'title Android\n\000\nefi /EFI/gk3boot/gk3boot.efi\n' "efi 行之前有 NUL（外层读到 NUL 就停下）"
    _ec vt-lead 0 'title Android\n\vefi /EFI/gk3boot/gk3boot.efi\n' "行首是 VT（外层只去掉空格与 Tab）"
    _ec ff-trail 0 'title Android\nefi /EFI/gk3boot/gk3boot.efi\f\n' "路径之后是 FF"
    _ec double-slash 0 'title Android\nefi //EFI//gk3boot//gk3boot.efi\n' "连续的斜杠（Visor 不合并）"
}
