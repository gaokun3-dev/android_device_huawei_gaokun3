// SPDX-License-Identifier: Apache-2.0
package com.huawei.gaokun3.facesense;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.util.Range;
import android.util.Size;

import java.util.Collections;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicBoolean;

import vendor.gaokun3.facesense.FaceSenseResult;

/**
 * 串行化的前置相机短时探针：由AttentionService与RotationResolverService共用，
 * 同一时间只允许一次探针打开前摄，检出符合条件的人脸后先回调结果再释放相机，
 * 并将IFaceSense跨进程推理置于独立单线程，避免阻塞取消、超时与前摄抢占回调。
 */
final class FrontCameraProber {
    private static final String TAG = "Gaokun3FaceSense";

    enum Outcome {
        MATCHED,
        NO_MATCH,
        TIMED_OUT,
        NO_PERMISSION,
        PREEMPTED,
        CANCELLED,
        UNAVAILABLE,
    }

    interface Evaluator {
        int[] preferredRotations(int sensorOrientation);

        /** 返回非负值表示命中并立即结束探针；返回-1表示继续尝试下一帧。 */
        int evaluate(FaceSenseResult result, int sensorOrientation);
    }

    interface Listener {
        void onComplete(Outcome outcome, int matchedValue, int framesChecked);
    }

    interface Handle {
        void cancel();
    }

    private static final FrontCameraProber INSTANCE = new FrontCameraProber();

    private final HandlerThread mThread;
    private final Handler mHandler;
    private final Executor mExecutor;
    private final HandlerThread mInferThread;
    private final Handler mInferHandler;

    // 仅在mHandler线程访问。
    private ActiveProbe mActive;
    // openCamera()正常返回后至收到onOpened/onDisconnected/onError期间非空，防止自身重叠打开。
    private ActiveProbe mOpening;
    // 前一次探针已结束但仍在等待其openCamera回调关闭旧CameraDevice时，暂存至多一个待启动探针。
    private ActiveProbe mDeferredStart;

    private FrontCameraProber() {
        mThread = new HandlerThread("Gaokun3FaceSenseCam");
        mThread.start();
        mHandler = new Handler(mThread.getLooper());
        mExecutor = mHandler::post;

        mInferThread = new HandlerThread("Gaokun3FaceSenseInfer");
        mInferThread.start();
        mInferHandler = new Handler(mInferThread.getLooper());
    }

    static FrontCameraProber getInstance() {
        return INSTANCE;
    }

    /** 严格异步启动探针：永不在调用线程内同步触发listener，可安全在外部持锁期间调用。 */
    Handle startProbe(
            Context context, long budgetMs, int maxFrames, Evaluator evaluator, Listener listener) {
        final Context appContext = context.getApplicationContext();
        final long deadlineUptimeMs = SystemClock.uptimeMillis() + Math.max(0L, budgetMs);
        final ActiveProbe probe =
                new ActiveProbe(appContext, deadlineUptimeMs, maxFrames, evaluator, listener);
        mHandler.post(() -> startOnThread(probe));
        return () -> {
            probe.cancelled.set(true);
            mHandler.post(() -> cancelOnThread(probe));
        };
    }

