// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读工位文件和流程文件给界面看（docs/api/service-api.md 3.4、3.5）：原文、内容的版本号、按文件里的
// 键顺序解析出来的 JSON；还有一个工位用哪个流程文件、哪些工位共用它。这里只读文件，不加载流程。
#pragma once

#include <chrono>
#include <string>
#include <vector>

#include "api_json.h"
#include "file_write.h"
#include "oi/station.h"
#include "oi/status.h"

namespace oi {
namespace station {

// 工位文件、流程文件最大 8 MiB（和请求正文的上限一样）。
constexpr std::size_t kMaxConfigFileBytes = 8 * 1024 * 1024;

// 读到的一个文件。
struct ConfigText {
    std::string path;      // 显示用的绝对路径（UTF-8，分隔符是 /）
    std::string bytes;     // 原文
    std::string revision;  // 内容的版本号，见 contentRevision()
};

// 内容的版本号：BLAKE2b 的前 8 个字节写成 16 个小写十六进制字符。内容变了它就变。
std::string contentRevision(const std::string& bytes);

// 显示和比较用的路径：绝对路径，去掉 . 和 ..，能解析的符号链接解析掉，分隔符写成 /。
std::string displayPath(const std::string& utf8_path);

// 按 UTF-8 路径读文件。文件不在返回 kNotFound，超过 kMaxConfigFileBytes 返回 kInvalidArgument，
// 读不了返回 kInternal。
Status readConfigText(const std::string& utf8_path, ConfigText* out);

// 3.4、3.5 正文里共同的部分 {"path", "revision", "content", "text"}：原文是合法的 JSON 时 content
// 是它（键的顺序和文件里一样），text 为 null；不是时 content 为 null，text 是原文（不合法的 UTF-8
// 换成 U+FFFD）。
Json configFileJson(const ConfigText& file);

// 把替换请求里的 content 写成文件的原文（3.4 第 4 步）：UTF-8、LF、两个空格缩进、键的顺序和请求里
// 一样，末尾一个换行。检查时报的行号列号就是这个原文里的。
std::string configFileText(const Json& content);

// 把旧文件的原文存进数据目录里的 backups/<年月日>_<时分秒>_<毫秒>_<name>.json（3.4 第 5 步）。同一
// 毫秒里已经有这个名字时，在 name 后面加 _2、_3……。*relative 是相对数据目录的路径，分隔符是 /。
// 不是 JSON 的写明扩展名。
Status writeBackup(const std::string& data_dir, const std::string& name, const std::string& bytes,
                   std::chrono::system_clock::time_point t, std::string* relative,
                   FileAccess access = FileAccess::kInherit,
                   const std::string& extension = ".json");

// 一个工位的流程文件，和用它的工位。
struct FlowRef {
    // 显示用的绝对路径，见 displayPath()。
    std::string path;
    // 用这个流程文件的工位，按工位文件里的顺序，包括自己。
    std::vector<std::string> stations;
};

// 在解析好的工位文件里找工位 station 的流程文件。几个工位的流程按 displayPath() 以后的路径比较，
// 一样的就是共用一个文件。工位不在时返回 false。
bool findStationFlow(const StationFile& file, const std::string& station, FlowRef* out);

}  // namespace station
}  // namespace oi
