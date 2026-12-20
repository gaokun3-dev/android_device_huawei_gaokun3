// SPDX-License-Identifier: Apache-2.0
package com.huawei.gaokun3.facesense;

import android.hardware.display.DisplayManager;
import android.os.SystemClock;
import android.service.attention.AttentionService;
import android.util.Log;
import android.view.Display;
import android.view.Surface;

import java.util.concurrent.atomic.AtomicBoolean;

import vendor.gaokun3.facesense.FaceSenseResult;

/**
 * AOSP AttentionService实现（屏幕注视感知 / Adaptive Sleep）：
 * 在屏幕即将超时变暗前打开前摄抓帧，经vendor.face-gaokun3的NPU检测器判断用户是否正视屏幕。
 */
public final class Gaokun3AttentionService extends AttentionService {
    private static final String TAG = "Gaokun3Attention";
    // AttentionDetector默认在变暗前2000 ms发起检测，预留充足余量避免超时。
    private static final long CHECK_BUDGET_MS = 1400L;
    private static final int MAX_FRAMES = 6;

    private final Object mLock = new Object();
    private ActiveCheck mActiveCheck;

    private static final class ActiveCheck {
        final AttentionCallback callback;
        final AtomicBoolean responded = new AtomicBoolean(false);
        FrontCameraProber.Handle handle;

        ActiveCheck(AttentionCallback callback) {
            this.callback = callback;
        }
    }

    @Override
    public void onCheckAttention(AttentionCallback callback) {
        final int currentRotation = currentDisplayRotation();
        final long startMs = SystemClock.uptimeMillis();
        final ActiveCheck check = new ActiveCheck(callback);
        final ActiveCheck previous;
        final FrontCameraProber.Handle previousHandle;

        // Handle.cancel()与startProbe()均只向后台Handler投递任务、不触发同步回调，
        // 在持锁期间先取消旧探针再启动新探针，保证mHandler按先取消后启动的顺序执行，
        // 且消除onCancelAttentionCheck看到handle为null的竞态窗口。
        final boolean notifyPrevious;
        synchronized (mLock) {
            previous = mActiveCheck;
            previousHandle = previous != null ? previous.handle : null;
            notifyPrevious = previous != null && previous.responded.compareAndSet(false, true);
            if (previousHandle != null) {
                previousHandle.cancel();
            }
            mActiveCheck = check;
            check.handle = FrontCameraProber.getInstance().startProbe(
                    this,
                    CHECK_BUDGET_MS,
                    MAX_FRAMES,
                    new FrontCameraProber.Evaluator() {
                        @Override
                        public int[] preferredRotations(int sensorOrientation) {
                            return FaceSensePolicy.preferredOrderForAttention(
                                    currentRotation, sensorOrientation);
                        }

                        @Override
                        public int evaluate(FaceSenseResult r, int sensorOrientation) {
                            boolean present = FaceSensePolicy.isAttentive(
                                    r.detected,
                                    r.score,
                                    r.eyeDistanceRatio,
                                    r.yaw,
                                    r.pitch,
                                    r.roll,
                                    r.brightness);
                            return present ? ATTENTION_SUCCESS_PRESENT : -1;
                        }
                    },
                    (outcome, matchedValue, frames) -> {
                        synchronized (mLock) {
                            if (mActiveCheck == check) {
                                mActiveCheck = null;
                            }
                        }
                        if (!check.responded.compareAndSet(false, true)) {
                            return;
                        }
                        long elapsed = SystemClock.uptimeMillis() - startMs;
                        switch (outcome) {
                            case MATCHED:
                                Log.d(TAG, "attention=PRESENT frames=" + frames
                                        + " ms=" + elapsed);
                                check.callback.onSuccess(
                                        ATTENTION_SUCCESS_PRESENT, SystemClock.uptimeMillis());
                                break;
                            case NO_MATCH:
                                Log.d(TAG, "attention=ABSENT frames=" + frames
                                        + " ms=" + elapsed);
                                check.callback.onSuccess(
                                        ATTENTION_SUCCESS_ABSENT, SystemClock.uptimeMillis());
                                break;
                            case TIMED_OUT:
                                check.callback.onFailure(ATTENTION_FAILURE_TIMED_OUT);
                                break;
                            case NO_PERMISSION:
                                check.callback.onFailure(
                                        ATTENTION_FAILURE_CAMERA_PERMISSION_ABSENT);
                                break;
                            case PREEMPTED:
                                check.callback.onFailure(ATTENTION_FAILURE_PREEMPTED);
                                break;
                            case CANCELLED:
                                check.callback.onFailure(ATTENTION_FAILURE_CANCELLED);
                                break;
                            case UNAVAILABLE:
                            default:
                                check.callback.onFailure(ATTENTION_FAILURE_UNKNOWN);
                                break;
                        }
                    });
        }

        if (notifyPrevious) {
            previous.callback.onFailure(ATTENTION_FAILURE_PREEMPTED);
        }
    }

    @Override
    public void onCancelAttentionCheck(AttentionCallback callback) {
        // AttentionService每次取消都会新包一层AttentionCallback对象，不能按引用判等；
        // AttentionManagerService同时只允许一个在途请求，直接取消当前在途检查即可。
        final ActiveCheck active;
        synchronized (mLock) {
            active = mActiveCheck;
            mActiveCheck = null;
            if (active != null && active.handle != null) {
                active.handle.cancel();
            }
        }
        if (active != null) {
            if (active.responded.compareAndSet(false, true)) {
                callback.onFailure(ATTENTION_FAILURE_CANCELLED);
            }
        } else {
            callback.onFailure(ATTENTION_FAILURE_CANCELLED);
        }
    }

    @Override
    public void onDestroy() {
        final ActiveCheck active;
        synchronized (mLock) {
            active = mActiveCheck;
            mActiveCheck = null;
            if (active != null && active.handle != null) {
                active.handle.cancel();
            }
        }
        if (active != null && active.responded.compareAndSet(false, true)) {
            active.callback.onFailure(ATTENTION_FAILURE_CANCELLED);
        }
        super.onDestroy();
    }

    private int currentDisplayRotation() {
        DisplayManager dm = getSystemService(DisplayManager.class);
        if (dm != null) {
            Display display = dm.getDisplay(Display.DEFAULT_DISPLAY);
            if (display != null) {
                return display.getRotation();
            }
        }
        return Surface.ROTATION_0;
    }
}
