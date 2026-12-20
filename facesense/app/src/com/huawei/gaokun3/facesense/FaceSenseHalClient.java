// SPDX-License-Identifier: Apache-2.0
package com.huawei.gaokun3.facesense;

import android.os.IBinder;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.util.Log;

import vendor.gaokun3.facesense.FaceSenseResult;
import vendor.gaokun3.facesense.IFaceSense;

/**
 * vendor.gaokun3.facesense.IFaceSense/default的Binder客户端封装。
 * 使用非阻塞checkService按需获取代理，避免vendor进程重启时阻塞系统回调；
 * 每个Binder实例绑定独立DeathRecipient，避免旧实例延迟死亡通知清除已重连的新代理。
 */
final class FaceSenseHalClient {
    private static final String TAG = "Gaokun3FaceSense";
    private static final String SERVICE_NAME = IFaceSense.DESCRIPTOR + "/default";

    private static final FaceSenseHalClient INSTANCE = new FaceSenseHalClient();

    private static final class Binding {
        final IBinder binder;
        final IFaceSense service;
        final IBinder.DeathRecipient deathRecipient;

        Binding(IBinder binder, IFaceSense service, IBinder.DeathRecipient deathRecipient) {
            this.binder = binder;
            this.service = service;
            this.deathRecipient = deathRecipient;
        }
    }

    private final Object mLock = new Object();
    private Binding mBinding;

    private FaceSenseHalClient() {}

    static FaceSenseHalClient getInstance() {
        return INSTANCE;
    }

    private void unlinkLocked() {
        if (mBinding != null) {
            try {
                mBinding.binder.unlinkToDeath(mBinding.deathRecipient, 0);
            } catch (RuntimeException ignored) {
            }
            mBinding = null;
        }
    }

    private void clearIfMatches(IBinder expected) {
        synchronized (mLock) {
            if (mBinding != null && mBinding.binder == expected) {
                unlinkLocked();
            }
        }
    }

    private Binding getBinding() {
        synchronized (mLock) {
            if (mBinding != null) {
                if (mBinding.binder.isBinderAlive()) {
                    return mBinding;
                }
                unlinkLocked();
            }
            IBinder binder;
            try {
                binder = ServiceManager.checkService(SERVICE_NAME);
            } catch (RuntimeException e) {
                Log.w(TAG, "checkService failed: " + e.getMessage());
                return null;
            }
            if (binder == null) {
                Log.w(TAG, "IFaceSense service not registered");
                return null;
            }
            IFaceSense proxy = IFaceSense.Stub.asInterface(binder);
            if (proxy == null) {
                return null;
            }
            final IBinder target = binder;
            final IBinder.DeathRecipient recipient = () -> clearIfMatches(target);
            try {
                binder.linkToDeath(recipient, 0);
            } catch (RemoteException | RuntimeException e) {
                Log.w(TAG, "IFaceSense linkToDeath failed: " + e.getMessage());
                return null;
            }
            mBinding = new Binding(binder, proxy, recipient);
            return mBinding;
        }
    }

    /** 非阻塞检查IFaceSense服务是否在线，避免服务缺失时无谓打开前置相机。 */
    boolean isAvailable() {
        return getBinding() != null;
    }

    FaceSenseResult detectFace(FaceSensePolicy.PackedI420 frame, int[] preferredRotations) {
        Binding binding = getBinding();
        if (binding == null) {
            return null;
        }
        try {
            return binding.service.detectFace(
                    frame.width, frame.height, frame.data, preferredRotations);
        } catch (RemoteException e) {
            Log.w(TAG, "IFaceSense.detectFace failed: " + e.getMessage());
            clearIfMatches(binding.binder);
            return null;
        } catch (RuntimeException e) {
            Log.w(TAG, "IFaceSense.detectFace runtime error: " + e.getMessage());
            return null;
        }
    }
}
