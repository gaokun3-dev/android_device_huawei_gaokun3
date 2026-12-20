# 人脸HAL与系统侧人脸感知服务（注视不息屏、人脸辅助旋转），见face/README.md与facesense/。
# 四个模型由vendor仓库安装至/vendor/etc/gaokun3-face/（proprietary-files.txt，来源见face/prebuilt/README.md）。
PRODUCT_PACKAGES += \
    android.hardware.biometrics.face-service.gaokun3 \
    Gaokun3FaceSense \
    framework_compatibility_matrix.gaokun3.xml
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.biometrics.face.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.biometrics.face.xml \
    device/huawei/gaokun3/facesense/app/default-permissions-gaokun3-facesense.xml:$(TARGET_COPY_OUT_SYSTEM)/etc/default-permissions/default-permissions-gaokun3-facesense.xml
