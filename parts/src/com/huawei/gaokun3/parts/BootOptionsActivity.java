/*
 * 启动选项页：默认系统、重启到其他系统，以及其他重启选项（重启到引导菜单、重启到Recovery、重启到Fastboot）。
 *
 * 按boot_control HAL（boot_control/Bli.cpp、Gk3Boot.cpp）导出的vendor.gaokun3.bootentry.*属性决定显示哪些项：
 * - bli：外层启动管理器支持Boot Loader Interface（导出了LoaderEntrySelected）；为0时只可能显示Recovery与Fastboot。
 * - self：这次启动的条目ID；android：迁移清理删掉了self所指的条目时gk3-android.conf的ID。两者都算Android。
 * - entries、entry.<i>：外层菜单里的条目ID（LoaderEntries，原顺序）。
 * - menu_ok、oneshot_ok、default_ok：外层支持"下次开机显示菜单"、"只启动一次"、"默认项"。
 * - default、default_index：当前的LoaderEntryDefault与它在entry.<i>里的序号（不在为-1）；default为空时默认项由
 *   外层自己的配置决定。
 * - recovery：gk3boot开启了BCB分派，"重启到Recovery"可用（重启时写BCB boot-recovery，由第二级进Recovery）。
 * - executor：第二级带执行端，"重启到Fastboot"可用（重启时写BCB bootonce-bootloader，由第二级进执行端）。
 *
 * 请求（menu、oneshot_<i>、default_<i>、default_android、default_clear）：本应用属于system_app（coredomain），
 * 不能写vendor属性，因此写入system_prop的sys.gaokun3.bootreq，经HAL的rc由vendor_init转发至
 * vendor.gaokun3.bootentry.request并触发ring；HAL通过vendor.gaokun3.bootentry.ack返回
 * "<请求>:<ok|error:原因>:<pid>-<序号>"。每次请求前先置为none，确保连续发起相同请求时仍能触发init属性条件。
 * menu与oneshot_<i>由HAL只写变量，成功后由本页重启。Android有待办（系统更新的新槽还在验证、BCB有待执行的请求）时
 * HAL拒绝oneshot_<i>（error:android-pending）。
 * 页面本身在manifest中默认停用，由BootEntryNotifier按anyAvailable()启用或停用。
 */
package com.huawei.gaokun3.parts;

import android.app.AlertDialog;
import android.content.Context;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.os.SystemProperties;
import android.text.TextUtils;
import android.util.Log;
import android.widget.Toast;

import androidx.preference.ListPreference;
import androidx.preference.Preference;
import androidx.preference.PreferenceCategory;

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;
import com.android.settingslib.widget.SettingsBasePreferenceFragment;

import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

public class BootOptionsActivity extends CollapsingToolbarBaseActivity {

    static final String TAG = "Gaokun3BootOptions";

    static final String PREFIX = "vendor.gaokun3.bootentry.";
    static final String PROP_ACK = PREFIX + "ack";
    /** system_prop：HAL的rc按字面值转发menu、oneshot_<i>、default_<i>、default_android、default_clear。 */
    static final String PROP_REQUEST = "sys.gaokun3.bootreq";
    /** 与HAL的kMaxEntries、rc里oneshot_<i>、default_<i>的触发器数目相同。 */
    static final int MAX_ENTRIES = 16;

    private static final long ACK_TIMEOUT_MS = 5000;
    private static final long ACK_POLL_MS = 100;
    /**
     * 进程级请求状态（均在主线程读写）：避免Activity销毁或配置变更中断正在写非易失EFI变量的
     * menu/oneshot_<i>轮询，导致变量已写入却不再执行重启。
     */
    private static final Handler sHandler = new Handler(Looper.getMainLooper());
    private static boolean sBusy;
    private static WeakReference<BootOptionsFragment> sActiveFragment;

    static String prop(String key) {
        return SystemProperties.get(PREFIX + key, "");
    }

    static boolean on(String key) {
        return "1".equals(prop(key));
    }

    /** 与boot_control/Bli.cpp的SameId()对齐：外层条目ID按ASCII不区分大小写比对。 */
    static boolean sameId(String a, String b) {
        return !TextUtils.isEmpty(a) && !TextUtils.isEmpty(b) && a.equalsIgnoreCase(b);
    }

    /** 外层菜单里的条目（entry.<i>，下标即请求里的序号）。 */
    static List<String> entries() {
        List<String> out = new ArrayList<>();
        int n;
        try {
            n = Integer.parseInt(prop("entries"));
        } catch (NumberFormatException e) {
            n = 0;
        }
        for (int i = 0; i < Math.min(n, MAX_ENTRIES); i++) {
            out.add(prop("entry." + i));
        }
        return out;
    }

