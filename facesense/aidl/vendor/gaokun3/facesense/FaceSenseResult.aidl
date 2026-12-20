// SPDX-License-Identifier: Apache-2.0
package vendor.gaokun3.facesense;

/**
 * 单帧前置人脸检测结果，供系统侧AttentionService与RotationResolverService复用NPU检测器。
 */
@VintfStability
parcelable FaceSenseResult {
    const int STATUS_OK = 0;
    const int STATUS_BUSY = 1;
    const int STATUS_UNAVAILABLE = 2;
    const int STATUS_INVALID_ARG = 3;

    /** 状态码（STATUS_*）。 */
    int status = STATUS_UNAVAILABLE;
    /** 仅当status == STATUS_OK且检出正立人脸时为true。 */
    boolean detected = false;
    /** 使输入帧中人脸正立所需的顺时针旋转角度（0/90/180/270）。 */
    int rotationDegrees = 0;
    /** 检测置信度（0..1）。 */
    float score = 0.0f;
    /** 两眼间距与输入帧长边之比，消除分辨率差异。 */
    float eyeDistanceRatio = 0.0f;
    /** 水平偏转角估计（相对两眼间距，0为正视）。 */
    float yaw = 0.0f;
    /** 俯仰角估计（鼻尖距两眼与嘴角之比的对数，0为平视）。 */
    float pitch = 0.0f;
    /** 平面侧倾角（度，-45..45）。 */
    float roll = 0.0f;
    /** 人脸框内亮度均值（0..255）。 */
    float brightness = 0.0f;
}
