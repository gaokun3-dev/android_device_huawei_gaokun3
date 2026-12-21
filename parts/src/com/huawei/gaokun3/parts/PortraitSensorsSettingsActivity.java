/*
 * 传感器方向兼容（设置 → 系统）：为选定的应用按竖屏自然方向报告运动传感器坐标。
 *
 * 名单保存在Settings.Global的gaokun3_portrait_sensor_pkgs（逗号分隔的包名），默认为空。
 * crdroid-patches:patches/frameworks-base/0013经CoreSettingsObserver把它传给应用进程，
 * ActivityThread在应用启动时为名单中的应用设置GAOKUN3_PORTRAIT_SENSORS=1，Java与NDK
 * 传感器客户端据此将运动传感器和旋转矢量事件旋回竖屏自然方向坐标。
 *
 * 只列出带启动器图标的非系统应用。名单中已卸载应用的条目原样保留，重新安装后仍然生效。
 * 配置只在应用进程启动时读取，因此切换后结束该应用的进程，做法与平行视界相同（killUid，
 * 不会让应用进入停止状态）。
 */
package com.huawei.gaokun3.parts;

import android.app.ActivityManager;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.drawable.Drawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.RemoteException;
import android.os.UserHandle;
import android.provider.Settings;
import android.text.TextUtils;
import android.util.Log;

import androidx.preference.Preference;
import androidx.preference.PreferenceCategory;
import androidx.preference.SwitchPreferenceCompat;

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;
import com.android.settingslib.widget.SettingsBasePreferenceFragment;

import java.text.Collator;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class PortraitSensorsSettingsActivity extends CollapsingToolbarBaseActivity {

    private static final String TAG = "Gaokun3PortraitSensors";

    /** 与frameworks-base/0013中ActivityThread的PORTRAIT_SENSOR_PKGS相同。 */
    static final String SETTING = "gaokun3_portrait_sensor_pkgs";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (savedInstanceState == null) {
            getSupportFragmentManager().beginTransaction()
                    .replace(com.android.settingslib.collapsingtoolbar.R.id.content_frame,
                            new PortraitSensorsFragment())
                    .commit();
        }
    }

    static Set<String> readPackages(ContentResolver cr) {
        Set<String> packages = new LinkedHashSet<>();
        String value = Settings.Global.getString(cr, SETTING);
        if (!TextUtils.isEmpty(value)) {
            for (String p : value.split(",")) {
                String trimmed = p.trim();
                if (!trimmed.isEmpty()) {
                    packages.add(trimmed);
                }
            }
        }
        return packages;
    }

    static boolean writePackages(ContentResolver cr, Set<String> packages) {
        return Settings.Global.putString(cr, SETTING, String.join(",", packages));
    }

    private static final class AppEntry {
        final String packageName;
        final CharSequence label;
        final Drawable icon;

        AppEntry(String packageName, CharSequence label, Drawable icon) {
            this.packageName = packageName;
            this.label = label;
            this.icon = icon;
        }
    }

    /** 带启动器图标的非系统应用，按名称排序。读取图标较慢，在后台线程调用。 */
    private static List<AppEntry> loadApps(Context context) {
        PackageManager pm = context.getPackageManager();
        Intent launcher = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER);
        List<AppEntry> apps = new ArrayList<>();
        Set<String> seen = new HashSet<>();
        for (ResolveInfo ri : pm.queryIntentActivities(launcher, 0)) {
            if (Thread.currentThread().isInterrupted()) {
                return Collections.emptyList();
            }
            ApplicationInfo ai = ri.activityInfo.applicationInfo;
            if ((ai.flags & ApplicationInfo.FLAG_SYSTEM) != 0 || !seen.add(ai.packageName)) {
                continue;
            }
            apps.add(new AppEntry(ai.packageName, ai.loadLabel(pm), ai.loadIcon(pm)));
        }
        Collator collator = Collator.getInstance();
        apps.sort((a, b) -> collator.compare(a.label.toString(), b.label.toString()));
        return apps;
    }

    public static class PortraitSensorsFragment extends SettingsBasePreferenceFragment
            implements Preference.OnPreferenceChangeListener {

        private final ExecutorService mExecutor = Executors.newSingleThreadExecutor();
        private final Handler mHandler = new Handler(Looper.getMainLooper());
        private PreferenceCategory mApps;

        @Override
        public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
            setPreferencesFromResource(R.xml.portrait_sensors_prefs, rootKey);
            mApps = findPreference("portrait_sensors_apps");
            Context app = requireContext().getApplicationContext();
            mExecutor.execute(() -> {
                List<AppEntry> apps = loadApps(app);
                if (!Thread.currentThread().isInterrupted()) {
                    mHandler.post(() -> showApps(apps));
                }
            });
        }

        @Override
        public void onDestroy() {
            mExecutor.shutdownNow();
            mHandler.removeCallbacksAndMessages(null);
            super.onDestroy();
        }

        private void showApps(List<AppEntry> apps) {
            if (!isAdded()) {
                return;
            }
            Context context = getPreferenceManager().getContext();
            Set<String> enabled = readPackages(context.getContentResolver());
            mApps.removeAll();
            if (apps.isEmpty()) {
                Preference none = new Preference(context);
                none.setTitle(R.string.portrait_sensors_no_apps);
                none.setSelectable(false);
                mApps.addPreference(none);
                return;
            }
            for (AppEntry entry : apps) {
                SwitchPreferenceCompat p = new SwitchPreferenceCompat(context);
                p.setKey(entry.packageName);
                p.setTitle(entry.label);
                p.setIcon(entry.icon);
                p.setPersistent(false);
                p.setChecked(enabled.contains(entry.packageName));
                p.setOnPreferenceChangeListener(this);
                mApps.addPreference(p);
            }
        }

        @Override
        public boolean onPreferenceChange(Preference preference, Object newValue) {
            Context context = requireContext();
            ContentResolver cr = context.getContentResolver();
            String packageName = preference.getKey();
            boolean enabled = Boolean.TRUE.equals(newValue);
            // 每次重新读取，保留名单中未列出（已卸载）的应用。
            Set<String> packages = readPackages(cr);
            if (enabled) {
                packages.add(packageName);
            } else {
                packages.remove(packageName);
            }
            try {
                if (!writePackages(cr, packages)) {
                    Log.w(TAG, "Could not write " + SETTING);
                    return false;
                }
            } catch (RuntimeException e) {
                Log.w(TAG, "Could not write " + SETTING, e);
                return false;
            }
            try {
                int uid = context.getPackageManager().getPackageUid(packageName, 0);
                ActivityManager.getService().killUid(UserHandle.getAppId(uid), UserHandle.USER_ALL,
                        "portrait sensors " + (enabled ? "enabled" : "disabled"));
            } catch (PackageManager.NameNotFoundException | RemoteException e) {
                Log.w(TAG, "Could not stop " + packageName, e);
            }
            return true;
        }
    }
}