    /** 这个条目是不是Android自己：这次启动的条目，或迁移清理之后gk3-android.conf的ID。 */
    static boolean isAndroid(String id) {
        return sameId(id, prop("self")) || sameId(id, prop("android"));
    }

    /** 外层菜单里除Android外是否还有条目可以"只启动一次"。 */
    static boolean hasOther(List<String> ids) {
        for (String id : ids) {
            if (!TextUtils.isEmpty(id) && !isAndroid(id)) {
                return true;
            }
        }
        return false;
    }

    /** 是否支持重启到Recovery：优先读HAL导出的recovery属性，旧版HAL未导出时回落至executor。 */
    static boolean recoveryAvailable() {
        String r = prop("recovery");
        if (!TextUtils.isEmpty(r)) {
            return "1".equals(r);
        }
        return on("executor");
    }

    /** 是否存在任意可用项（供BootEntryNotifier决定是否启用本页）。 */
    static boolean anyAvailable() {
        if (on("executor") || recoveryAvailable()) {
            return true;
        }
        if (!on("bli")) {
            return false;
        }
        return on("menu_ok") || on("default_ok") || (on("oneshot_ok") && hasOther(entries()));
    }

    static boolean isWindowsId(String id) {
        return !TextUtils.isEmpty(id) && id.toLowerCase(Locale.ROOT).contains("windows");
    }

    static int countWindows(List<String> ids) {
        int n = 0;
        for (String id : ids) {
            if (!TextUtils.isEmpty(id) && !isAndroid(id) && isWindowsId(id)) {
                n++;
            }
        }
        return n;
    }

    /** 条目的显示名称：Android按文案；仅存在一个含windows的非Android条目时简称为Windows，多个时保留原始ID。 */
    static String label(Context c, String id, boolean singleWindows) {
        if (isAndroid(id)) {
            return c.getString(R.string.boot_options_os_android);
        }
        if (singleWindows && isWindowsId(id)) {
            return c.getString(R.string.boot_options_os_windows);
        }
        return id;
    }

    private static void notifyActiveFragment() {
        BootOptionsFragment f = sActiveFragment != null ? sActiveFragment.get() : null;
        if (f != null && f.isAdded()) {
            f.refresh();
        }
    }

    private static void toast(Context app, String s) {
        Toast.makeText(app, s, Toast.LENGTH_LONG).show();
    }

    private static void rebootNow(Context app, String reason) {
        // 本应用使用平台签名（Android.bp中certificate: "platform"），具备signature级的REBOOT与RECOVERY权限。
        PowerManager pm = app.getSystemService(PowerManager.class);
        if (pm == null) {
            Log.e(TAG, "reboot(" + reason + "): PowerManager unavailable");
            sBusy = false;
            toast(app, app.getString(R.string.boot_options_failed, "reboot"));
            notifyActiveFragment();
            return;
        }
        try {
            Log.i(TAG, "reboot(" + reason + ")");
            if ("recovery".equals(reason)) {
                // 普通reboot("recovery")会落入ShutdownThread的恢复出厂弹窗；改用crDroid提供的rebootCustom
                // 走SystemUI关机界面显示“重新启动到恢复模式”，底层仍写入BCB boot-recovery。
                pm.rebootCustom(reason);
            } else {
                pm.reboot(reason);
            }
        } catch (RuntimeException e) {
            Log.e(TAG, "reboot(" + reason + ") failed", e);
            sBusy = false;
            toast(app, app.getString(R.string.boot_options_failed, "reboot"));
            notifyActiveFragment();
        }
    }

    /** 直接重启到指定目标（如bootloader），保持忙碌直至系统关机。 */
    private static void startReboot(Context context, String reason) {
        if (sBusy) {
            return;
        }
        sBusy = true;
        notifyActiveFragment();
        rebootNow(context.getApplicationContext(), reason);
    }

