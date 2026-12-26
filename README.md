# 华为MateBook E Go（gaokun3）设备树

华为MateBook E Go（Snapdragon 8cx Gen 3 / SC8280XP，代号gaokun3）的crDroid 17（Android 17）设备树，在crDroid源码树中位于`device/huawei/gaokun3`。本仓库只包含源码与配置：设备配置、自定义HAL与系统服务、Parts设置应用、RRO覆盖层与SELinux策略。

## 相关仓库

| 仓库 | 内容 |
| --- | --- |
| [gaokun-android](https://github.com/gaokun3-dev/gaokun-android) | local manifest（按提交钉住本仓库及下列各仓库）、内核准备脚本与文档 |
| [installer](https://github.com/gaokun3-dev/installer) | Live安装器与Windows安装器。OTA postinstall脚本与`boot_control` HAL沿用安装器写入的ESP布局 |
| [crdroid-patches](https://github.com/gaokun3-dev/crdroid-patches) | AOSP与crDroid项目的补丁队列、准备源码树的`scripts/prepare-tree.sh`与下载构建输入的脚本，位于`vendor/gaokun3-patches` |
| [android_vendor_huawei_gaokun3](https://github.com/gaokun3-dev/android_vendor_huawei_gaokun3) | 专有二进制文件，位于`vendor/huawei/gaokun3`，清单见[`proprietary-files.txt`](proprietary-files.txt) |
| [gk3boot](https://github.com/gaokun3-dev/gk3boot) | 统一启动入口，源码位于`bootable/gk3boot`，二进制按[`prebuilt-gk3boot/gk3boot.lock`](prebuilt-gk3boot/gk3boot.lock)从release下载 |
| [libcamera](https://github.com/gaokun3-dev/libcamera) | 相机HAL使用的libcamera（qcom-ife管线与IPA、Soong构建文件），位于`external/libcamera` |
| [mesa](https://github.com/gaokun3-dev/mesa) | 构建`vulkan.freedreno`的Mesa（Turnip的修正、meson2hermetic配置与生成的`Android.bp`），位于`external/mesa3d` |
| [linux-patches](https://github.com/gaokun3-dev/linux-patches) | 内核补丁队列与配置脚本 |

本仓库注释与文档中提到的`docs/`、`scripts/`、`manifests/`等路径均指gaokun-android仓库（`vendor/gaokun3-patches/`下的路径与注明crdroid-patches的除外），`installer/`下的路径指installer仓库；`crdroid-patches:patches/<目录>/<编号>`指crdroid-patches仓库中的补丁，`linux-patches:patches/<子系统>/<编号>`指linux-patches仓库中的补丁。

## 目录结构

| 目录 / 文件 | 说明 |
|---|---|
| `BoardConfig.mk`、`device.mk`、`lineage_gaokun3.mk`、`fstab.gaokun3`、`init*.rc`、`ueventd.gaokun3.rc`、`manifest.xml`、`compatibility_matrix.xml` | 设备构建配置、分区表、初始化脚本与VINTF清单 |
| [`camera/`](camera/README.md)、[`sensors-hal/`](sensors-hal/README.md)、[`ssc/`](ssc/README.md)、[`power/`](power/README.md) | 相机AIDL HAL、SLPI传感器HAL与SSC客户端、Power HAL配置（`lineage-libperfmgr`） |
| [`fingerprint/`](fingerprint/README.md)、[`face/`](face/README.md)、[`facesense/`](facesense/README.md)、`biometrics/` | 指纹与人脸AIDL HAL、系统侧人脸感知服务（屏幕注视感知与人脸辅助旋转），以及共用的challenge、令牌与锁定库 |
| `boot_control/`、`bootimg/`、`health/`、`lights/`、`livedisplay/`、`thermal/`、`usb/`、`stylus/` | 与`gk3boot`及外层启动管理器协同的`boot_control` HAL、boot镜像提取工具、充电控制/背光/LiveDisplay/温控/USB端口HAL及手写笔守护进程（`gk3pend`） |
| [`effects/`](effects/README.md)、[`speakerfx/`](speakerfx/README.md)、[`micarray/`](micarray/README.md)、[`denoise/`](denoise/README.md)、`audio/` | 音频策略配置、扬声器Histen音效与低音增强处理链、内置麦克风阵列/AEC3采集钩子与CDSP NPU降噪服务 |
| `parts/`、`overlay/`、`rro/`、`etc/`、`bin/`、`idc/`、`permissions/`、`wifi/`（含[`wifi/regdb/`](wifi/regdb/README.md)） | 设备设置应用（Parts）、资源与RRO覆盖层、开机脚本、输入设备配置与无线监管数据库 |
| `sepolicy/`、`sepolicy_public/`、`sepolicy_private/` | 设备侧SELinux策略、公共HAL属性与系统侧属性标签 |
| [`prebuilt-boot/`](prebuilt-boot/README.md)、[`prebuilt-gk3boot/`](prebuilt-gk3boot/README.md)、[`prebuilt-apps/fcitx5/`](prebuilt-apps/fcitx5/README.md)、[`denoise/prebuilt/`](denoise/prebuilt/README.md) | 不纳入版本控制的构建输入目录（仅保留说明、校验或锁文件） |
| [`firmware/`](firmware/README.md)、[`hexagonrpcd-root/`](hexagonrpcd-root/README.md)、[`effects/prebuilt/`](effects/prebuilt/README.md)、[`micarray/prebuilt/`](micarray/prebuilt/README.md)、[`denoise/model/`](denoise/model/README.md)、[`face/prebuilt/`](face/prebuilt/README.md) | 专有文件与预编译模型的来源及提取说明（实际文件由vendor仓库提供，见[`proprietary-files.txt`](proprietary-files.txt)） |
| `tests/`、`tools/` | 主机回归测试与设备端调试工具 |

## 构建

构建步骤见gaokun-android的[`docs/BUILDING.zh-CN.md`](https://github.com/gaokun3-dev/gaokun-android/blob/dev/docs/BUILDING.zh-CN.md)。本仓库由local manifest同步至源码树，无需手动复制；每次`repo sync`之后在源码树根目录运行`bash vendor/gaokun3-patches/scripts/prepare-tree.sh .`（crdroid-patches仓库）。

以下构建输入不纳入版本控制，各目录的README说明了来源：`prebuilt-boot/`（内核与DTB，需单独编译）、`prebuilt-gk3boot/`、`prebuilt-apps/fcitx5/`、`denoise/prebuilt/`（以上三项由准备脚本下载）。开发构建另需`adb_keys`。

## 主机测试

在本仓库目录中运行：

```sh
GK3BOOT=<gk3boot仓库> bash tests/boot_control/run.sh   # boot_control HAL；在源码树中运行时使用bootable/gk3boot
bash tests/postinstall/run.sh                           # OTA postinstall脚本
bash tests/fingerprint/test-offline.sh                  # 指纹HAL的core与matcher
bash tests/fingerprint/test-transport.sh                # 指纹HAL的Transport（仅限Linux）
python3 -I tests/camera/host-bench.py                   # 后摄自动对焦与马达回位时序
```

推送与PR时CI执行上述测试，并检查所有XML文件均可解析。人脸HAL另有独立主机测试（`c++ -std=c++17 face/Vision.cpp face/test_vision.cpp && ./a.out`，源码树中可通过`m gaokun3-face-vision-test gaokun3-face-store-test`构建），详见[`face/README.md`](face/README.md)。

## 提交改动

请直接向本仓库的`lineage-24.0`分支提交PR；合入后在gaokun-android的`manifests/local_manifest_gaokun3.xml`中更新本仓库的锁定提交。

## 许可

GPL-3.0-or-later（[LICENSE](LICENSE)）；第三方组件与其许可见[NOTICE](NOTICE)。
