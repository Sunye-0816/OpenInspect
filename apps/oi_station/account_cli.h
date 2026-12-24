// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用命令行管账号（docs/api/service-api.md 第 2 节“账号文件”）：
//   oi_station --users <账号文件> --add-user <名字> --role <角色>
//   oi_station --users <账号文件> --set-password <名字>
//   oi_station --users <账号文件> --set-role <名字> --role <角色>
//   oi_station --users <账号文件> --remove-user <名字>
//   oi_station --users <账号文件> --list-users
// 密码从标准输入读，不出现在命令行参数里（参数会被别的用户和进程列表看到）。
#pragma once

#include <functional>
#include <ostream>
#include <string>

#include "audit_log.h"
#include "oi/status.h"
#include "password_hash.h"
#include "users_file.h"

namespace oi {
namespace station {

enum class AccountAction { kAdd, kSetPassword, kSetRole, kRemove, kList };

struct AccountCommand {
    AccountAction action = AccountAction::kList;
    std::string users_file;     // UTF-8 路径
    std::string name;           // kList 不用
    Role role = Role::kViewer;  // kAdd、kSetRole 用
};

// 读一行密码，prompt 是给人看的提示。
using PasswordReader = std::function<Status(const std::string& prompt, std::string* out)>;

struct AccountCommandOptions {
    PasswordReader read_password;
    // 输两遍确认（标准输入是终端时）。从管道读时只读一行。
    bool confirm_password = false;
    // 新算哈希用的参数。只有测试会改小。
    Argon2Params hash_params;
};

// 执行一条命令。成功时往 out 写一行结果（kList 写每个账号一行“名字 角色”）。
// 失败的情况：账号文件格式不对（kInvalidArgument）、读不了（kInternal）；加的名字已经有了
// （kAlreadyExists）；
// 要改、要删的名字没有，或者账号文件不存在（kNotFound，只有 kAdd 会新建账号文件）；
// 名字、密码不合规定或两遍不一样（kInvalidArgument）。失败时账号文件不变。
// change 不为空时，账号文件改了就在 *change 里给出要写进审计日志的一条：action 为 user.add、
// user.remove、user.set_password 或 user.set_role，target 为名字，user、role、client
// 为空（命令行）。 没改（kList、角色本来就是这个、出错）时 change->action 为空。
Status runAccountCommand(const AccountCommand& command, const AccountCommandOptions& options,
                         std::ostream& out, AuditRecord* change = nullptr);

}  // namespace station
}  // namespace oi
