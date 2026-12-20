// SPDX-License-Identifier: Apache-2.0
package com.huawei.gaokun3.facesense;

import java.nio.ByteBuffer;

/**
 * 纯逻辑模块：屏幕旋转角与前摄正立角换算、注视/旋转判定阈值，以及YUV420至紧排I420下采样。
 * 不依赖Android运行时类，便于在主机JVM直接回归测试。
 */
public final class FaceSensePolicy {
    // 注视判定阈值：平板阅读距离较人脸解锁更远、视角略宽，因此尺寸与姿态门限适当放宽。
    public static final float ATTENTION_MIN_SCORE = 0.55f;
    public static final float ATTENTION_MIN_EYE_RATIO = 0.035f;
    public static final float ATTENTION_MAX_EYE_RATIO = 0.45f;
    public static final float ATTENTION_MIN_BRIGHTNESS = 15.0f;
    public static final float ATTENTION_MAX_BRIGHTNESS = 245.0f;
    public static final float ATTENTION_MAX_YAW = 0.45f;
    public static final float ATTENTION_MAX_PITCH = 0.90f;
    public static final float ATTENTION_MAX_ROLL = 45.0f;

    // 旋转判定阈值：侧躺看屏幕时可能存在更大偏转，仅需可靠判断人脸朝向即可。
    public static final float ROTATION_MIN_SCORE = 0.55f;
    public static final float ROTATION_MIN_EYE_RATIO = 0.030f;
    public static final float ROTATION_MIN_BRIGHTNESS = 12.0f;
    public static final float ROTATION_MAX_YAW = 0.55f;

    public static final int TARGET_LONG_EDGE = 320;
    public static final int MIN_DIM = 64;
    public static final int MAX_DIM = 640;

    private FaceSensePolicy() {}

    /** 已打包的紧排I420帧。 */
    public static final class PackedI420 {
        public final int width;
        public final int height;
        public final byte[] data;

        public PackedI420(int width, int height, byte[] data) {
            this.width = width;
            this.height = height;
            this.data = data;
        }
    }

    /** 将传感器安装角归一化至0/90/180/270。 */
    public static int normalizeRightAngle(int degrees) {
        int r = ((degrees % 360) + 360) % 360;
        if (r % 90 != 0) {
            r = (Math.round(r / 90.0f) * 90) % 360;
        }
        return r;
    }

    /**
     * 将Surface.ROTATION_*（0..3，逆时针90度步进）换算为使前摄原始帧人脸正立所需的顺时针旋转角。
     * 本机前摄SENSOR_ORIENTATION为0，Surface.ROTATION_90（设备逆时针转90度）对应原始帧顺时针转90度。
     */
    public static int surfaceToUprightDegrees(int surfaceRotation, int sensorOrientation) {
        int s = ((surfaceRotation % 4) + 4) % 4;
        return (s * 90 + normalizeRightAngle(sensorOrientation)) % 360;
    }

    /**
     * 将前摄检出的人脸正立角（0/90/180/270）逆映射回Surface.ROTATION_*（0..3）；非法角度返回-1。
     */
    public static int uprightDegreesToSurface(int uprightDegrees, int sensorOrientation) {
        if (uprightDegrees < 0 || uprightDegrees >= 360 || uprightDegrees % 90 != 0) {
            return -1;
        }
        int delta = ((uprightDegrees - normalizeRightAngle(sensorOrientation)) % 360 + 360) % 360;
        return delta / 90;
    }

    /** 旋转解析优先顺序：先试传感器提议方向与当前方向，覆盖绝大多数场景以将推理压在1~2次。 */
    public static int[] preferredOrderForRotation(
            int proposedSurface, int currentSurface, int sensorOrientation) {
        int first = surfaceToUprightDegrees(proposedSurface, sensorOrientation);
        int second = surfaceToUprightDegrees(currentSurface, sensorOrientation);
        return buildOrder(first, second);
    }

