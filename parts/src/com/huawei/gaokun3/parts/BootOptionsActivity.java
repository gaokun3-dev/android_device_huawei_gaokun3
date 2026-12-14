/*
 * 启动选项页。
 *
 * 本页还没有跟着新的boot_control HAL移植，目前不会显示：它实现的是旧协议 —— 按HAL导出的
 * vendor.gaokun3.bootentry.windows、.menu、.default_pending决定显示哪些项，发next_windows、default_windows、
 * default_android请求，由gk3boot在下次开机时改写LoaderEntryOneShot、LoaderEntryDefault。现在的HAL
 * （boot_control/Bli.cpp）不再导出windows、menu、default_pending，rc也只转发menu、oneshot_<i>、default_<i>、
 * default_android、default_clear，所以anyAvailable()总是false，BootEntryNotifier让本页保持停用。
 * 移植要改成以bli、menu_ok、oneshot_ok、default_ok与entry.<i>为准（协议见Bli.cpp文件头）。
 *
 * 跨分区通信（新旧协议相同）：本应用属于system_app（coredomain），不能写vendor属性，因此写入system_prop的
 * sys.gaokun3.bootreq，经HAL的rc由vendor_init转发至vendor.gaokun3.bootentry.request并触发ring；
 * HAL通过vendor.gaokun3.bootentry.ack返回“<请求>:<ok|error:原因>:<pid>-<序号>”。每次请求前先置为
 * none，确保连续发起相同请求时仍能触发init属性条件。
 * 页面本身在manifest中默认停用，由BootEntryNotifier根据上述属性动态启用或停用。
 */
package com.huawei.gaokun3.parts;

import android.app.AlertDialog;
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

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;
import com.android.settingslib.widget.SettingsBasePreferenceFragment;

public class BootOptionsActivity extends CollapsingToolbarBaseActivity {

    static final String TAG = "Gaokun3BootOptions";

    static final String PROP_WINDOWS = "vendor.gaokun3.bootentry.windows";
    static final String PROP_MENU = "vendor.gaokun3.bootentry.menu";
    static final String PROP_DEFAULT = "vendor.gaokun3.bootentry.default";
    static final String PROP_DEFAULT_PENDING = "vendor.gaokun3.bootentry.default_pending";
    static final String PROP_ACK = "vendor.gaokun3.bootentry.ack";
    /** system_prop：HAL的rc仅识别next_windows、default_windows、default_android三个字面值。 */
    static final String PROP_REQUEST = "sys.gaokun3.bootreq";

    /** 是否存在任意可用项（供BootEntryNotifier决定是否启用本页）。 */
    static boolean anyAvailable() {
        return "1".equals(SystemProperties.get(PROP_WINDOWS, "")) || "1".equals(SystemProperties.get(PROP_MENU, ""));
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

        private final Handler mHandler = new Handler(Looper.getMainLooper());
        private Preference mWindows;
        private ListPreference mDefault;
        private Preference mMenu;
        private boolean mBusy;

        @Override
        public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
            setPreferencesFromResource(R.xml.boot_options_prefs, rootKey);
            mWindows = findPreference("boot_to_windows");
            mDefault = findPreference("boot_default_os");
            mMenu = findPreference("boot_to_menu");

            mWindows.setOnPreferenceClickListener(p -> {
                confirm(R.string.boot_options_windows_confirm, () -> request("next_windows", true));
                return true;
            });
            mDefault.setOnPreferenceChangeListener((p, v) -> {
                String want = "windows".equals(v) ? "default_windows" : "default_android";
                request(want, false);
                return false;   // 待HAL回执成功后再通过refresh()更新显示
            });
            mMenu.setOnPreferenceClickListener(p -> {
                confirm(R.string.boot_options_menu_confirm, () -> reboot("bootloader"));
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
            boolean win = "1".equals(SystemProperties.get(PROP_WINDOWS, ""));
            boolean menu = "1".equals(SystemProperties.get(PROP_MENU, ""));
            mWindows.setVisible(win);
            mDefault.setVisible(win);
            mMenu.setVisible(menu);
            findPreference("boot_options_none").setVisible(!win && !menu);
            String pending = SystemProperties.get(PROP_DEFAULT_PENDING, "");
            String cur = !TextUtils.isEmpty(pending) ? pending : SystemProperties.get(PROP_DEFAULT, "");
            boolean known = "windows".equals(cur) || "android".equals(cur);
            if (known) {
                mDefault.setValue(cur);
            }
            String label = "windows".equals(cur) ? getString(R.string.boot_options_os_windows)
                    : "android".equals(cur) ? getString(R.string.boot_options_os_android)
                    : getString(R.string.boot_options_os_unknown);
            mDefault.setSummary(!TextUtils.isEmpty(pending)
                    ? getString(R.string.boot_options_default_pending, label) : label);
        }

        private void confirm(int message, Runnable yes) {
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
                        } else {
                            toast(getString(R.string.boot_options_failed, result));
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