    /** 发送启动请求并轮询回执；thenReboot为true时在成功后执行普通重启。 */
    private static void startRequest(Context context, String req, boolean thenReboot) {
        if (sBusy) {
            return;
        }
        final Context app = context.getApplicationContext();
        sBusy = true;
        notifyActiveFragment();
        final String before = SystemProperties.get(PROP_ACK, "");
        try {
            SystemProperties.set(PROP_REQUEST, "none");
            SystemProperties.set(PROP_REQUEST, req);
        } catch (RuntimeException e) {
            Log.e(TAG, "request " + req + ": failed to set " + PROP_REQUEST, e);
            sBusy = false;
            toast(app, app.getString(R.string.boot_options_failed, "setprop"));
            notifyActiveFragment();
            return;
        }
        final long t0 = SystemClock.elapsedRealtime();
        sHandler.post(new Runnable() {
            @Override
            public void run() {
                String ack = SystemProperties.get(PROP_ACK, "");
                if (!ack.equals(before) && ack.startsWith(req + ":")) {
                    String rest = ack.substring(req.length() + 1);
                    int last = rest.lastIndexOf(':');
                    String result = last > 0 ? rest.substring(0, last) : rest;
                    Log.i(TAG, "request " + req + " -> " + result);
                    if ("ok".equals(result)) {
                        if (thenReboot) {
                            rebootNow(app, null);
                        } else {
                            sBusy = false;
                            toast(app, app.getString(R.string.boot_options_default_saved));
                            notifyActiveFragment();
                        }
                    } else if ("error:android-pending".equals(result)) {
                        sBusy = false;
                        toast(app, app.getString(R.string.boot_options_android_pending));
                        notifyActiveFragment();
                    } else {
                        sBusy = false;
                        toast(app, app.getString(R.string.boot_options_failed, result));
                        notifyActiveFragment();
                    }
                } else if (SystemClock.elapsedRealtime() - t0 > ACK_TIMEOUT_MS) {
                    sBusy = false;
                    Log.w(TAG, "request " + req + ": no ack from the boot HAL within 5 s");
                    toast(app, app.getString(R.string.boot_options_failed, "timeout"));
                    notifyActiveFragment();
                } else {
                    sHandler.postDelayed(this, ACK_POLL_MS);
                }
            }
        });
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (savedInstanceState == null) {
            getSupportFragmentManager().beginTransaction()
                    .replace(com.android.settingslib.collapsingtoolbar.R.id.content_frame, new BootOptionsFragment())
                    .commit();
        }
    }

    public static class BootOptionsFragment extends SettingsBasePreferenceFragment {

        /** ListPreference的值：Android、由启动管理器决定；其余条目用它在entry.<i>里的序号。 */
        private static final String VALUE_ANDROID = "android";
        private static final String VALUE_CLEAR = "clear";

        private ListPreference mDefault;
        private PreferenceCategory mOneShot;
        private PreferenceCategory mOtherReboots;
        private Preference mMenu;
        private Preference mRecovery;
        private Preference mFastboot;
        private Preference mNone;
        private AlertDialog mDialog;

        @Override
        public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
            setPreferencesFromResource(R.xml.boot_options_prefs, rootKey);
            mDefault = findPreference("boot_default");
            mOneShot = findPreference("boot_oneshot");
            mOtherReboots = findPreference("boot_other_reboots");
            mMenu = findPreference("boot_to_menu");
            mRecovery = findPreference("boot_to_recovery");
            mFastboot = findPreference("boot_to_fastboot");
            mNone = findPreference("boot_options_none");

            mDefault.setOnPreferenceChangeListener((p, v) -> {
                if (sBusy || !isAdded()) {
                    return false;
                }
                String value = (String) v;
                String req = VALUE_ANDROID.equals(value) ? "default_android"
                        : VALUE_CLEAR.equals(value) ? "default_clear" : "default_" + value;
                startRequest(requireContext(), req, false);
                return false;   // 待HAL回执成功后再通过refresh()更新显示
            });
            mMenu.setOnPreferenceClickListener(p -> {
                if (sBusy || !isAdded()) {
                    return true;
                }
                confirm(getString(R.string.boot_options_menu_confirm),
                        () -> startRequest(requireContext(), "menu", true));
                return true;
            });
            mRecovery.setOnPreferenceClickListener(p -> {
                if (sBusy || !isAdded()) {
                    return true;
                }
                confirm(getString(R.string.boot_options_recovery_confirm),
                        () -> startReboot(requireContext(), "recovery"));
                return true;
            });
            mFastboot.setOnPreferenceClickListener(p -> {
                if (sBusy || !isAdded()) {
                    return true;
                }
                confirm(getString(R.string.boot_options_fastboot_confirm),
                        () -> startReboot(requireContext(), "bootloader"));
                return true;
            });
        }

        @Override
        public void onStart() {
            super.onStart();
            sActiveFragment = new WeakReference<>(this);
        }

        @Override
        public void onResume() {
            super.onResume();
            sActiveFragment = new WeakReference<>(this);
            refresh();
        }

        @Override
        public void onStop() {
            if (sActiveFragment != null && sActiveFragment.get() == this) {
                sActiveFragment = null;
            }
            super.onStop();
        }

        @Override
        public void onDestroyView() {
            dismissDialog();
            super.onDestroyView();
        }

        @Override
        public void onDestroy() {
            dismissDialog();
            if (sActiveFragment != null && sActiveFragment.get() == this) {
                sActiveFragment = null;
            }
            super.onDestroy();
        }

        private void dismissDialog() {
            if (mDialog != null) {
                mDialog.dismiss();
                mDialog = null;
            }
        }

