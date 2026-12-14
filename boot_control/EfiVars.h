/*
 * 经efivarfs读写外层启动管理器的Boot Loader Interface变量。
 *
 * 外层（Visor或systemd-boot）在每次开机时写入易失变量LoaderEntrySelected、LoaderEntries、LoaderFeatures；
 * Android只写LoaderEntryOneShot、LoaderEntryDefault、LoaderConfigTimeoutOneShot三个变量，属性一律为NV|BS|RT。
 * 变量经uefisecapp读写（内核CONFIG_QCOM_QSEECOM_UEFISECAPP=y），efivarfs由init.gaokun3.rc在post-fs挂载。
 *
 * efivarfs上的文件内容为4字节小端属性加数据；字符串为UTF-16LE、以00 00结尾，LoaderEntries是若干这样的串首尾相接，
 * LoaderFeatures是8字节小端u64。LOADER GUID的变量不在内核的可删除名单里，文件带S_IMMUTABLE：
 * 改写或删除之前要先用FS_IOC_SETFLAGS清掉FS_IMMUTABLE_FL（需要CAP_LINUX_IMMUTABLE），完成后再设回去。
 *
 * Copyright 2026 The gaokun-android contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gaokun3 {

// efivarfs挂载点。
inline constexpr char kEfiVarsDir[] = "/sys/firmware/efi/efivars";
// Boot Loader Interface的厂商GUID（systemd-boot与Visor相同）。
inline constexpr char kLoaderGuid[] = "4a67b082-0a4c-41cf-b6c7-440b29bb8c4f";
// Android写的变量一律用NV|BS|RT。
inline constexpr uint32_t kEfiAttrNvBsRt = 0x7;

namespace efivars {

// efivarfs已挂载（statfs的f_type为EFIVARFS_MAGIC）。
bool Mounted();

// 读出属性与数据。变量不存在、文件为空（内核以空文件表示尚未提交的变量）或读取失败时返回false。
bool Read(const std::string& name, uint32_t* attrs, std::string* data);
// UTF-16LE字符串（截到第一个NUL）。数据为奇数长度或串为空时返回false。
bool ReadString(const std::string& name, std::u16string* out);
// 若干首尾相接、各以NUL结尾的UTF-16LE串（LoaderEntries）；空串跳过。
bool ReadStringList(const std::string& name, std::vector<std::u16string>* out);
// 8字节小端u64（LoaderFeatures）。
bool ReadU64(const std::string& name, uint64_t* out);

// 写入：已有文件先清immutable，单次write()写入属性加数据，读回比对属性低3位与数据，最后把immutable设回去。
bool Write(const std::string& name, uint32_t attrs, const std::string& data);
// 以NV|BS|RT写入UTF-16LE字符串，含结尾NUL。
bool WriteString(const std::string& name, const std::u16string& value);
// 删除：清immutable后unlink()；变量本来就不存在算成功；最后stat()确认已不存在。
bool Delete(const std::string& name);

// UTF-16LE与UTF-8互转（属性值、日志用）。不成对的代理项转成U+FFFD。
std::string ToUtf8(const std::u16string& s);
std::u16string FromAscii(const std::string& s);

}  // namespace efivars
}  // namespace gaokun3
