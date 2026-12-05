# AGENTS.md

This repository is the crDroid / LineageOS Android device tree (`device/huawei/gaokun3`) for the **Huawei MateBook E Go (`gaokun3`, Snapdragon 8cx Gen 3 / `SC8280XP`)** running on a **mainline Linux kernel and UEFI**.

## 1. Repository Scope & Boundaries

This repository holds source code and configuration only: device makefiles (`BoardConfig.mk`, `device.mk`, `lineage_gaokun3.mk`), init/ueventd scripts, VINTF manifests, custom AIDL HALs and system services, audio processing hooks and NPU services, the Parts settings app, RRO/resource overlays, SELinux policies, and host tests.

Keep changes in the repository where they belong:

- **This repository (`android_device_huawei_gaokun3`)**: Device tree code, configs, HALs, overlays, SELinux policies, `proprietary-files.txt`, and `prebuilt-gk3boot/gk3boot.lock`.
- **[gaokun-android](https://github.com/gaokun3-dev/gaokun-android)**: `manifests/local_manifest_gaokun3.xml` (pins this repository and sibling repositories by commit), the BakaSU patch queue (`patches/`), kernel preparation and release scripts (`scripts/`), and cross-layer architecture documentation (`docs/dev/`). Paths such as `docs/`, `patches/`, `scripts/`, and `manifests/` referenced in comments or READMEs belong to `gaokun-android`, except paths under `vendor/gaokun3-patches/` and those marked as crdroid-patches'.
- **[installer](https://github.com/gaokun3-dev/installer)**: The Live and Windows installers. Paths under `installer/` in comments refer to it; the OTA postinstall script (`bin/gaokun3-ota-postinstall.sh`), `tests/postinstall/` and the boot_control HAL follow the ESP layout its backend writes (`installer/backend/src/esp.c`, `installer/backend/src/linux/apply.c`), so keep both sides in step.
- **[crdroid-patches](https://github.com/gaokun3-dev/crdroid-patches)**: AOSP/crDroid patch queue (`vendor/gaokun3-patches`), the source-tree preparation script `scripts/prepare-tree.sh` and the fetch scripts for untracked build inputs. `crdroid-patches:patches/<project>/<NNNN>` refers to a patch there; a change outside this device tree that no device-tree mechanism can make goes there as a patch.
- **[android_vendor_huawei_gaokun3](https://github.com/gaokun3-dev/android_vendor_huawei_gaokun3)**: Proprietary firmware, sensor configs, Histen engine, mic-array weights, fingerprint TA/Goodix template, and the compiled DeepFilterNet3 and face QNN models (`vendor/huawei/gaokun3`), generated from [`proprietary-files.txt`](proprietary-files.txt) via [`extract-files.py`](extract-files.py) / [`setup-makefiles.py`](setup-makefiles.py).
- **[gk3boot](https://github.com/gaokun3-dev/gk3boot)**: UEFI boot manager (`bootable/gk3boot` for `libgk3core` source builds; release binaries pinned in [`prebuilt-gk3boot/gk3boot.lock`](prebuilt-gk3boot/gk3boot.lock)).
- **[libcamera](https://github.com/gaokun3-dev/libcamera)**: Forked libcamera with the `qcom-ife` pipeline/IPA and Soong build files (`external/libcamera`).
- **[mesa](https://github.com/gaokun3-dev/mesa)**: Forked Mesa with the Turnip fixes, the meson2hermetic configuration and the generated `Android.bp` files that build `vulkan.freedreno` (`external/mesa3d`).
- **[linux-patches](https://github.com/gaokun3-dev/linux-patches)**: Mainline kernel patch queue and config scripts (`linux-patches:patches/<subsystem>/<NNNN>`).

**Never commit untracked build inputs or proprietary binaries**:

- `firmware/`, `hexagonrpcd-root/`, `effects/prebuilt/`, `micarray/prebuilt/`, `denoise/model/`, and `face/prebuilt/` hold documentation (and license texts) only; their binaries live in the vendor repository.
- `prebuilt-boot/`, `prebuilt-gk3boot/` (other than `README.md` and `gk3boot.lock`), `prebuilt-apps/fcitx5/*.apk`, `denoise/prebuilt/`, and `adb_keys` are git-ignored build inputs. Never commit downloaded binaries, models, APKs, or personal keys.

## 2. Cross-Repository Coordination

- **Device tree changes**: When `gaokun-android` consumes this repository via local manifest, moving a change into ROM builds requires updating `manifests/local_manifest_gaokun3.xml` in `gaokun-android` to pin the new commit. (Check [`README.md`](README.md#提交改动) for the current submission workflow.)
- **Proprietary file updates**: Update the blob in `android_vendor_huawei_gaokun3`, update its SHA-1 in [`proprietary-files.txt`](proprietary-files.txt) and re-run `./setup-makefiles.py` from `device/huawei/gaokun3` in a source tree, then update both repository pins together in `gaokun-android`. See `gaokun-android`'s `docs/dev/vendor-repo.md`.
- **`gk3boot` upgrades**: Keep `commit` in [`prebuilt-gk3boot/gk3boot.lock`](prebuilt-gk3boot/gk3boot.lock) identical to `bootable/gk3boot`'s `revision` in `gaokun-android`'s local manifest (`libgk3core` and `gk3boot.efi` must come from the same commit).
- **Camera IPA tuning data**: Keep [`camera/ipa-data/qcom-ife/`](camera/ipa-data/qcom-ife/) synchronized with `src/ipa/qcom-ife/data/` in `gaokun3-dev/libcamera`.
- **QAIRT / model upgrades**: Changing QAIRT version requires regenerating and verifying both the denoise model (`denoise/model/README.md`) and face models (`face/prebuilt/README.md`), plus updating their SHA-1 in `proprietary-files.txt` (and the vendor repository) and `kModelId` in `face/Engine.h` when face models change.

## 3. Development Workflow, Verification & Safety

- **Read module docs first**: Before editing a module, read its local `README.md` and the corresponding cross-layer doc under `gaokun-android`'s `docs/dev/`.
- **Verify against source**: Check exact AOSP/LineageOS properties, AIDL interface versions, SELinux types/neverallow rules, kernel `CONFIG_*` names, and sysfs paths directly in the relevant source tree; never guess from memory.
- **Fix where the problem originates**: Do not add device-tree workarounds for bugs that belong in a kernel driver, `libcamera`, `gk3boot`, or an upstream AOSP patch. Look for an existing ROM/framework setting before adding a new overlay or workaround.
- **Keep everything host-agnostic**: Never hardcode personal filesystem paths, hostnames, credentials, or device serials in build files, scripts, tests, or docs.
- **Release vs. dev build boundary**: Default builds are `userdebug` release builds (`ro.debuggable=0`, no baked-in `adb_keys`); `GAOKUN3_DEV_BUILD=1` enables development conveniences in [`lineage_gaokun3.mk`](lineage_gaokun3.mk). Keep debug-only behavior gated behind `GAOKUN3_DEV_BUILD`.
- **Hardware safety**: Writing `boot` partitions, altering ESP boot entries, writing EC charging thresholds, or issuing untested TrustZone SMCs requires explicit user confirmation beforehand.
- **Local checks (also run by [`.github/workflows/check.yml`](.github/workflows/check.yml))**:
  - XML syntax check: validate all tracked `*.xml` files with `xml.etree.ElementTree` (a broken XML only fails deep into a ROM build).
  - Host tests:
    - `GK3BOOT=<gk3boot-repo> bash tests/boot_control/run.sh`
    - `bash tests/postinstall/run.sh`
    - `bash tests/fingerprint/test-offline.sh`
    - `bash tests/fingerprint/test-transport.sh` (Linux only)
  - Face HAL standalone host test: `c++ -std=c++17 face/Vision.cpp face/test_vision.cpp && ./a.out` (plus `m gaokun3-face-vision-test gaokun3-face-store-test` in a ROM tree).
  - Documentation links: after adding, moving, or editing Markdown files, copy `gaokun-android`'s `scripts/check-doc-links.py` into this repository's root, run `python3 -I check-doc-links.py` there and delete the copy (the script checks the repository it is located in).

## 4. Licensing & NOTICE

This repository as a whole is `GPL-3.0-or-later` ([`LICENSE`](LICENSE)), while several subsystems carry distinct licenses (for example `Apache-2.0` for `denoise/service/`, `face/`, `biometrics/`, `camera/`, and AOSP/LineageOS-derived files; `LGPL-2.1-or-later` for `fingerprint/gaokun3-matcher.{c,h}`; `GPL-2.0` / `MIT` for `stylus/`; `ISC` for `wifi/regdb/`).

- Preserve existing `SPDX-License-Identifier` headers and upstream copyright lines.
- Whenever you add third-party code or files under a license other than `GPL-3.0-or-later`, update [`NOTICE`](NOTICE) (and any module-level `NOTICE`/`LICENSE` file) in the same commit.

## 5. Language, Documentation & Commit Conventions

- **Language**:
  - Developer documentation (`README.md`, module `README.md`), comments in our own modules, and commit messages: **Simplified Chinese**.
  - Runtime log messages (`logcat` / `dmesg`), `NOTICE` files, and `AGENTS.md`: **English**.
  - User-facing UI strings (`parts/res/values*/strings.xml`, `overlay/` strings): maintain both **English** and **Simplified Chinese** at the register of Windows/Android system settings (standard written prose, no chatty vernacular or awkward literal translations).
- **Documentation content & style**:
  - Document current architecture, design rationale (why), interfaces/properties, verification steps, and known limitations. Do not commit debugging diaries, trial-and-error logs, stage plans, or change history inside docs or code comments.
  - Do not invent ad-hoc internal tracking IDs; reference GitHub Issue/PR numbers (prefix with `gaokun-android#NNN` when referring to issues/PRs in `gaokun-android`).
  - **Chinese typography**: Do not insert spaces between Chinese characters and inline English words, numbers, or `` `code` `` spans.
  - **Headings**: Use unnumbered headings (`## 目录结构`, not `## 一、目录结构`) across README files, and cross-reference sections by name rather than section number.
  - Do not rename or remove existing module `README.md` paths without checking inbound links in `gaokun-android`.
- **Commit messages**: Use the title format `模块：简明摘要` (e.g., `相机：……`, `设备树：……`), with a body explaining why the change is made and how it was verified.
