/*
 * 经Boot Loader Interface变量与外层启动管理器（Visor或systemd-boot）交互：属性导出、Parts的请求、开机完成与重启时的
 * LoaderEntryOneShot。
 * Android只读写标准变量，不改外层的任何配置文件；条目ID一律取外层给出的LoaderEntrySelected与LoaderEntries。
 *
 * Copyright 2026 The gaokun-android contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <functional>
#include <string>

namespace gaokun3 {

// HAL启动后调用一次，立即返回；在分离的线程里读取外层的变量、导出vendor.gaokun3.bootentry.*（bli、self、entries、
// entry.<i>、menu_ok、oneshot_ok、default_ok、default、default_index），然后处理Parts经rc转来的请求。开机时不写
// LoaderEntryOneShot（只在必须交给gk3boot的重启时由ShutdownMain写）。
void StartBli();

// efivarfs不可用时返回"efivars"，否则返回空串（开机完成线程据此汇总error）。
// 在启动时的读取完成之前调用会等它完成。
std::string BliError();

// 迁移清理删除条目之前、BliDropOneShotIfSelf之前调用：pred(小写的LoaderEntrySelected)为真（这次开机的条目正要被
// 迁移清理删掉）且LoaderEntries里有gk3-android的条目时，之后回到Android（BliDropOneShotIfSelf保留的
// OneShot、default_android、ShutdownMain）都改用这个条目的ID，并把它导出为vendor.gaokun3.bootentry.android交给
// ShutdownMain；HAL在同一次开机里重启时，启动时的读取从这个属性取回。
void BliSelfRemovedIf(const std::function<bool(const std::string&)>& pred);

// 开机完成时调用：LoaderEntryOneShot等于LoaderEntrySelected（gk3boot为还在验证的开机写下的）时删除它，之后的普通
// 重启进外层的默认项；这时下一次重启仍必须交给gk3boot（同ShutdownMain的判断）时保留（BliSelfRemovedIf换过ID时改写
// 成那个ID）。与ShutdownMain在misc的flock下串行。返回空串表示无需处理、已删除或保留，"efivars"表示删除或改写失败。
std::string BliDropOneShotIfSelf();

// LoaderEntryDefault存在、old(小写的ID)为真，且它指的条目已不在外层这次开机给出的LoaderEntries里、或gone(小写的ID)
// 为真（这次开机正要删掉它）时删除它，并更新default与default_index；读不到LoaderEntries时只看old。
// 返回空串表示无需处理或已删除，"efivars"表示删除失败。
std::string BliDropDefaultIf(const std::function<bool(const std::string&)>& old,
                             const std::function<bool(const std::string&)>& gone);

// --gk3-shutdown（rc的on shutdown调用，不注册binder服务、不启动线程）：重启且必须交给gk3boot时（misc里有待执行的
// BCB、当前槽未标成功、或下次开机要启动另一槽），LoaderEntryOneShot还没有值就写成LoaderEntrySelected（属性
// vendor.gaokun3.bootentry.android有值时写它，见BliSelfRemovedIf），这次重启回到Android；其余的重启与关机不写，
// 下次开机进外层的默认项。关机与重启按sys.shutdown.requested区分（init不把sys.powerctl写进属性区）：经框架关机时
// 它以"0"开头；直接设置sys.powerctl关机（reboot -p）时没有这个属性，按重启处理。总是返回0，不阻塞关机。
int ShutdownMain();

}  // namespace gaokun3
