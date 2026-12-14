# 统一启动入口与执行端预置目录（`prebuilt-gk3boot/`）

统一启动入口（第一级`gk3boot-stage1.efi`与第二级`gk3boot.efi`）与fastboot执行端（`fastboot.img`）由[gk3boot仓库](https://github.com/gaokun3-dev/gk3boot)维护，完整设计与实现规范见该仓库在`gk3boot.lock`所钉版本的tag下的README（`https://github.com/gaokun3-dev/gk3boot/blob/v<version>/README.md`）；`main`分支上的README可能落后于钉住的版本，不以它为准。本目录只纳入本说明与钉住版本的`gk3boot.lock`，二进制文件由`.gitignore`忽略。

## 目录结构与文件要求

```text
gk3boot.lock        钉住的发布版本、其tag所指的提交，以及三个二进制文件的sha256（纳入版本控制）
gk3boot-stage1.efi  第一级，aarch64 UEFI PE镜像，来自该版本的release
gk3boot.efi         第二级，aarch64 UEFI PE镜像，来自该版本的release
fastboot.img        执行端initramfs（gzip压缩cpio），来自该版本的release
version             单行文本：版本串（规则见下）
commit              该版本构建所用的提交，来自release，用于核对（不打包）
```

- **可选打包机制**：[`device.mk`](../device.mk)通过`wildcard`检查本目录。当`gk3boot.efi`与`version`同时存在时，安装至`/vendor/boot/gk3boot/{gk3boot.efi,gk3boot-stage1.efi,version}`；若`fastboot.img`一并存在，则同步安装至`/vendor/boot/gk3boot/fastboot.img`。文件缺失时不影响ROM编译；文件存在但`version`与`gk3boot.lock`不一致、`gk3boot.efi`认不得第一级交来的参数（没有`gk3.s1abi=`或`androidboot.gk3boot.s1`）或`gk3boot-stage1.efi`缺失时停止构建。
- **版本串约束（`version`）**：
  - 规则与libgk3core的`gk3_s2_ver_ok`（gk3boot仓库`core/src/s2.c`）相同：1–63个字符，仅限`[A-Za-z0-9._+-]`；不分大小写地不能是`.`、`..`或`EFI/gk3boot/`下的保留名`gk3boot.efi`、`current`、`trial`、`log`、`probe`，也不能以`.new`结尾。
  - 只有OTA的[`postinstall`](../bin/gaokun3-ota-postinstall.sh)读`/vendor/boot/gk3boot/version`：用它命名ESP上的版本目录`EFI/gk3boot/<version>/`，与指针文件`EFI/gk3boot/current`比较是否已是当前版本（只比较是否相同；目录里已有同一版本串的另一个构建时不覆盖、不登记），并写进登记文件。`boot_control` HAL不读这个文件，按第二级经cmdline交来的版本目录（`ro.boot.gk3boot.dir`）与GK3记录工作。
  - `version`内容必须与`gk3boot.efi`内部嵌入的版本串（`gk3boot-<version>`）完全一致，准备脚本（`vendor/gaokun3-patches/scripts/prepare-tree.sh`）在准备源码树时提取二进制中的字符串进行比对。
  - `fastboot.img`与`gk3boot.efi`共用同一个`version`，部署至同一`EFI/gk3boot/<version>/`目录，由HAL随版本回收。第一级不在版本目录里，部署为`EFI/gk3boot/gk3boot.efi`。

## 获取与更新

```sh
python3 vendor/gaokun3-patches/scripts/fetch-gk3boot.py <本目录>           # 按gk3boot.lock下载并校验，写入version
python3 vendor/gaokun3-patches/scripts/fetch-gk3boot.py --check <本目录>   # 只核对本目录现有的文件
```

在源码树根目录运行，脚本取自crdroid-patches仓库（`vendor/gaokun3-patches`）。脚本还核对`gk3boot.lock`的`commit`与源码树的local manifest（`.repo/local_manifests/local_manifest_gaokun3.xml`，取自gaokun-android的[`manifests/local_manifest_gaokun3.xml`](https://github.com/gaokun3-dev/gaokun-android/blob/dev/manifests/local_manifest_gaokun3.xml)）中`bootable/gk3boot`的`revision`、release中的`commit`三者相同：ROM中的`libgk3core`由该检出按源码编译，须与`gk3boot.efi`出自同一提交。

更新到gk3boot的新版本时：

1. 在gk3boot仓库推送tag `vX.Y.Z`，等待CI发布release（附带`commit`与`SHA256SUMS`）；
2. 在本仓库中将`gk3boot.lock`的`version`、`commit`（该tag所指的提交）与三个sha256改为新版本的值；
3. 在gaokun-android中把local manifest里`bootable/gk3boot`的`revision`改为同一提交，并把`device/huawei/gaokun3`的`revision`改为包含新`gk3boot.lock`的本仓库提交；新版本的release增加了文件时（如0.4.0起的`gk3boot-stage1.efi`），`vendor/gaokun3-patches`的`revision`也须改为能下载并校验它的crdroid-patches提交，旧的`fetch-gk3boot.py`会略过不认识的项，到构建时才因缺少文件停止；
4. 在构建机的源码树中更新local manifest并`repo sync`，再运行`bash vendor/gaokun3-patches/scripts/prepare-tree.sh .`。

安装器以submodule `installer/backend/third_party/gk3boot`引用gk3boot仓库，与这里分开更新。

## ESP上的布局与部署

gk3boot 0.4.0起采用两级布局，详见上述README（钉住版本的tag下）的§2（ESP布局）与§7（Android侧集成）：

- 外层（Visor或systemd-boot）只启动一个Android条目`loader/entries/gk3-android.conf`，它指向第一级`EFI/gk3boot/gk3boot.efi`（即本目录的`gk3boot-stage1.efi`）。
- 第一级按GK3记录、指针文件`EFI/gk3boot/current`与登记文件`EFI/gk3boot/trial`，从`EFI/gk3boot/<version>/`中选出第二级加载；执行端`fastboot.img`在同一目录。
- OTA时[`gaokun3-ota-postinstall.sh`](../bin/gaokun3-ota-postinstall.sh)把`/vendor/boot/gk3boot/`中的第二级与执行端写入新的版本目录，并登记试启动；从0.3.0布局迁移时，另写入第一级、`gk3-android.conf`与指针文件，并把旧入口条目改写为指向第一级。
- `boot_control` HAL（[`Gk3Boot.cpp`](../boot_control/Gk3Boot.cpp)）在开机完成时提交或作废试启动、改写指针文件、回收不再需要的版本目录，并完成迁移后的清理。

原先按属性`persist.vendor.gaokun3.gk3boot`（`off`、`observe`、`action`）选择部署方式的做法已删除；观察模式只保留为条目选项`gk3.observe=1`，供调试使用。迁移到两级布局之后，回滚到旧ROM（1.0.0及其候选版本）时这个属性须为`action`或`observe`：旧ROM在`off`模式（空值也算`off`）下会删掉`EFI/gk3boot/`下的全部版本目录，所以本ROM开机时把`off`与空值改回`action`（见[`android.hardware.boot-service.gaokun3.rc`](../boot_control/android.hardware.boot-service.gaokun3.rc)）。
