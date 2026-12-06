# 预置互传应用：CatShare（MIT，实现互传联盟协议，与小米、OPPO、vivo、荣耀等设备互传文件）。
# 来源：gaokun3-dev/CatShare的GitHub Release，在上游kmod-midori/CatShare基础上加入了本机发送所需的修复，
# 以AOSP测试密钥testkey签名，版本与校验值见README.md。
#
# 使用方式：将APK置于本目录并命名为CatShare.apk（不入库，见.gitignore；可用README.md中的命令下载），
# device.mk据此加入PRODUCT_PACKAGES，并安装特权权限白名单与默认授权文件。
#
# 与fcitx5相同，采用Android.mk+wildcard：Soong在分析期若找不到APK会直接中断构建。

LOCAL_PATH := $(call my-dir)

ifneq ($(wildcard $(LOCAL_PATH)/CatShare.apk),)
include $(CLEAR_VARS)
LOCAL_MODULE := CatShare
LOCAL_MODULE_CLASS := APPS
LOCAL_MODULE_SUFFIX := $(COMMON_ANDROID_PACKAGE_SUFFIX)
LOCAL_SRC_FILES := CatShare.apk
LOCAL_CERTIFICATE := PRESIGNED
LOCAL_PRODUCT_MODULE := true
# 发送时需要LOCAL_MAC_ADDRESS（signature|privileged）读取本机P2P设备地址，因此安装为特权应用。
LOCAL_PRIVILEGED_MODULE := true
LOCAL_DEX_PREOPT := false
# 与APK manifest中的uses-library-not-required保持一致，以满足enforce_uses_libraries构建检查。
LOCAL_OPTIONAL_USES_LIBRARIES := androidx.window.extensions androidx.window.sidecar
# 逐字节原样安装，避免构建系统重新打包APK后签名失效。
LOCAL_REPLACE_PREBUILT_APK_INSTALLED := $(LOCAL_PATH)/CatShare.apk
LOCAL_LICENSE_KINDS := SPDX-license-identifier-MIT
LOCAL_LICENSE_CONDITIONS := notice
include $(BUILD_PREBUILT)
endif
