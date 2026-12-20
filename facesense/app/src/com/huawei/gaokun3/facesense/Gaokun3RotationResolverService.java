// SPDX-License-Identifier: Apache-2.0
package com.huawei.gaokun3.facesense;

import android.os.CancellationSignal;
import android.os.SystemClock;
import android.service.rotationresolver.RotationResolutionRequest;
import android.service.rotationresolver.RotationResolverService;
import android.util.Log;

import java.util.concurrent.atomic.AtomicBoolean;

import vendor.gaokun3.facesense.FaceSenseResult;

/**
 * AOSP RotationResolverService实现（人脸辅助自动旋转 / Smart Auto-Rotate）：
 * 在加速度计提出旋转变更时快速开启前摄抓帧，按人脸正立朝向决定屏幕方向；
 * 未检出人脸或相机被占用时返回失败，由WindowOrientationListener平滑回退至传感器方向。
 */
public final class Gaokun3RotationResolverService extends RotationResolverService {
    private static final String TAG = "Gaokun3RotationResolver";
    private static final int MAX_FRAMES = 4;

    private final Object mLock = new Object();
    private ActiveRequest mActive;

    private static final class ActiveRequest {
        final AtomicBoolean responded = new AtomicBoolean(false);
        FrontCameraProber.Handle handle;
    }

    @Override
    public void onResolveRotation(
            RotationResolutionRequest request,
            CancellationSignal cancellationSignal,
            RotationResolverCallback callback) {
        final int proposed = request.getProposedRotation();
        final int current = request.getCurrentRotation();
        if (!request.shouldUseCamera()) {
            callback.onSuccess(proposed);
            return;
        }
        if (cancellationSignal != null && cancellationSignal.isCanceled()) {
            callback.onFailure(ROTATION_RESULT_FAILURE_CANCELLED);
            return;
        }

        final long timeoutMs = request.getTimeoutMillis();
        if (timeoutMs <= 0L) {
            callback.onFailure(ROTATION_RESULT_FAILURE_TIMED_OUT);
            return;
        }
        // WindowOrientationListener默认超时700 ms；探针先回调再关相机，此处预留80 ms框架传递余量，
        // 并在极短超时下保证budgetMs严格不超过timeoutMs。
        final long budgetMs = timeoutMs > 350L
                ? Math.min(timeoutMs - 80L, 1500L)
                : Math.max(1L, timeoutMs - Math.min(40L, timeoutMs / 4L));

        final long startMs = SystemClock.uptimeMillis();
        final ActiveRequest active = new ActiveRequest();
        final FrontCameraProber.Handle previousHandle;
        final FrontCameraProber.Handle handle;

        synchronized (mLock) {
            previousHandle = mActive != null ? mActive.handle : null;
            if (previousHandle != null) {
                previousHandle.cancel();
            }
            mActive = active;
            handle = FrontCameraProber.getInstance().startProbe(
                    this,
                    budgetMs,
                    MAX_FRAMES,
                    new FrontCameraProber.Evaluator() {
                        @Override
                        public int[] preferredRotations(int sensorOrientation) {
                            return FaceSensePolicy.preferredOrderForRotation(
                                    proposed, current, sensorOrientation);
                        }

                        @Override
                        public int evaluate(FaceSenseResult r, int sensorOrientation) {
                            return FaceSensePolicy.resolveSurfaceRotation(
                                    r.detected,
                                    r.rotationDegrees,
                                    r.score,
                                    r.eyeDistanceRatio,
                                    r.yaw,
                                    r.brightness,
                                    sensorOrientation);
                        }
                    },
                    (outcome, matchedRotation, frames) -> {
                        synchronized (mLock) {
                            if (mActive == active) {
                                mActive = null;
                            }
                        }
                        if (!active.responded.compareAndSet(false, true)) {
                            return;
                        }
                        long elapsed = SystemClock.uptimeMillis() - startMs;
                        switch (outcome) {
                            case MATCHED:
                                Log.d(TAG, "resolve proposed=" + proposed + " current=" + current
                                        + " -> face=" + matchedRotation
                                        + " frames=" + frames + " ms=" + elapsed);
                                callback.onSuccess(matchedRotation);
                                break;
                            case NO_MATCH:
                                Log.d(TAG, "resolve proposed=" + proposed + " -> no face"
                                        + " frames=" + frames + " ms=" + elapsed);
                                callback.onFailure(ROTATION_RESULT_FAILURE_UNKNOWN);
                                break;
                            case TIMED_OUT:
                                callback.onFailure(ROTATION_RESULT_FAILURE_TIMED_OUT);
                                break;
                            case PREEMPTED:
                                callback.onFailure(ROTATION_RESULT_FAILURE_PREEMPTED);
                                break;
                            case CANCELLED:
                                callback.onFailure(ROTATION_RESULT_FAILURE_CANCELLED);
                                break;
                            case NO_PERMISSION:
                                callback.onFailure(ROTATION_RESULT_FAILURE_NOT_SUPPORTED);
                                break;
                            case UNAVAILABLE:
                            default:
                                callback.onFailure(ROTATION_RESULT_FAILURE_UNKNOWN);
                                break;
                        }
                    });
            active.handle = handle;
        }

        if (cancellationSignal != null) {
            // 若在startProbe期间发生并发取消，setOnCancelListener会立即同步触发回调。
            cancellationSignal.setOnCancelListener(() -> {
                synchronized (mLock) {
                    if (mActive == active) {
                        mActive = null;
                    }
                    handle.cancel();
                }
                if (active.responded.compareAndSet(false, true)) {
                    callback.onFailure(ROTATION_RESULT_FAILURE_CANCELLED);
                }
            });
        }
    }

    @Override
    public void onDestroy() {
        synchronized (mLock) {
            if (mActive != null && mActive.handle != null) {
                mActive.handle.cancel();
            }
            mActive = null;
        }
        super.onDestroy();
    }
}