        private void refresh() {
            if (!isAdded()) {
                return;
            }
            if (sBusy) {
                dismissDialog();
            }
            Context c = requireContext();
            boolean enabled = !sBusy;
            boolean bli = on("bli");
            List<String> ids = bli ? entries() : new ArrayList<>();
            boolean singleWindows = countWindows(ids) == 1;

            // 默认系统：Android、外层菜单里的其他条目、由启动管理器决定
            boolean showDefault = bli && on("default_ok");
            mDefault.setVisible(showDefault);
            mDefault.setEnabled(enabled);
            if (showDefault) {
                List<CharSequence> names = new ArrayList<>();
                List<CharSequence> values = new ArrayList<>();
                names.add(c.getString(R.string.boot_options_os_android));
                values.add(VALUE_ANDROID);
                for (int i = 0; i < ids.size(); i++) {
                    String id = ids.get(i);
                    if (TextUtils.isEmpty(id) || isAndroid(id)) {
                        continue;
                    }
                    names.add(label(c, id, singleWindows));
                    values.add(Integer.toString(i));
                }
                names.add(c.getString(R.string.boot_options_default_loader));
                values.add(VALUE_CLEAR);
                mDefault.setEntries(names.toArray(new CharSequence[0]));
                mDefault.setEntryValues(values.toArray(new CharSequence[0]));

                String cur = prop("default");
                int index;
                try {
                    index = Integer.parseInt(prop("default_index"));
                } catch (NumberFormatException e) {
                    index = -1;
                }
                String value;
                String summary;
                if (TextUtils.isEmpty(cur)) {
                    value = VALUE_CLEAR;
                    summary = c.getString(R.string.boot_options_default_loader);
                } else if (isAndroid(cur)) {
                    value = VALUE_ANDROID;
                    summary = c.getString(R.string.boot_options_os_android);
                } else if (index >= 0 && index < ids.size() && sameId(cur, ids.get(index))) {
                    value = Integer.toString(index);
                    summary = label(c, ids.get(index), singleWindows);
                } else {
                    value = null;   // 默认项不在外层菜单里：不选中任何一项
                    summary = c.getString(R.string.boot_options_default_missing, cur);
                }
                mDefault.setValue(value);
                mDefault.setSummary(summary);
            }

            // 重启到其他系统：外层菜单里除Android外的每一项
            mOneShot.removeAll();
            boolean showOneShot = bli && on("oneshot_ok");
            if (showOneShot) {
                for (int i = 0; i < ids.size(); i++) {
                    String id = ids.get(i);
                    if (TextUtils.isEmpty(id) || isAndroid(id)) {
                        continue;
                    }
                    final String name = label(c, id, singleWindows);
                    final String req = "oneshot_" + i;
                    Preference p = new Preference(c);
                    p.setKey(req);
                    p.setTitle(name);
                    p.setPersistent(false);
                    p.setEnabled(enabled);
                    p.setOnPreferenceClickListener(x -> {
                        if (sBusy || !isAdded()) {
                            return true;
                        }
                        confirm(getString(R.string.boot_options_oneshot_confirm, name),
                                () -> startRequest(requireContext(), req, true));
                        return true;
                    });
                    mOneShot.addPreference(p);
                }
            }
            mOneShot.setVisible(mOneShot.getPreferenceCount() > 0);

            boolean showMenu = bli && on("menu_ok");
            mMenu.setVisible(showMenu);
            mMenu.setEnabled(enabled);
            boolean showRecovery = recoveryAvailable();
            mRecovery.setVisible(showRecovery);
            mRecovery.setEnabled(enabled);
            boolean showFastboot = on("executor");
            mFastboot.setVisible(showFastboot);
            mFastboot.setEnabled(enabled);
            boolean showOtherReboots = showMenu || showRecovery || showFastboot;
            mOtherReboots.setVisible(showOtherReboots);
            mNone.setVisible(!showDefault && mOneShot.getPreferenceCount() == 0 && !showOtherReboots);
        }

        private void confirm(String message, Runnable yes) {
            if (sBusy || !isAdded()) {
                return;
            }
            dismissDialog();
            AlertDialog dialog = new AlertDialog.Builder(requireContext())
                    .setMessage(message)
                    .setPositiveButton(android.R.string.ok, (d, w) -> {
                        if (mDialog == d) {
                            mDialog = null;
                        }
                        if (!isAdded() || sBusy) {
                            return;
                        }
                        yes.run();
                    })
                    .setNegativeButton(android.R.string.cancel, null)
                    .create();
            dialog.setOnDismissListener(d -> {
                if (mDialog == d) {
                    mDialog = null;
                }
            });
            mDialog = dialog;
            dialog.show();
        }
    }
}
