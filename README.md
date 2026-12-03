# 华为MateBook E Go（gaokun3）设备树

华为MateBook E Go（Snapdragon 8cx Gen 3 / SC8280XP，代号gaokun3）的crDroid 17（Android 17）设备树，在crDroid源码树中位于`device/huawei/gaokun3`。本仓库只包含源码与配置：设备配置、自定义HAL与系统服务、Parts设置应用、RRO覆盖层与SELinux策略。

## 相关仓库

| 仓库 | 内容 |
| --- | --- |
| [gaokun-android](https://github.com/gaokun3-dev/gaokun-android) | local manifest（按提交钉住本仓库及下列各仓库）、AOSP补丁队列、源码树准备脚本、安装器与文档 |
| [android_vendor_huawei_gaokun3](https://github.com/gaokun3-dev/android_vendor_huawei_gaokun3) | 专有二进制文件，位于`vendor/huawei/gaokun3`，清单见[`proprietary-files.txt`](proprietary-files.txt) |
| [gk3boot](https://github.com/gaokun3-dev/gk3boot) | 统一启动入口，源码位于`bootable/gk3boot`，二进制按[`prebuilt-gk3boot/gk3boot.lock`](prebuilt-gk3boot/gk3boot.lock)从release下载 |
| [libcamera](https://github.com/gaokun3-dev/libcamera) | 相机HAL使用的libcamera（qcom-ife管线与IPA、Soong构建文件），位于`external/libcamera` |
| [linux-patches](https://github.com/gaokun3-dev/linux-patches) | 内核补丁队列与配置脚本 |

本仓库注释与文档中提到的`docs/`、`patches/`、`scripts/`、`installer/`、`manifests/`等路径均指gaokun-android仓库；`linux-patches:patches/<子系统>/<编号>`指linux-patches仓库中的补丁。

## 构建

构建步骤见gaokun-android的[`docs/BUILDING.zh-CN.md`](https://github.com/gaokun3-dev/gaokun-android/blob/dev/docs/BUILDING.zh-CN.md)。本仓库由local manifest同步至源码树，无需手动复制；每次`repo sync`之后运行gaokun-android的`scripts/prepare-tree.sh`。

以下构建输入不纳入版本控制，各目录的README说明了来源：`prebuilt-boot/`（内核与DTB，需单独编译）、`prebuilt-gk3boot/`、`prebuilt-apps/fcitx5/`、`denoise/prebuilt/`（以上三项由准备脚本下载）、`face/prebuilt/`（人脸模型）。开发构建另需`adb_keys`。

## 主机测试

在本仓库目录中运行：

```sh
GK3BOOT=<gk3boot仓库> bash tests/boot_control/run.sh   # boot_control HAL；在源码树中运行时使用bootable/gk3boot
bash tests/postinstall/run.sh                           # OTA postinstall脚本
bash tests/fingerprint/test-offline.sh                  # 指纹HAL的core与matcher
bash tests/fingerprint/test-transport.sh                # 指纹HAL的Transport（仅限Linux）
```

推送与PR时CI执行上述测试，并检查所有XML文件均可解析。

## 提交改动

目前设备树的改动仍以PR提交至gaokun-android的`dev`分支，由维护者同步至本仓库；gaokun-android的`dev`分支改用本仓库后，改为直接向本仓库的`lineage-24.0`分支提交PR。

## 许可

GPL-3.0-or-later（[LICENSE](LICENSE)）；第三方组件与其许可见[NOTICE](NOTICE)。
