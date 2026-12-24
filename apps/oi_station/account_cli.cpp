// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "account_cli.h"

#include <ostream>
#include <string>
#include <utility>

namespace oi {
namespace station {
namespace {

// 读新密码并检查规定；要确认时再读一遍比较。成功时密码在 *out 里，用完由调用方擦掉。
Status readNewPassword(const AccountCommand& command, const AccountCommandOptions& options,
                       std::string* out) {
    if (!options.read_password) return Status(StatusCode::kInternal, "no password reader");
    Status st = options.read_password("New password for '" + command.name + "': ", out);
    if (st.ok()) st = validateNewPassword(*out);
    if (st.ok() && options.confirm_password) {
        std::string again;
        st = options.read_password("Repeat the password: ", &again);
        if (st.ok() && again != *out) {
            st = Status(StatusCode::kInvalidArgument, "the two passwords do not match");
        }
        wipeString(&again);
    }
    if (!st.ok()) wipeString(out);
    return st;
}

Status newPasswordHash(const AccountCommand& command, const AccountCommandOptions& options,
                       std::string* phc) {
    std::string password;
    Status st = readNewPassword(command, options, &password);
    if (!st.ok()) return st;
    st = hashPassword(password, options.hash_params, phc);
    wipeString(&password);
    return st;
}

// 在 *file 里做这条命令（不是 kList）。text 是写到 out 的那一行，action、detail 是审计日志的内容，
// 没改时 action 为空。
struct Change {
    std::string text;
    std::string action;
    Json detail = Json::object();
};

Status applyCommand(const AccountCommand& command, const std::string& password_hash,
                    UsersFile* file, Change* change) {
    UserAccount* user = file->find(command.name);
    if (command.action == AccountAction::kAdd) {
        const Status st = validateUserName(command.name);
        if (!st.ok()) return st;
        if (user != nullptr) {
            return Status(StatusCode::kAlreadyExists,
                          "user '" + command.name + "' already exists in " + command.users_file +
                              "; use --set-password or --set-role to change it");
        }
        file->users.push_back({command.name, command.role, password_hash});
        change->text = "added user '" + command.name + "' (" + roleName(command.role) + ") to " +
                       command.users_file;
        change->action = "user.add";
        change->detail["role"] = roleName(command.role);
        return Status::Ok();
    }
    if (user == nullptr) {
        return Status(StatusCode::kNotFound,
                      "no user '" + command.name + "' in " + command.users_file);
    }
    const Role old_role = user->role;
    switch (command.action) {
        case AccountAction::kSetPassword:
            user->password_hash = password_hash;
            change->text = "changed the password of '" + command.name + "'";
            change->action = "user.set_password";
            break;
        case AccountAction::kSetRole:
            if (old_role == command.role) {
                change->text = "user '" + command.name + "' is already " + roleName(command.role);
                break;
            }
            user->role = command.role;
            change->text = "changed the role of '" + command.name + "' from " + roleName(old_role) +
                           " to " + roleName(command.role);
            change->action = "user.set_role";
            change->detail["old_role"] = roleName(old_role);
            change->detail["new_role"] = roleName(command.role);
            break;
        case AccountAction::kRemove:
            file->users.erase(file->users.begin() + (user - file->users.data()));
            change->text = "removed user '" + command.name + "' from " + command.users_file;
            change->action = "user.remove";
            change->detail["role"] = roleName(old_role);
            break;
        case AccountAction::kAdd:
        case AccountAction::kList:
            break;
    }
    return Status::Ok();
}

}  // namespace

Status runAccountCommand(const AccountCommand& command, const AccountCommandOptions& options,
                         std::ostream& out, AuditRecord* change) {
    if (change != nullptr) *change = AuditRecord{};
    UsersFile file;
    const auto load = [&] {
        file = UsersFile{};
        const Status st = loadUsersFile(command.users_file, &file);
        // 只有加账号时可以从没有账号文件开始。
        const bool new_file =
            st.code() == StatusCode::kNotFound && command.action == AccountAction::kAdd;
        return new_file ? Status::Ok() : st;
    };
    Status st = load();
    if (!st.ok()) return st;

    if (command.action == AccountAction::kList) {
        for (const auto& user : file.users) out << user.name << "  " << roleName(user.role) << "\n";
        if (file.users.empty()) out << "no users in " << command.users_file << "\n";
        return Status::Ok();
    }

    std::string password_hash;
    if (command.action == AccountAction::kAdd || command.action == AccountAction::kSetPassword) {
        // 先试一遍，做不了的不问密码。输密码要好一会儿，服务可能正好改了账号文件，所以输完再读一遍。
        Change trial;
        st = applyCommand(command, password_hash, &file, &trial);
        if (st.ok()) st = newPasswordHash(command, options, &password_hash);
        if (st.ok()) st = load();
        if (!st.ok()) return st;
    }
    Change done;
    st = applyCommand(command, password_hash, &file, &done);
    if (st.ok() && !done.action.empty()) st = saveUsersFile(command.users_file, file);
    if (!st.ok()) return st;
    out << done.text << "\n";
    if (change != nullptr && !done.action.empty()) {
        change->action = done.action;
        change->target = command.name;
        change->detail = std::move(done.detail);
        change->detail["users_file"] = command.users_file;
    }
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
