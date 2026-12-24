// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 登录和令牌（docs/api/service-api.md 第 2 节）：用账号文件里的名字和密码换令牌，令牌只存在内存里。
// - 令牌是系统随机数生成的 32 字节，写成 base64url（43 个字符），有效期 12
// 小时，从登录时算，不续期。
// - 同一个客户端地址对同一个名字连续失败 5 次后锁 5 分钟；登录成功时清零。15 分钟没有再失败的，
//   之前的失败次数不再算“连续”。
// - 名字不存在时也算一次哈希（参数和账号文件里第一个账号的相同），耗时和密码不对时一样，
//   不暴露账号是否存在。
// - 一次只算一个哈希，别的登录排队；排队的太多时直接拒绝，不占住处理请求的线程。
// - 每次登录、每次查令牌（最多每秒一次）看账号文件的修改时间和大小，改过就重新读：被删掉的账号、
//   改了角色或密码的账号，已经发出的令牌立即作废。账号文件读不了或格式不对时拒绝新的登录，已经发出的
//   令牌照常能用，文件改好后再比较。
// - 从接口改账号（3.26）：重新读账号文件（命令行也会改），改一处，存回去，被改的账号的令牌作废。
// 不依赖 HTTP 库，可以单独测试。所有方法都可以从多个线程同时调用。
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "oi/status.h"
#include "password_hash.h"
#include "users_file.h"

namespace oi {
namespace station {

using TimePoint = std::chrono::system_clock::time_point;

struct AuthOptions {
    std::string users_file;            // UTF-8 路径；空表示没有账号，登录总是失败
    std::function<TimePoint()> clock;  // 空时用系统时钟（测试里换成假时钟）
    std::chrono::seconds token_lifetime{12 * 3600};
    int max_failures = 5;
    std::chrono::seconds lockout{5 * 60};
    std::size_t max_sessions = 256;      // 超过时先丢过期的，再丢最早登录的
    std::size_t max_pending_logins = 4;  // 正在算和排队算哈希的登录、改密码最多几个
    Argon2Params hash_params;            // 新密码的哈希用的参数。只有测试会改小
};

// 令牌代表的身份。
struct TokenIdentity {
    std::string user;
    Role role = Role::kViewer;
    TimePoint expires_at;
};

enum class TokenCheck { kValid, kInvalid, kExpired };

enum class LoginOutcome {
    kOk,
    kBadCredentials,    // 名字不存在或者密码不对
    kLockedOut,         // 失败次数太多，LoginResult::retry_after_sec 秒后再试
    kNoAccounts,        // 服务启动时没给账号文件
    kNoUsers,           // 账号文件里一个账号都没有
    kUsersFileInvalid,  // 账号文件读不了或格式不对
    kBusy,              // 排队算哈希的登录太多
    kInternal,          // 系统随机数出错
};

struct LoginResult {
    std::string token;
    TokenIdentity identity;
    int retry_after_sec = 0;  // kLockedOut 时，还要等几秒
    int locked_for_sec = 0;  // kBadCredentials 时，这次失败让这个名字被锁住了几秒（写审计日志用）
};

class Authenticator {
public:
    explicit Authenticator(AuthOptions options);

    // 启动时读账号文件。没给账号文件时什么也不做；读不了、格式不对时返回错误。
    Status loadUsers();

    bool hasUsersFile() const { return !options_.users_file.empty(); }
    std::size_t userCount() const;

    LoginOutcome login(const std::string& client, const std::string& user,
                       const std::string& password, LoginResult* result);

    // 只核对名字和密码，不发令牌，失败次数和 login() 算在一起。成功时 *account 是这个账号。
    LoginOutcome checkPassword(const std::string& client, const std::string& user,
                               const std::string& password, UserAccount* account,
                               LoginResult* result);

    // checkPassword() 给出的账号现在的角色；账号删了、密码改了时为空。给不用令牌的 OPC UA 用。
    std::optional<Role> currentRole(const UserAccount& account);

    TokenCheck check(const std::string& token, TokenIdentity* identity);

    // 退出登录：令牌作废。令牌认识而且没过期时返回 true 并给出身份（写审计日志用）。
    bool logout(const std::string& token, TokenIdentity* identity);

    // 下面几个管账号（3.26）。
    // - 出错时 *reason 是接口的 reason，没有细分时不动它。
    // - 账号文件读不了、排队的太多返回 kUnavailable。
    // - token 是在改的人的令牌：真的改之前再查一次，他自己可能刚被别人删了（token_invalid）。
    //   改完他这次登录接着能用，哪怕改的是自己的密码。
    Status listUsers(std::vector<UserAccount>* users) const;
    Status addUser(const std::string& token, const std::string& name, Role role,
                   const std::string& password, std::string* reason);
    // *old_role 是原来的角色；和 role 一样时什么都没改。
    Status setRole(const std::string& token, const std::string& name, Role role, Role* old_role,
                   std::string* reason);
    // *role、*old_role 是这个账号的角色。
    Status setPassword(const std::string& token, const std::string& name,
                       const std::string& password, Role* role, std::string* reason);
    Status removeUser(const std::string& token, const std::string& name, Role* old_role,
                      std::string* reason);

private:
    struct Session {
        std::string token;
        std::string user;
        Role role = Role::kViewer;
        std::string password_hash;  // 改了密码的账号，令牌也作废
        TimePoint issued_at;
        TimePoint expires_at;
    };
    struct Failures {
        int count = 0;
        TimePoint last;
        TimePoint locked_until;
    };
    struct FileStamp {
        bool exists = false;
        std::uintmax_t size = 0;
        std::filesystem::file_time_type mtime;
        bool operator==(const FileStamp& o) const {
            return exists == o.exists && size == o.size && mtime == o.mtime;
        }
    };

    TimePoint now() const;
    void setUsersLocked(UsersFile users);
    void refreshUsersLocked(TimePoint now, bool force);
    // 去掉账号已经不在、角色或密码和 users 里不一样的令牌。
    void dropSessionsLocked(const UsersFile& users);
    // 核对名字和密码。调用时拿着锁，算哈希的时候放开。成功时 *account 指向 users_ 里的账号。
    LoginOutcome verifyLocked(std::unique_lock<std::mutex>* lock, const std::string& client,
                              const std::string& user, const std::string& password,
                              const UserAccount** account, LoginResult* result);
    Status hashNewPassword(const std::string& password, std::string* phc, std::string* reason);
    Status changeUsers(const std::string& token, const std::function<Status(UsersFile*)>& change,
                       std::string* reason);
    // 记一次失败。这次失败让这个名字被锁住时返回 true。
    bool recordFailureLocked(const std::pair<std::string, std::string>& key, TimePoint now);
    void addSessionLocked(Session session, TimePoint now);

    AuthOptions options_;
    mutable std::mutex mutex_;  // 保护下面的账号、令牌和失败次数
    UsersFile users_;
    bool users_valid_ = false;
    bool unreadable_ = false;  // 上一次读账号文件时打不开
    std::string dummy_hash_;   // 名字不存在时算的哈希
    FileStamp stamp_;
    TimePoint last_refresh_;
    std::vector<Session> sessions_;
    std::map<std::pair<std::string, std::string>, Failures> failures_;  // (客户端地址, 名字)

    std::mutex hash_mutex_;  // 一次只算一个哈希
    std::atomic<std::size_t> pending_logins_{0};
};

}  // namespace station
}  // namespace oi
