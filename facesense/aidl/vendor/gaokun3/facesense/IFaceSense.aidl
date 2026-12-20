// SPDX-License-Identifier: Apache-2.0
package vendor.gaokun3.facesense;

import vendor.gaokun3.facesense.FaceSenseResult;

/**
 * 面向系统服务的轻量人脸检测HAL接口，运行于vendor.face-gaokun3进程内并复用其CDSP HTP检测模型。
 */
@VintfStability
interface IFaceSense {
    /**
     * 对单帧紧排I420图像执行人脸检测（不做识别与活体）。
     *
     * @param width 帧宽（像素，64..640）
     * @param height 帧高（像素，64..640）
     * @param i420 紧排I420数据（Y: w*h，U: cw*ch，V: cw*ch，cw=(w+1)/2，ch=(h+1)/2）
     * @param preferredRotations 优先尝试的顺时针旋转角度（0/90/180/270），其余方向按序补齐
     */
    FaceSenseResult detectFace(
            in int width,
            in int height,
            in byte[] i420,
            in int[] preferredRotations);
}
