# 人脸感知服务（`facesense/`）

面向gaokun3的AOSP标准人脸感知服务（`Gaokun3FaceSense`），基于CDSP NPU上已加载的人脸检测模型（SCRFD-10G）提供两项系统能力：

- **屏幕注视感知（Adaptive Sleep）**：实现`android.service.attention.AttentionService`（`Gaokun3AttentionService`），在屏幕即将超时变暗前短时打开前置相机并判断用户是否正视屏幕。对应“设置 → 显示 → 屏幕超时 → 屏幕注视感知”。
- **人脸辅助自动旋转（Smart Auto-Rotate）**：实现`android.service.rotationresolver.RotationResolverService`（`Gaokun3RotationResolverService`），在设备方向变化时结合人脸正立朝向修正屏幕旋转，避免侧躺观看时误旋。对应“设置 → 显示 → 自动旋转屏幕 → 启用人脸检测”。

## 模块结构

| 路径 | 内容 |
|---|---|
| `aidl/` | 冻结的VINTF稳定AIDL接口`vendor.gaokun3.facesense`（V1，`IFaceSense`、`FaceSenseResult`）与product侧扩展框架兼容性矩阵`framework_compatibility_matrix.gaokun3.xml`（`optional="true"`） |
| `app/` | 系统应用`Gaokun3FaceSense`（`com.huawei.gaokun3.facesense`），含`AttentionService`、`RotationResolverService`、串行化前置相机短时探针`FrontCameraProber`、坐标换算与YUV420紧排下采样`FaceSensePolicy`，以及预授`CAMERA`权限配置`default-permissions-gaokun3-facesense.xml` |

## 架构与协同

1. **复用人脸HAL进程与NPU上下文**：
   - `vendor.face-gaokun3`在注册`android.hardware.biometrics.face.IFace/default`的同时注册`vendor.gaokun3.facesense.IFaceSense/default`（`face/Service.cpp`），直接复用进程内已加载的SCRFD-10G检测模型，不额外占用CDSP会话与内存。
   - `IFaceSense.detectFace()`仅执行检测器（不运行识别与活体模型，不改写人脸解锁的旋转记忆），在生物识别认证或录入持有硬件锁时立即返回`STATUS_BUSY`，避免阻塞人脸解锁。
   - 模型尚未就绪或CDSP异常时，`detectFace()`立即返回`STATUS_UNAVAILABLE`并由后台线程按冷却节流重载，不在Binder线程同步阻塞等待。
2. **前置相机串行短时探针与权限边界**：
   - `Gaokun3FaceSense`安装于`/system/app`，使用`platform`签名但不共享`android.uid.system`、不设为`privileged`，权限边界仅限普通运行时权限`CAMERA`（经`default-permissions-gaokun3-facesense.xml`以`fixed="false"`预授，用户可随时撤销）。
   - `AttentionService`与`RotationResolverService`共用`FrontCameraProber`单实例：打开前摄前先检查`IFaceSense`是否在线；将跨进程推理置于独立单线程，避免阻塞取消、超时与前摄被抢占时的`onDisconnected`回调；命中结果后立即回调框架再关闭相机，缩短`RotationResolver`响应延迟。
   - 前台相机应用或人脸解锁打开前摄时，`cameraserver`按优先级抢占本服务，探针立即释放前摄并回退至默认超时或传感器旋转。
3. **传感器与框架配置前提**：
   - `WindowOrientationListener`仅在存在`SensorType::DEVICE_ORIENTATION`（类型27）时启用`RotationResolverService`，本机由`sensors-hal/`基于加速度计融合提供该传感器。
   - `overlay/frameworks/base/core/res/res/values/config.xml`开启`config_adaptive_sleep_available`并配置`config_defaultAttentionService`与`config_defaultRotationResolverService`。
   - `sepolicy_public/`与`sepolicy_private/platform_app.te`通过标准Treble HAL属性授予`platform_app`查找并调用`vendor.gaokun3.facesense.IFaceSense/default`的权限。