    /** 注视检测优先顺序：先试当前屏幕方向，再依次尝试相邻方向与倒置方向。 */
    public static int[] preferredOrderForAttention(int currentSurface, int sensorOrientation) {
        int s = ((currentSurface % 4) + 4) % 4;
        return new int[] {
            surfaceToUprightDegrees(s, sensorOrientation),
            surfaceToUprightDegrees((s + 1) % 4, sensorOrientation),
            surfaceToUprightDegrees((s + 3) % 4, sensorOrientation),
            surfaceToUprightDegrees((s + 2) % 4, sensorOrientation),
        };
    }

    private static int[] buildOrder(int first, int second) {
        int[] out = new int[4];
        boolean[] seen = new boolean[4];
        int n = 0;
        int[] seeds = new int[] {first, second, 0, 90, 180, 270};
        for (int deg : seeds) {
            int idx = deg / 90;
            if (!seen[idx]) {
                seen[idx] = true;
                out[n++] = deg;
                if (n == 4) break;
            }
        }
        return out;
    }

    /** 判断检出的人脸是否正注视屏幕。 */
    public static boolean isAttentive(
            boolean detected,
            float score,
            float eyeDistanceRatio,
            float yaw,
            float pitch,
            float roll,
            float brightness) {
        if (!detected) return false;
        if (!(score >= ATTENTION_MIN_SCORE)) return false;
        if (!(eyeDistanceRatio >= ATTENTION_MIN_EYE_RATIO
                && eyeDistanceRatio <= ATTENTION_MAX_EYE_RATIO)) {
            return false;
        }
        if (!(brightness >= ATTENTION_MIN_BRIGHTNESS && brightness <= ATTENTION_MAX_BRIGHTNESS)) {
            return false;
        }
        if (!(Math.abs(yaw) <= ATTENTION_MAX_YAW)) return false;
        if (!(Math.abs(pitch) <= ATTENTION_MAX_PITCH)) return false;
        return Math.abs(roll) <= ATTENTION_MAX_ROLL;
    }

    /** 根据检出的人脸方向解析目标Surface.ROTATION_*（0..3）；置信度不足时返回-1以回退传感器方向。 */
    public static int resolveSurfaceRotation(
            boolean detected,
            int rotationDegrees,
            float score,
            float eyeDistanceRatio,
            float yaw,
            float brightness,
            int sensorOrientation) {
        if (!detected) return -1;
        if (!(score >= ROTATION_MIN_SCORE)) return -1;
        if (!(eyeDistanceRatio >= ROTATION_MIN_EYE_RATIO)) return -1;
        if (!(brightness >= ROTATION_MIN_BRIGHTNESS)) return -1;
        if (!(Math.abs(yaw) <= ROTATION_MAX_YAW)) return -1;
        return uprightDegreesToSurface(rotationDegrees, sensorOrientation);
    }

