# 统一启动入口与执行端预置目录（`prebuilt-gk3boot/`）

统一启动入口（第一级`gk3boot-stage1.efi`与嵌有fastboot执行端的第二级`gk3boot.efi`）由[gk3boot仓库](https://github.com/gaokun3-dev/gk3boot)维护，完整设计与实现规范见该仓库在`gk3boot.lock`所钉版本的tag下的README（`https://github.com/gaokun3-dev/gk3boot/blob/v<version>/README.md`）；`main`分支上的README可能落后于钉住的版本，不以它为准。本目录只纳入本说明与钉住版本的`gk3boot.lock`，二进制文件由`.gitignore`忽略。

## 目录结构与文件要求

```text
gk3boot.lock        钉住的发布版本、其tag所指的提交，以及二进制文件的sha256（纳入版本控制）
gk3boot-stage1.efi  第一级，aarch64 UEFI PE镜像，来自该版本的release
gk3boot.efi         第二级，aarch64 UEFI PE镜像，嵌有执行端initramfs，来自该版本的release
version             单行文本：版本串（规则见下）
commit              该版本构建所用的提交，来自release，用于核对（不打包）
```

- **打包方式**：
  - 第二级：[`BoardConfig.mk`](../BoardConfig.mk)设`TARGET_BOOTLOADER_IS_2ND := true`，[`device.mk`](../device.mk)把`gk3boot.efi`复制为`$(PRODUCT_OUT)/2ndbootloader`，构建系统用`mkbootimg --second`把它放进boot镜像的second段（boot镜像按recovery的规则构建时同样），target-files里另有`BOOT/second`（recovery放在boot里时只有这一份）。
  - 第一级：安装至`/vendor/boot/gk3boot/gk3boot-stage1.efi`，供OTA的postinstall写到ESP；它同时是构建系统要的bootloader镜像（`BOARD_PREBUILT_BOOTLOADER`，`TARGET_BOOTLOADER_IS_2ND`只在`TARGET_NO_BOOTLOADER`不为true时生效）。它只进target-files的`IMAGES/bootloader`，不会被写进任何分区。
  - boot镜像离不开第二级：`gk3boot.efi`、`gk3boot-stage1.efi`、`version`缺一个就停止构建；`version`与`gk3boot.lock`不一致、`gk3boot.efi`没有第二级的标记`gk3boot-second s1abi=2 `或`androidboot.force_normal_boot`、`gk3boot-stage1.efi`没有第一级的标记`gk3boot-stage1 <版本> s1abi=2`时同样停止构建。
  - 构建系统只管boot镜像对`2ndbootloader`的依赖：换了`gk3boot.efi`，boot镜像会重新生成。
- **版本串约束（`version`）**：
  - 规则与libgk3core的`gk3_s2_ver_ok`（gk3boot仓库`core/src/s1.c`）相同：1–63个字符，仅限`[A-Za-z0-9._+-]`，不能是`.`或`..`。
  - `version`内容必须与`gk3boot.efi`内部嵌入的版本串（`gk3boot-<version>`）完全一致，准备脚本（`vendor/gaokun3-patches/scripts/prepare-tree.sh`）在准备源码树时提取二进制中的字符串进行比对。ROM本身不读这个文件：HAL按第二级经cmdline交来的`ro.boot.bootloader`导出版本。

## 获取与更新

```sh
python3 vendor/gaokun3-patches/scripts/fetch-gk3boot.py <本目录>           # 按gk3boot.lock下载并校验，写入version
python3 vendor/gaokun3-patches/scripts/fetch-gk3boot.py --check <本目录>   # 只核对本目录现有的文件
```

在源码树根目录运行，脚本取自crdroid-patches仓库（`vendor/gaokun3-patches`）。脚本还核对`gk3boot.lock`的`commit`与源码树的local manifest（`.repo/local_manifests/local_manifest_gaokun3.xml`，取自gaokun-android的[`manifests/local_manifest_gaokun3.xml`](https://github.com/gaokun3-dev/gaokun-android/blob/dev/manifests/local_manifest_gaokun3.xml)）中`bootable/gk3boot`的`revision`、release中的`commit`三者相同：ROM中的`libgk3core`由该检出按源码编译，须与`gk3boot.efi`出自同一提交。

更新到gk3boot的新版本时：

1. 在gk3boot仓库推送tag `vX.Y.Z`，等待CI发布release（附带`commit`与`SHA256SUMS`）；
2. 在本仓库中将`gk3boot.lock`的`version`、`commit`（该tag所指的提交）与`gk3boot.efi`、`gk3boot-stage1.efi`的sha256改为新版本的值（第二级嵌有执行端之后，不再列`fastboot.img`）；
3. 在gaokun-android中把local manifest里`bootable/gk3boot`的`revision`改为同一提交，并把`device/huawei/gaokun3`的`revision`改为包含新`gk3boot.lock`的本仓库提交；新版本的release增加了文件时（如0.4.0起的`gk3boot-stage1.efi`），`vendor/gaokun3-patches`的`revision`也须改为能下载并校验它的crdroid-patches提交，旧的`fetch-gk3boot.py`会略过不认识的项，到构建时才因缺少文件停止；
4. 在构建机的源码树中更新local manifest并`repo sync`，再运行`bash vendor/gaokun3-patches/scripts/prepare-tree.sh .`。

安装器以submodule `installer/backend/third_party/gk3boot`引用gk3boot仓库，与这里分开更新。

## ESP上的布局与部署

详见上述README（钉住版本的tag下）的§2（ESP布局）、§4（第一级）与§7（Android侧集成）：

- 外层（Visor或systemd-boot）只启动一个Android条目`loader/entries/gk3-android.conf`，它指向第一级`EFI/gk3boot/gk3boot.efi`（即本目录的`gk3boot-stage1.efi`）。
- 第一级选槽，从这一槽boot镜像的second段加载第二级；second段里没有可用第二级的boot镜像，第一级把这一槽标为不可启动。ESP上没有版本目录。
- OTA时[`gaokun3-ota-postinstall.sh`](../bin/gaokun3-ota-postinstall.sh)只在ESP上的第一级缺失或不是第一级ABI 2时，写入`/vendor/boot/gk3boot/gk3boot-stage1.efi`；从0.3.0布局迁移时另写`gk3-android.conf`，并把旧入口条目改写为指向第一级。
- `boot_control` HAL（[`Gk3Boot.cpp`](../boot_control/Gk3Boot.cpp)）在开机完成时清零GK3记录的boot_streak、导出事件，经第一级启动时完成迁移后的清理。

原先按属性`persist.vendor.gaokun3.gk3boot`（`off`、`observe`、`action`）选择部署方式的做法已删除；观察模式只保留为条目选项`gk3.observe=1`，供调试使用。回滚到旧ROM（1.0.0及其候选版本）时这个属性须为`action`或`observe`，所以本ROM开机时把`off`与空值改回`action`（见[`android.hardware.boot-service.gaokun3.rc`](../boot_control/android.hardware.boot-service.gaokun3.rc)）。
