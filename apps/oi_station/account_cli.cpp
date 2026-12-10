// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "account_cli.h"

#include <ostream>
#include <string>
#include <utility>

namespace oi {
namespace station {
namespace {

Status userNotFound(const AccountCommand& command) {
    return Status(StatusCode::kNotFound, "no user '" + command.name + "' in " + command.users_file);
}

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

}  // namespace

Status runAccountCommand(const AccountCommand& command, const AccountCommandOptions& options,
                         std::ostream& out, AuditRecord* change) {
    AuditRecord unused;
    AuditRecord& record = change != nullptr ? *change : unused;
    record = AuditRecord{};
    // 账号文件改好以后填上审计日志的一条。
    const auto changed = [&](const char* action, Json detail) {
        record.action = action;
        record.target = command.name;
        detail["users_file"] = command.users_file;
        record.detail = std::move(detail);
    };

    UsersFile file;
    Status st = loadUsersFile(command.users_file, &file);
    // 只有加账号时可以从没有账号文件开始。
    const bool new_file =
        st.code() == StatusCode::kNotFound && command.action == AccountAction::kAdd;
    if (!st.ok() && !new_file) return st;

    if (command.action == AccountAction::kList) {
        for (const auto& user : file.users) out << user.name << "  " << roleName(user.role) << "\n";
        if (file.users.empty()) out << "no users in " << command.users_file << "\n";
        return Status::Ok();
    }

    UserAccount* user = file.find(command.name);
    switch (command.action) {
        case AccountAction::kAdd: {
            st = validateUserName(command.name);
            if (!st.ok()) return st;
            if (user != nullptr) {
                return Status(StatusCode::kAlreadyExists,
                              "user '" + command.name + "' already exists in " +
                                  command.users_file +
                                  "; use --set-password or --set-role to change it");
            }
            UserAccount account;
            account.name = command.name;
            account.role = command.role;
            st = newPasswordHash(command, options, &account.password_hash);
            if (!st.ok()) return st;
            file.users.push_back(std::move(account));
            st = saveUsersFile(command.users_file, file);
            if (!st.ok()) return st;
            out << "added user '" << command.name << "' (" << roleName(command.role) << ") to "
                << command.users_file << "\n";
            changed("user.add", Json{{"role", roleName(command.role)}});
            return Status::Ok();
        }
        case AccountAction::kSetPassword: {
            if (user == nullptr) return userNotFound(command);
            st = newPasswordHash(command, options, &user->password_hash);
            if (!st.ok()) return st;
            st = saveUsersFile(command.users_file, file);
            if (!st.ok()) return st;
            out << "changed the password of '" << command.name << "'\n";
            changed("user.set_password", Json::object());
            return Status::Ok();
        }
        case AccountAction::kSetRole: {
            if (user == nullptr) return userNotFound(command);
            if (user->role == command.role) {
                out << "user '" << command.name << "' is already " << roleName(command.role)
                    << "\n";
                return Status::Ok();
            }
            const Role old_role = user->role;
            user->role = command.role;
            st = saveUsersFile(command.users_file, file);
            if (!st.ok()) return st;
            out << "changed the role of '" << command.name << "' from " << roleName(old_role)
                << " to " << roleName(command.role) << "\n";
            changed("user.set_role",
                    Json{{"old_role", roleName(old_role)}, {"new_role", roleName(command.role)}});
            return Status::Ok();
        }
        case AccountAction::kRemove: {
            if (user == nullptr) return userNotFound(command);
            const Role old_role = user->role;
            file.users.erase(file.users.begin() + (user - file.users.data()));
            st = saveUsersFile(command.users_file, file);
            if (!st.ok()) return st;
            out << "removed user '" << command.name << "' from " << command.users_file << "\n";
            changed("user.remove", Json{{"role", roleName(old_role)}});
            return Status::Ok();
        }
        case AccountAction::kList:
            break;
    }
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