    private void startOnThread(ActiveProbe probe) {
        if (probe.finished || probe.cancelled.get()) {
            finishDetached(probe, Outcome.CANCELLED, -1);
            return;
        }
        if (SystemClock.uptimeMillis() >= probe.deadlineUptimeMs) {
            finishDetached(probe, Outcome.TIMED_OUT, -1);
            return;
        }
        if (mActive != null) {
            // 已有另一路探针占用前摄，避免强抢或重复打开。
            finishDetached(probe, Outcome.PREEMPTED, -1);
            return;
        }
        if (mOpening != null) {
            // 上一次探针在openCamera期间被取消/超时，等待其回调关闭旧设备后再启动。
            if (mDeferredStart != null) {
                if (mDeferredStart.cancelled.get()) {
                    clearDeferred(mDeferredStart, Outcome.CANCELLED);
                } else if (SystemClock.uptimeMillis() >= mDeferredStart.deadlineUptimeMs) {
                    clearDeferred(mDeferredStart, Outcome.TIMED_OUT);
                } else {
                    finishDetached(probe, Outcome.PREEMPTED, -1);
                    return;
                }
            }
            mDeferredStart = probe;
            probe.timeoutTask = () -> {
                if (mDeferredStart == probe) {
                    clearDeferred(probe, Outcome.TIMED_OUT);
                }
            };
            mHandler.postAtTime(probe.timeoutTask, probe.deadlineUptimeMs);
            return;
        }
        if (probe.context.checkSelfPermission(Manifest.permission.CAMERA)
                != PackageManager.PERMISSION_GRANTED) {
            finishDetached(probe, Outcome.NO_PERMISSION, -1);
            return;
        }
        if (!FaceSenseHalClient.getInstance().isAvailable()) {
            finishDetached(probe, Outcome.UNAVAILABLE, -1);
            return;
        }
        CameraManager cm = probe.context.getSystemService(CameraManager.class);
        if (cm == null) {
            finishDetached(probe, Outcome.UNAVAILABLE, -1);
            return;
        }
        FrontCameraInfo info = findFrontCamera(cm);
        if (info == null) {
            Log.w(TAG, "No usable front camera found");
            finishDetached(probe, Outcome.UNAVAILABLE, -1);
            return;
        }

        mActive = probe;
        probe.sensorOrientation = info.sensorOrientation;
        try {
            probe.preferredRotations = probe.evaluator.preferredRotations(info.sensorOrientation);
        } catch (RuntimeException e) {
            Log.w(TAG, "preferredRotations failed: " + e.getMessage());
            finishActive(probe, Outcome.UNAVAILABLE, -1);
            return;
        }
        probe.aeFpsRange = info.aeFpsRange;
        probe.timeoutTask = () -> {
            if (mActive == probe && !probe.finished) {
                Outcome out = probe.framesChecked > 0 ? Outcome.NO_MATCH : Outcome.TIMED_OUT;
                finishActive(probe, out, -1);
            }
        };
        mHandler.postAtTime(probe.timeoutTask, probe.deadlineUptimeMs);

        try {
            probe.reader = ImageReader.newInstance(
                    info.size.getWidth(), info.size.getHeight(), ImageFormat.YUV_420_888, 3);
            probe.reader.setOnImageAvailableListener(reader -> onImage(probe, reader), mHandler);
            cm.openCamera(info.cameraId, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    if (mOpening == probe) {
                        mOpening = null;
                    }
                    if (mActive != probe || probe.finished || probe.cancelled.get()) {
                        closeQuietly(camera);
                        if (mActive == probe && !probe.finished) {
                            finishActive(probe, Outcome.CANCELLED, -1);
                        }
                        maybeStartDeferred();
                        return;
                    }
                    probe.device = camera;
                    startSession(probe);
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                    if (mOpening == probe) {
                        mOpening = null;
                    }
                    closeQuietly(camera);
                    if (probe.device == camera) {
                        probe.device = null;
                    }
                    finishActive(probe, Outcome.PREEMPTED, -1);
                    maybeStartDeferred();
                }

                @Override
                public void onError(CameraDevice camera, int error) {
                    if (mOpening == probe) {
                        mOpening = null;
                    }
                    Log.w(TAG, "Front camera error: " + error);
                    closeQuietly(camera);
                    if (probe.device == camera) {
                        probe.device = null;
                    }
                    Outcome out = (error == ERROR_CAMERA_IN_USE || error == ERROR_MAX_CAMERAS_IN_USE
                            || error == ERROR_CAMERA_DISABLED)
                            ? Outcome.PREEMPTED
                            : Outcome.UNAVAILABLE;
                    finishActive(probe, out, -1);
                    maybeStartDeferred();
                }
            }, mHandler);
            // 仅在openCamera正常返回后标记mOpening，确保同步异常不会导致状态永久卡住。
            mOpening = probe;
            if (probe.cancelled.get()) {
                finishActive(probe, Outcome.CANCELLED, -1);
            }
        } catch (CameraAccessException e) {
            Log.w(TAG, "openCamera failed: reason=" + e.getReason());
            int r = e.getReason();
            Outcome out = (r == CameraAccessException.CAMERA_IN_USE
                    || r == CameraAccessException.MAX_CAMERAS_IN_USE
                    || r == CameraAccessException.CAMERA_DISABLED)
                    ? Outcome.PREEMPTED
                    : Outcome.UNAVAILABLE;
            finishActive(probe, out, -1);
        } catch (SecurityException e) {
            Log.w(TAG, "openCamera denied: " + e.getMessage());
            finishActive(probe, Outcome.NO_PERMISSION, -1);
        } catch (RuntimeException e) {
            Log.w(TAG, "openCamera runtime failure: " + e.getMessage());
            finishActive(probe, Outcome.UNAVAILABLE, -1);
        }
    }

    private void startSession(ActiveProbe probe) {
        if (probe.device == null || probe.reader == null) {
            finishActive(probe, Outcome.UNAVAILABLE, -1);
            return;
        }
        try {
            OutputConfiguration output = new OutputConfiguration(probe.reader.getSurface());
            SessionConfiguration config = new SessionConfiguration(
                    SessionConfiguration.SESSION_REGULAR,
                    Collections.singletonList(output),
                    mExecutor,
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession session) {
                            if (mActive != probe || probe.finished || probe.cancelled.get()
                                    || probe.device == null || probe.reader == null) {
                                closeQuietly(session);
                                if (mActive == probe && !probe.finished) {
                                    finishActive(probe, Outcome.CANCELLED, -1);
                                }
                                return;
                            }
                            probe.session = session;
                            try {
                                CaptureRequest.Builder req = probe.device.createCaptureRequest(
                                        CameraDevice.TEMPLATE_PREVIEW);
                                req.addTarget(probe.reader.getSurface());
                                if (probe.aeFpsRange != null) {
                                    req.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE,
                                            probe.aeFpsRange);
                                }
                                session.setRepeatingRequest(req.build(), null, mHandler);
                            } catch (CameraAccessException e) {
                                Log.w(TAG, "setRepeatingRequest failed: " + e.getMessage());
                                finishActive(probe, Outcome.UNAVAILABLE, -1);
                            } catch (SecurityException e) {
                                Log.w(TAG, "setRepeatingRequest denied: " + e.getMessage());
                                finishActive(probe, Outcome.NO_PERMISSION, -1);
                            } catch (RuntimeException e) {
                                Log.w(TAG, "setRepeatingRequest error: " + e.getMessage());
                                finishActive(probe, Outcome.UNAVAILABLE, -1);
                            }
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession session) {
                            Log.w(TAG, "Capture session configure failed");
                            closeQuietly(session);
                            finishActive(probe, Outcome.UNAVAILABLE, -1);
                        }
                    });
            probe.device.createCaptureSession(config);
        } catch (CameraAccessException e) {
            Log.w(TAG, "createCaptureSession failed: " + e.getMessage());
            finishActive(probe, Outcome.UNAVAILABLE, -1);
        } catch (SecurityException e) {
            Log.w(TAG, "createCaptureSession denied: " + e.getMessage());
            finishActive(probe, Outcome.NO_PERMISSION, -1);
        } catch (RuntimeException e) {
            Log.w(TAG, "createCaptureSession error: " + e.getMessage());
            finishActive(probe, Outcome.UNAVAILABLE, -1);
        }
    }

    private void onImage(ActiveProbe probe, ImageReader reader) {
        if (mActive != probe || probe.finished || probe.cancelled.get()) {
            return;
        }
        Image image = null;
        FaceSensePolicy.PackedI420 packed = null;
        try {
            image = reader.acquireLatestImage();
            if (image == null || mActive != probe || probe.finished || probe.cancelled.get()) {
                return;
            }
            Image.Plane[] planes = image.getPlanes();
            if (planes == null || planes.length < 3 || planes[0].getPixelStride() != 1) {
                return;
            }
            packed = FaceSensePolicy.packI420(
                    image.getWidth(),
                    image.getHeight(),
                    planes[0].getBuffer(),
                    planes[0].getRowStride(),
                    planes[1].getBuffer(),
                    planes[1].getRowStride(),
                    planes[1].getPixelStride(),
                    planes[2].getBuffer(),
                    planes[2].getRowStride(),
                    planes[2].getPixelStride());
        } catch (RuntimeException e) {
            Log.w(TAG, "Failed to read YUV image: " + e.getMessage());
            return;
        } finally {
            if (image != null) {
                try {
                    image.close();
                } catch (RuntimeException ignored) {
                }
            }
        }
        if (packed == null || mActive != probe || probe.finished || probe.cancelled.get()) {
            return;
        }
        if (probe.inferInFlight) {
            // 仅保留最新一帧供当前推理结束后立即处理，避免推理队列堆积。
            probe.pendingFrame = packed;
            return;
        }
        dispatchInference(probe, packed);
    }

    private void dispatchInference(ActiveProbe probe, FaceSensePolicy.PackedI420 packed) {
        probe.inferInFlight = true;
        final int[] rotations = probe.preferredRotations;
        mInferHandler.post(() -> {
            if (probe.cancelled.get()) {
                mHandler.post(() -> onInferenceDone(probe, null, true));
                return;
            }
            FaceSenseResult result = null;
            try {
                result = FaceSenseHalClient.getInstance().detectFace(packed, rotations);
            } catch (RuntimeException e) {
                Log.w(TAG, "Inference dispatch failed: " + e.getMessage());
            }
            final FaceSenseResult finalResult = result;
            mHandler.post(() -> onInferenceDone(probe, finalResult, false));
        });
    }

    private void onInferenceDone(
            ActiveProbe probe, FaceSenseResult result, boolean skippedBecauseCancelled) {
        probe.inferInFlight = false;
        if (mActive != probe || probe.finished) {
            probe.pendingFrame = null;
            return;
        }
        if (skippedBecauseCancelled || probe.cancelled.get()) {
            finishActive(probe, Outcome.CANCELLED, -1);
            return;
        }
        if (result == null) {
            finishActive(probe, Outcome.UNAVAILABLE, -1);
            return;
        }
        if (result.status == FaceSenseResult.STATUS_BUSY) {
            finishActive(probe, Outcome.PREEMPTED, -1);
            return;
        }
        if (result.status != FaceSenseResult.STATUS_OK) {
            finishActive(probe, Outcome.UNAVAILABLE, -1);
            return;
        }

        probe.framesChecked++;
        int matched;
        try {
            matched = probe.evaluator.evaluate(result, probe.sensorOrientation);
        } catch (RuntimeException e) {
            Log.w(TAG, "Evaluator failed: " + e.getMessage());
            finishActive(probe, Outcome.UNAVAILABLE, -1);
            return;
        }
        if (matched >= 0) {
            finishActive(probe, Outcome.MATCHED, matched);
            return;
        }
        if (probe.framesChecked >= probe.maxFrames
                || SystemClock.uptimeMillis() >= probe.deadlineUptimeMs) {
            finishActive(probe, Outcome.NO_MATCH, -1);
            return;
        }
        if (probe.pendingFrame != null) {
            FaceSensePolicy.PackedI420 next = probe.pendingFrame;
            probe.pendingFrame = null;
            dispatchInference(probe, next);
        }
    }

    private void cancelOnThread(ActiveProbe probe) {
        if (probe.finished) {
            return;
        }
        if (mDeferredStart == probe) {
            clearDeferred(probe, Outcome.CANCELLED);
            return;
        }
        if (mActive == probe) {
            finishActive(probe, Outcome.CANCELLED, -1);
        } else {
            finishDetached(probe, Outcome.CANCELLED, -1);
        }
    }

    private void clearDeferred(ActiveProbe probe, Outcome outcome) {
        if (mDeferredStart == probe) {
            mDeferredStart = null;
        }
        if (probe.timeoutTask != null) {
            mHandler.removeCallbacks(probe.timeoutTask);
            probe.timeoutTask = null;
        }
        finishDetached(probe, outcome, -1);
    }

    private void maybeStartDeferred() {
        if (mActive != null || mOpening != null || mDeferredStart == null) {
            return;
        }
        ActiveProbe next = mDeferredStart;
        mDeferredStart = null;
        if (next.timeoutTask != null) {
            mHandler.removeCallbacks(next.timeoutTask);
            next.timeoutTask = null;
        }
        startOnThread(next);
    }

    private void finishDetached(ActiveProbe probe, Outcome outcome, int matchedValue) {
        if (probe.finished) {
            return;
        }
        probe.finished = true;
        probe.cancelled.set(true);
        probe.pendingFrame = null;
        try {
            probe.notifyListener(outcome, matchedValue);
        } catch (RuntimeException e) {
            Log.w(TAG, "Probe listener threw: " + e.getMessage());
        }
    }

    private void finishActive(ActiveProbe probe, Outcome outcome, int matchedValue) {
        if (probe.finished) {
            return;
        }
        probe.finished = true;
        probe.cancelled.set(true);
        probe.pendingFrame = null;
        if (probe.timeoutTask != null) {
            mHandler.removeCallbacks(probe.timeoutTask);
            probe.timeoutTask = null;
        }
        try {
            // 先发送结果再同步关闭相机，避免CameraDevice.close()等待驱动停流拖过RotationResolver 700 ms时限；
            // 关闭完成前mActive保持非空，且外部startProbe均排在mHandler之后，不会重入争抢相机。
            probe.notifyListener(outcome, matchedValue);
        } catch (RuntimeException e) {
            Log.w(TAG, "Probe listener threw: " + e.getMessage());
        } finally {
            teardownCamera(probe);
            if (mActive == probe) {
                mActive = null;
            }
            maybeStartDeferred();
        }
    }

    private static void teardownCamera(ActiveProbe probe) {
        // Java CameraDevice.close()会直接停止重复请求并关闭会话，无需额外同步stopRepeating/abortCaptures；
        // 先关CameraDevice再关ImageReader，避免相机HAL写向已销毁Surface。
        if (probe.device != null) {
            CameraDevice d = probe.device;
            probe.device = null;
            probe.session = null;
            closeQuietly(d);
        } else if (probe.session != null) {
            CameraCaptureSession s = probe.session;
            probe.session = null;
            closeQuietly(s);
        }
        if (probe.reader != null) {
            ImageReader r = probe.reader;
            probe.reader = null;
            closeQuietly(r);
        }
    }

    private static void closeQuietly(CameraDevice device) {
        try {
            device.close();
        } catch (RuntimeException ignored) {
        }
    }

    private static void closeQuietly(CameraCaptureSession session) {
        try {
            session.close();
        } catch (RuntimeException ignored) {
        }
    }

    private static void closeQuietly(ImageReader reader) {
        try {
            reader.close();
        } catch (RuntimeException ignored) {
        }
    }

    private static final class FrontCameraInfo {
        final String cameraId;
        final int sensorOrientation;
        final Size size;
        final Range<Integer> aeFpsRange;

        FrontCameraInfo(
                String cameraId, int sensorOrientation, Size size, Range<Integer> aeFpsRange) {
            this.cameraId = cameraId;
            this.sensorOrientation = sensorOrientation;
            this.size = size;
            this.aeFpsRange = aeFpsRange;
        }
    }

    private static FrontCameraInfo findFrontCamera(CameraManager cm) {
        try {
            for (String id : cm.getCameraIdList()) {
                CameraCharacteristics c = cm.getCameraCharacteristics(id);
                Integer facing = c.get(CameraCharacteristics.LENS_FACING);
                if (facing == null || facing != CameraCharacteristics.LENS_FACING_FRONT) {
                    continue;
                }
                StreamConfigurationMap map =
                        c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
                if (map == null) {
                    continue;
                }
                Size size = chooseSize(map.getOutputSizes(ImageFormat.YUV_420_888));
                if (size == null) {
                    continue;
                }
                Integer orient = c.get(CameraCharacteristics.SENSOR_ORIENTATION);
                int sensorOrient = orient != null ? orient : 0;
                Range<Integer> fps = chooseFpsRange(
                        c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES));
                return new FrontCameraInfo(id, sensorOrient, size, fps);
            }
        } catch (CameraAccessException | RuntimeException e) {
            Log.w(TAG, "Failed to query front camera: " + e.getMessage());
        }
        return null;
    }

    private static Size chooseSize(Size[] sizes) {
        if (sizes == null || sizes.length == 0) return null;
        // 优先选用不小于320x240且面积最小的YUV输出（本机前摄为640x480或320x240）。
        Size bestSmall = null;
        Size largestValid = null;
        for (Size s : sizes) {
            int w = s.getWidth(), h = s.getHeight();
            if (w < FaceSensePolicy.MIN_DIM || h < FaceSensePolicy.MIN_DIM) continue;
            if (largestValid == null
                    || (long) w * h > (long) largestValid.getWidth() * largestValid.getHeight()) {
                largestValid = s;
            }
            if (w >= 320 && h >= 240) {
                if (bestSmall == null
                        || (long) w * h < (long) bestSmall.getWidth() * bestSmall.getHeight()) {
                    bestSmall = s;
                }
            }
        }
        return bestSmall != null ? bestSmall : largestValid;
    }

    private static Range<Integer> chooseFpsRange(Range<Integer>[] ranges) {
        if (ranges == null) return null;
        // 与face/Camera.cpp一致：优先[15, 30]，暗光下允许放宽曝光时长。
        for (Range<Integer> r : ranges) {
            if (r.getLower() == 15 && r.getUpper() == 30) {
                return r;
            }
        }
        return null;
    }

    private static final class ActiveProbe {
        final Context context;
        final long deadlineUptimeMs;
        final int maxFrames;
        final Evaluator evaluator;
        final Listener listener;
        final AtomicBoolean cancelled = new AtomicBoolean(false);

        int sensorOrientation;
        int[] preferredRotations;
        Range<Integer> aeFpsRange;
        Runnable timeoutTask;
        ImageReader reader;
        CameraDevice device;
        CameraCaptureSession session;
        int framesChecked;
        boolean inferInFlight;
        FaceSensePolicy.PackedI420 pendingFrame;
        boolean finished;

        ActiveProbe(
                Context context,
                long deadlineUptimeMs,
                int maxFrames,
                Evaluator evaluator,
                Listener listener) {
            this.context = context;
            this.deadlineUptimeMs = deadlineUptimeMs;
            this.maxFrames = maxFrames;
            this.evaluator = evaluator;
            this.listener = listener;
        }

        void notifyListener(Outcome outcome, int matchedValue) {
            listener.onComplete(outcome, matchedValue, framesChecked);
        }
    }
}