    /**
     * 将Camera2输出的YUV_420_888三平面下采样并打包为紧排I420字节流（长边不超过320），
     * 以降低Binder传输体积并匹配SCRFD-10G的320x320输入尺度。
     */
    public static PackedI420 packI420(
            int width,
            int height,
            ByteBuffer yBuf,
            int yRowStride,
            ByteBuffer uBuf,
            int uRowStride,
            int uPixelStride,
            ByteBuffer vBuf,
            int vRowStride,
            int vPixelStride) {
        if (yBuf == null || uBuf == null || vBuf == null
                || width < MIN_DIM || height < MIN_DIM
                || yRowStride < width
                || uRowStride <= 0 || uPixelStride <= 0
                || vRowStride <= 0 || vPixelStride <= 0) {
            return null;
        }
        int srcCw = (int) (((long) width + 1L) / 2L);
        int srcCh = (int) (((long) height + 1L) / 2L);
        long minY = (long) (height - 1) * yRowStride + width;
        long minU = (long) (srcCh - 1) * uRowStride + (long) (srcCw - 1) * uPixelStride + 1;
        long minV = (long) (srcCh - 1) * vRowStride + (long) (srcCw - 1) * vPixelStride + 1;
        if (yBuf.remaining() < minY || uBuf.remaining() < minU || vBuf.remaining() < minV) {
            return null;
        }
        int step = 1;
        while (Math.max(width / step, height / step) > TARGET_LONG_EDGE
                && width / (step * 2) >= MIN_DIM
                && height / (step * 2) >= MIN_DIM) {
            step *= 2;
        }
        int outW = width / step;
        int outH = height / step;
        // 极端高分辨率下按等比缩放至TARGET_LONG_EDGE以内，保证满足HAL的64..640上限。
        boolean fractional = false;
        if (outW > MAX_DIM || outH > MAX_DIM) {
            float scale = (float) TARGET_LONG_EDGE / (float) Math.max(width, height);
            outW = Math.max(MIN_DIM, Math.round(width * scale) & ~1);
            outH = Math.max(MIN_DIM, Math.round(height * scale) & ~1);
            fractional = true;
        }

        int outCw = (outW + 1) / 2;
        int outCh = (outH + 1) / 2;
        int ySize = outW * outH;
        int uvSize = outCw * outCh;
        byte[] out = new byte[ySize + 2 * uvSize];

        int yBase = yBuf.position();
        int uBase = uBuf.position();
        int vBase = vBuf.position();

        if (!fractional && step == 1) {
            for (int y = 0; y < outH; y++) {
                int srcRow = yBase + y * yRowStride;
                int dstRow = y * outW;
                for (int x = 0; x < outW; x++) {
                    out[dstRow + x] = yBuf.get(srcRow + x);
                }
            }
        } else if (!fractional && step == 2) {
            // 640x480 -> 320x240常用路径：亮度2x2均值以减轻混叠。
            for (int y = 0; y < outH; y++) {
                int sy0 = y * 2;
                int sy1 = Math.min(sy0 + 1, height - 1);
                int row0 = yBase + sy0 * yRowStride;
                int row1 = yBase + sy1 * yRowStride;
                int dstRow = y * outW;
                for (int x = 0; x < outW; x++) {
                    int sx0 = x * 2;
                    int sx1 = Math.min(sx0 + 1, width - 1);
                    int sum = (yBuf.get(row0 + sx0) & 0xFF)
                            + (yBuf.get(row0 + sx1) & 0xFF)
                            + (yBuf.get(row1 + sx0) & 0xFF)
                            + (yBuf.get(row1 + sx1) & 0xFF);
                    out[dstRow + x] = (byte) ((sum + 2) >> 2);
                }
            }
        } else {
            for (int y = 0; y < outH; y++) {
                int sy = fractional
                        ? (int) Math.min(((long) y * height) / outH, height - 1L)
                        : (y * step);
                int srcRow = yBase + sy * yRowStride;
                int dstRow = y * outW;
                for (int x = 0; x < outW; x++) {
                    int sx = fractional
                            ? (int) Math.min(((long) x * width) / outW, width - 1L)
                            : (x * step);
                    out[dstRow + x] = yBuf.get(srcRow + sx);
                }
            }
        }

        int uOff = ySize;
        int vOff = ySize + uvSize;
        for (int cy = 0; cy < outCh; cy++) {
            int scy = fractional
                    ? (int) Math.min(((long) cy * srcCh) / outCh, srcCh - 1L)
                    : Math.min(cy * step, srcCh - 1);
            int uRow = uBase + scy * uRowStride;
            int vRow = vBase + scy * vRowStride;
            int dstRow = cy * outCw;
            for (int cx = 0; cx < outCw; cx++) {
                int scx = fractional
                        ? (int) Math.min(((long) cx * srcCw) / outCw, srcCw - 1L)
                        : Math.min(cx * step, srcCw - 1);
                out[uOff + dstRow + cx] = uBuf.get(uRow + scx * uPixelStride);
                out[vOff + dstRow + cx] = vBuf.get(vRow + scx * vPixelStride);
            }
        }
        return new PackedI420(outW, outH, out);
    }
}
