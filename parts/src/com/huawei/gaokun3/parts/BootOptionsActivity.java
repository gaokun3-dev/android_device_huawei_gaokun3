/*
 * 启动选项页：默认系统、重启到其他系统、重启到引导菜单、重启到Fastboot。
 *
 * 按boot_control HAL（boot_control/Bli.cpp）导出的vendor.gaokun3.bootentry.*属性决定显示哪些项（协议见Bli.cpp
 * 文件头）：
 * - bli：外层启动管理器支持Boot Loader Interface（导出了LoaderEntrySelected）；为0时只可能显示"重启到Fastboot"。
 * - self：这次启动的条目ID；android：迁移清理删掉了self所指的条目时gk3-android.conf的ID。两者都算Android。
 * - entries、entry.<i>：外层菜单里的条目ID（LoaderEntries，原顺序）。
 * - menu_ok、oneshot_ok、default_ok：外层支持"下次开机显示菜单"、"只启动一次"、"默认项"。
 * - default、default_index：当前的LoaderEntryDefault与它在entry.<i>里的序号（不在为-1）；default为空时默认项由
 *   外层自己的配置决定。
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

    static String prop(String key) {
        return SystemProperties.get(PREFIX + key, "");
    }

    static boolean on(String key) {
        return "1".equals(prop(key));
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
        if (TextUtils.isEmpty(id)) {
            return false;
        }
        return id.equals(prop("self")) || id.equals(prop("android"));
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

    /** 是否存在任意可用项（供BootEntryNotifier决定是否启用本页）。 */
    static boolean anyAvailable() {
        if (on("executor")) {
            return true;
        }
        if (!on("bli")) {
            return false;
        }
        return on("menu_ok") || on("default_ok") || (on("oneshot_ok") && hasOther(entries()));
    }

    /** 条目的显示名称：Android、Windows按文案，其余直接用外层给出的ID。 */
    static String label(Context c, String id) {
        if (isAndroid(id)) {
            return c.getString(R.string.boot_options_os_android);
        }
        if (id.toLowerCase(Locale.ROOT).contains("windows")) {
            return c.getString(R.string.boot_options_os_windows);
        }
        return id;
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

        private static final long ACK_TIMEOUT_MS = 5000;
        private static final long ACK_POLL_MS = 100;
        /** ListPreference的值：Android、由启动管理器决定；其余条目用它在entry.<i>里的序号。 */
        private static final String VALUE_ANDROID = "android";
        private static final String VALUE_CLEAR = "clear";

        private final Handler mHandler = new Handler(Looper.getMainLooper());
        private ListPreference mDefault;
        private PreferenceCategory mOneShot;
        private Preference mMenu;
        private Preference mFastboot;
        private Preference mNone;
        private boolean mBusy;

        @Override
        public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
            setPreferencesFromResource(R.xml.boot_options_prefs, rootKey);
            mDefault = findPreference("boot_default");
            mOneShot = findPreference("boot_oneshot");
            mMenu = findPreference("boot_to_menu");
            mFastboot = findPreference("boot_to_fastboot");
            mNone = findPreference("boot_options_none");

            mDefault.setOnPreferenceChangeListener((p, v) -> {
                String value = (String) v;
                String req = VALUE_ANDROID.equals(value) ? "default_android"
                        : VALUE_CLEAR.equals(value) ? "default_clear" : "default_" + value;
                request(req, false);
                return false;   // 待HAL回执成功后再通过refresh()更新显示
            });
            mMenu.setOnPreferenceClickListener(p -> {
                confirm(getString(R.string.boot_options_menu_confirm), () -> request("menu", true));
                return true;
            });
            mFastboot.setOnPreferenceClickListener(p -> {
                confirm(getString(R.string.boot_options_fastboot_confirm), () -> reboot("bootloader"));
                return true;
            });
        }

        @Override
        public void onResume() {
            super.onResume();
            refresh();
        }

        @Override
        public void onDestroy() {
            mHandler.removeCallbacksAndMessages(null);
            super.onDestroy();
        }

        private void refresh() {
            Context c = requireContext();
            boolean bli = on("bli");
            List<String> ids = bli ? entries() : new ArrayList<>();

            // 默认系统：Android、外层菜单里的其他条目、由启动管理器决定
            boolean showDefault = bli && on("default_ok");
            mDefault.setVisible(showDefault);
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
                    names.add(label(c, id));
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
                } else if (index >= 0 && index < ids.size() && cur.equals(ids.get(index))) {
                    value = Integer.toString(index);
                    summary = label(c, cur);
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
                    final String name = label(c, id);
                    final String req = "oneshot_" + i;
                    Preference p = new Preference(c);
                    p.setKey(req);
                    p.setTitle(name);
                    p.setPersistent(false);
                    p.setOnPreferenceClickListener(x -> {
                        confirm(c.getString(R.string.boot_options_oneshot_confirm, name), () -> request(req, true));
                        return true;
                    });
                    mOneShot.addPreference(p);
                }
            }
            mOneShot.setVisible(mOneShot.getPreferenceCount() > 0);

            boolean showMenu = bli && on("menu_ok");
            mMenu.setVisible(showMenu);
            boolean showFastboot = on("executor");
            mFastboot.setVisible(showFastboot);
            mNone.setVisible(!showDefault && mOneShot.getPreferenceCount() == 0 && !showMenu && !showFastboot);
        }

        private void confirm(String message, Runnable yes) {
            new AlertDialog.Builder(requireContext())
                    .setMessage(message)
                    .setPositiveButton(android.R.string.ok, (d, w) -> yes.run())
                    .setNegativeButton(android.R.string.cancel, null)
                    .show();
        }

        /** 发送启动请求并轮询回执；thenReboot为true时在成功后执行普通重启。 */
        private void request(String req, boolean thenReboot) {
            if (mBusy) {
                return;
            }
            mBusy = true;
            final String before = SystemProperties.get(PROP_ACK, "");
            SystemProperties.set(PROP_REQUEST, "none");
            SystemProperties.set(PROP_REQUEST, req);
            final long t0 = SystemClock.elapsedRealtime();
            mHandler.post(new Runnable() {
                @Override
                public void run() {
                    String ack = SystemProperties.get(PROP_ACK, "");
                    if (!ack.equals(before) && ack.startsWith(req + ":")) {
                        mBusy = false;
                        String rest = ack.substring(req.length() + 1);
                        int last = rest.lastIndexOf(':');
                        String result = last > 0 ? rest.substring(0, last) : rest;
                        Log.i(TAG, "request " + req + " -> " + result);
                        if ("ok".equals(result)) {
                            if (thenReboot) {
                                reboot(null);
                            } else {
                                toast(getString(R.string.boot_options_default_saved));
                                refresh();
                            }
                        } else if ("error:android-pending".equals(result)) {
                            toast(getString(R.string.boot_options_android_pending));
                        } else {
                            toast(getString(R.string.boot_options_failed, result));
                            refresh();
                        }
                    } else if (SystemClock.elapsedRealtime() - t0 > ACK_TIMEOUT_MS) {
                        mBusy = false;
                        Log.w(TAG, "request " + req + ": no ack from the boot HAL within 5 s");
                        toast(getString(R.string.boot_options_failed, "timeout"));
                    } else {
                        mHandler.postDelayed(this, ACK_POLL_MS);
                    }
                }
            });
        }

        private void reboot(String reason) {
            // 本应用使用平台签名（Android.bp中certificate: "platform"），具备signature级的REBOOT权限。
            PowerManager pm = requireContext().getSystemService(PowerManager.class);
            Log.i(TAG, "reboot(" + reason + ")");
            pm.reboot(reason);
        }

        private void toast(String s) {
            Toast.makeText(requireContext(), s, Toast.LENGTH_LONG).show();
        }
    }
}
