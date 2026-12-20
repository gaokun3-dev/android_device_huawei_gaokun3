# CatShare（预置互传应用）

CatShare实现了互传联盟的协议，可与小米、OPPO、vivo、荣耀等品牌的设备互传文件和文本。华为分享使用另一套协议，不在支持范围内。

APK取自[gaokun3-dev/CatShare](https://github.com/gaokun3-dev/CatShare)的GitHub Release（`gaokun3`分支）。该分支在上游[kmod-midori/CatShare](https://github.com/kmod-midori/CatShare) `v1.6`的基础上加入了以下改动：

| 改动 | 上游状态 |
|---|---|
| 作为特权应用时通过`WifiP2pManager.requestDeviceInfo()`获取P2P设备地址。本机没有`p2p0`网卡，`NetworkInterface`也无法向应用返回硬件地址，不加此改动时无法发送 | [#57](https://github.com/kmod-midori/CatShare/pull/57)（已合入） |
| 接收完成后发送端断开连接时，不再误报“接收中断” | [#58](https://github.com/kmod-midori/CatShare/pull/58)（已合入） |
| 修复`lintRelease`报告的两处错误，否则Release工作流无法完成 | [#59](https://github.com/kmod-midori/CatShare/pull/59)（已合入） |
| 未在应用内自定义设备名时，默认读取系统设备名（`Settings.Global.DEVICE_NAME`，依次回退至`Build.MODEL`与原默认值），仅在用户修改设备名后写入偏好设置 | 暂未提交上游 |

| 项目 | 说明 |
|---|---|
| 版本 | 1.6-gk3.2（tag `v1.6-gk3.2`，提交`12702ae`） |
| 文件 | `app-release.apk` → 本目录`CatShare.apk`（不入库，`.gitignore`） |
| 大小 | 11,214,621字节 |
| sha256 | `6f94676bbeb5cb839e4502a4c7f5744cfc74cab639904196f21ef2c2db7fe987`（入库校验文件`CatShare.apk.sha256`） |
| 下载地址 | 入库文件`CatShare.apk.url`，供构建流水线读取 |
| 签名 | AOSP测试密钥`testkey`（与本ROM其余以测试密钥签名的组件一致）。上游与F-Droid版本的签名不同，无法覆盖安装；用户此前自行安装的上游版本（包名相同），会在升级后首次开机时被系统连同数据一并删除 |
| 许可证 | MIT |
| 源码 | <https://github.com/gaokun3-dev/CatShare/tree/v1.6-gk3.2> |

下载与校验：

```sh
cd device/huawei/gaokun3/prebuilt-apps/catshare
curl -L -o CatShare.apk "$(cat CatShare.apk.url)"
shasum -a 256 -c CatShare.apk.sha256
```

## 安装方式

- APK存在时，`device.mk`把它作为特权应用安装到`product`分区（`/product/priv-app/CatShare`），设`GAOKUN3_WITH_CATSHARE=false`可显式跳过。准备脚本（`vendor/gaokun3-patches/scripts/prepare-tree.sh`）在准备源码树时下载并校验sha256。
- `privapp-permissions-catshare.xml`授予`LOCAL_MAC_ADDRESS`。发送时CatShare须向接收端提供本机的P2P设备地址，框架只对持有此权限的应用返回真实地址。本机`ro.control_privapp_permissions=enforce`，白名单缺失时系统无法完成启动，因此`device.mk`只在APK存在时一并安装两个XML。
- `default-permissions-catshare.xml`预先授予蓝牙扫描、广播、连接、附近设备与通知权限，使其无需逐项确认即可使用。
- [`rro/Gaokun3IntentResolverOverlay`](../../rro/Gaokun3IntentResolverOverlay/Android.bp)在分享界面中默认固定CatShare，使其与用户固定的应用一起排在“附近分享”（Quick Share）之后、其余应用之前，所需的配置项由`crdroid-patches:patches/packages-modules-intentresolver/0001`加入。用户可在分享界面中长按取消固定。

## 限制

- 本机无法在5 GHz频段建立Wi-Fi Direct群组，作为发送端时群组位于2.4 GHz，速度低于手机之间互传；作为接收端时加入对方在5 GHz建立的群组。
- 接收功能默认未开启，需在应用中打开“可见”，或使用快捷设置中的“CatShare 接收服务”磁贴。

升级版本时同步更新上表、`.sha256`、`.url`、crdroid-patches仓库中`scripts/fetch-catshare.py`的地址与校验值，以及`NOTICE`中的版本与源码链接；新版本若申请新的特权权限（`aapt2 dump permissions`列出申请的权限，逐项在`frameworks/base/core/res/AndroidManifest.xml`中核对`protectionLevel`是否含`privileged`），须同时加入`privapp-permissions-catshare.xml`，否则系统无法完成启动。
