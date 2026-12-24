// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 账号文件（docs/api/service-api.md 第 2 节“账号文件”）：
//   {"format": "openinspect.users", "version": 1,
//    "users": [{"name": "zhang", "role": "engineer", "password": "$argon2id$v=19$..."}]}
// 只存 Argon2id 哈希，不存明文。服务（接口文档 3.26）和命令行（oi_station --add-user 等）都会写，
// 所以都是读最新的、改一处、马上存回去。
#pragma once

#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {
namespace station {

// 角色从低到高。
enum class Role { kViewer = 1, kEngineer = 2, kAdmin = 3 };

// "viewer"、"engineer"、"admin"。
const char* roleName(Role role);
bool parseRole(const std::string& text, Role* out);

struct UserAccount {
    std::string name;
    Role role = Role::kViewer;
    std::string password_hash;  // PHC 字符串，见 password_hash.h
};

struct UsersFile {
    std::vector<UserAccount> users;

    // 按名字找（区分大小写），没有时返回 nullptr。
    const UserAccount* find(const std::string& name) const;
    UserAccount* find(const std::string& name);
};

// 名字：1~32 个字符（按 Unicode 字符数），合法的 UTF-8，不能有空白和控制字符，可以用中文。
Status validateUserName(const std::string& name);

// 新密码：合法的 UTF-8，至少 8 个字符，最多 128 字节。
Status validateNewPassword(const std::string& password);

// 解析账号文件的 JSON 文本，严格检查：不认识的键、缺的键、类型、名字和角色的写法、哈希的格式、
// 重名。失败时 *out 不变，返回 kInvalidArgument。
Status parseUsersFile(const std::string& json_text, UsersFile* out);

// 写成带缩进的 JSON 文本（以换行结尾）。
std::string serializeUsersFile(const UsersFile& file);

// 按 UTF-8 路径读取账号文件。文件不存在返回 kNotFound，在但是读不了（没有权限）返回 kInternal，
// 格式不对、太大返回 kInvalidArgument。
Status loadUsersFile(const std::string& utf8_path, UsersFile* out);

// 先写同目录下的临时文件再改名替换，中途出错、断电不会留下写了一半的账号文件。
// 只有系统、管理员和写它的账号能读写。
Status saveUsersFile(const std::string& utf8_path, const UsersFile& file);

}  // namespace station
}  // namespace oi
