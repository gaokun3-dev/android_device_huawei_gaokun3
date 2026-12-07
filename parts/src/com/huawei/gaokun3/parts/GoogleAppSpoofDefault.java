/*
 * 让Google应用以Pixel Tablet的机型信息运行，使圈定即搜可用。
 *
 * Google服务器按Google应用读到的Build机型字段决定是否开放圈定即搜。本机的Huawei / MateBook E Go
 * 不在支持范围内：长按主屏幕键后，Launcher3与系统都已把请求交给Google应用，Google应用记录
 * “Omni invocation failed: not enabled”后直接退出。crDroid的Play Integrity伪装只让Google应用
 * 看到Pixel的系统功能，不改Build字段。
 *
 * 这里在crDroid的游戏伪装（crDroid设置 > 其它 > 游戏伪装）中为Google应用加一项：crDroid在
 * 应用进程启动时按包名改写Build字段，只影响该应用自己的进程。条目在该页面可见，用户可以修改或删除。
 *
 * 只运行一次。已有配置时保留其中的其他应用与总开关；已有Google应用条目时不改动；配置无法解析时
 * 不覆盖。之后用户删除这一项，也不会再加回来。未安装Google应用时（构建不含GApps，或用户未安装）
 * 不写入，以后开机时再检查。
 *
 * Google应用有部分组件支持直接启动，写入时可能已有进程在运行，这些进程不会重新读取配置。
 * 因此写入后结束它在当前用户下的进程，使下次启动时生效。做法与平行视界开关相同（killUid），
 * 不会像强行停止那样让应用进入停止状态。
 */
package com.huawei.gaokun3.parts;

import android.app.ActivityManager;
import android.content.ContentResolver;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.os.RemoteException;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

final class GoogleAppSpoofDefault {

    private static final String TAG = "Gaokun3GoogleApp";

    private static final String PREFS = "google_app_spoof";
    private static final String KEY_APPLIED = "default_applied";

    /** crDroid的Settings.Secure.SPOOF_GAMEPROPS_CONFIG。写成字符串，以免依赖crDroid的@hide常量。 */
    static final String CONFIG_KEY = "spoof_gameprops_config";

    static final String GOOGLE_APP = "com.google.android.googlequicksearchbox";

    private GoogleAppSpoofDefault() {}

    static void apply(Context context) {
        // 用设备加密存储：BootReceiver在首次解锁前也会运行。
        SharedPreferences prefs = context.createDeviceProtectedStorageContext()
                .getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        if (prefs.getBoolean(KEY_APPLIED, false)) {
            return;
        }
        int uid;
        try {
            uid = context.getPackageManager().getPackageUid(GOOGLE_APP, 0);
        } catch (PackageManager.NameNotFoundException e) {
            return; // 未安装Google应用：以后开机时再检查。
        }
        ContentResolver resolver = context.getContentResolver();
        String updated;
        try {
            updated = withGoogleApp(Settings.Secure.getString(resolver, CONFIG_KEY));
        } catch (JSONException e) {
            // crDroid的伪装服务无法解析这样的配置，不会启用任何一项；这是用户的数据，不覆盖。
            Log.w(TAG, "cannot parse " + CONFIG_KEY + ", left unchanged", e);
            updated = null;
        }
        if (updated != null) {
            if (!Settings.Secure.putString(resolver, CONFIG_KEY, updated)) {
                return; // 下次开机再试。
            }
            Log.i(TAG, "added " + GOOGLE_APP + " to " + CONFIG_KEY);
            restartGoogleApp(context, uid);
        }
        prefs.edit().putBoolean(KEY_APPLIED, true).apply();
    }

    /**
     * 返回加入Google应用条目后的配置，格式与crDroid设置页保存的一致；无需改动时返回null。
     *
     * 没有配置时新建并打开总开关；已有配置时不改总开关，用户关闭了游戏伪装就保持关闭。
     */
    static String withGoogleApp(String config) throws JSONException {
        JSONObject root;
        if (config == null || config.trim().isEmpty()) {
            root = new JSONObject();
            root.put("enabled", true);
        } else {
            root = new JSONObject(config);
        }
        JSONObject games = root.optJSONObject("games");
        if (games == null) {
            // 没有games，或games不是对象：crDroid的伪装服务与设置页都把它当作没有应用，设置页保存时也会替换它。
            games = new JSONObject();
            root.put("games", games);
        }
        if (games.has(GOOGLE_APP)) {
            return null;
        }
        // Pixel Tablet：Google支持圈定即搜的平板。
        JSONObject props = new JSONObject();
        props.put("MANUFACTURER", "Google");
        props.put("BRAND", "google");
        props.put("MODEL", "Pixel Tablet");
        props.put("DEVICE", "tangorpro");
        props.put("PRODUCT", "tangorpro");
        games.put(GOOGLE_APP, props);
        return root.toString(2);
    }

    private static void restartGoogleApp(Context context, int uid) {
        try {
            ActivityManager.getService().killUid(UserHandle.getAppId(uid), context.getUserId(),
                    "game props config changed");
        } catch (RemoteException e) {
            Log.w(TAG, "could not stop " + GOOGLE_APP, e);
        }
    }
}
