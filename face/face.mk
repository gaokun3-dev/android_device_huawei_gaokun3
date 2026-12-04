# 人脸HAL，见face/README.md。四个模型由vendor仓库安装至/vendor/etc/gaokun3-face/
# （proprietary-files.txt，来源见face/prebuilt/README.md）。
PRODUCT_PACKAGES += android.hardware.biometrics.face-service.gaokun3
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.biometrics.face.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.biometrics.face.xml
