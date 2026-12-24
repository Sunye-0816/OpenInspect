// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "auth.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iostream>
#include <system_error>
#include <utility>
#include <vector>

#include "base64.h"
#include "password_hash.h"
#include "secure_random.h"
#include "station_log.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kTokenBytes = 32;
// 查令牌时最多每秒看一次账号文件。
constexpr auto kRefreshInterval = std::chrono::seconds(1);
// 过期的令牌再记 12 小时，好回答 token_expired 而不是 token_invalid。
constexpr auto kKeepExpired = std::chrono::hours(12);
// 这么久没再失败的，之前的失败次数不再算“连续”。
constexpr auto kForgetFailures = std::chrono::minutes(15);
constexpr std::size_t kMaxTrackedFailures = 4096;

// 名字不存在时拿它算一次哈希，结果一定对不上。参数和新账号的一样；账号文件里有账号时换成和第一个
// 账号参数相同的（dummyHashLike），耗时和密码不对时一样。
constexpr char kDummyHash[] =
    "$argon2id$v=19$m=65536,t=3,p=4$AAAAAAAAAAAAAAAAAAAAAA$"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";

// 和 phc 的算法、参数、盐和哈希的长度都相同，盐和哈希全是 0 的 PHC 字符串。
std::string dummyHashLike(const std::string& phc) {
    // "$argon2id$v=19$m=65536,t=3,p=4$<盐>$<哈希>" 按 '$' 分成 6 段，第一段为空。
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t dollar = phc.find('$', start);
        parts.push_back(phc.substr(start, dollar - start));
        if (dollar == std::string::npos) break;
        start = dollar + 1;
    }
    if (parts.size() != 6 || !parts[0].empty()) return kDummyHash;
    const std::string dummy = "$" + parts[1] + "$" + parts[2] + "$" + parts[3] + "$" +
                              std::string(parts[4].size(), 'A') + "$" +
                              std::string(parts[5].size(), 'A');
    return isValidPasswordHash(dummy) ? dummy : kDummyHash;
}

// 不提前结束的比较，耗时和第几个字符不同无关。
bool constantTimeEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<unsigned char>(
            diff | (static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i])));
    }
    return diff == 0;
}

// 要改、要列账号时读账号文件。读不了都算 kUnavailable，原因写日志。
Status loadForChange(const std::string& path, UsersFile* users) {
    const Status st = loadUsersFile(path, users);
    if (st.ok()) return st;
    logError("[oi_station] " + st.message());
    return Status(StatusCode::kUnavailable, "the users file cannot be read, see the service log");
}

Status noSuchUser(const std::string& name, std::string* reason) {
    *reason = "user_not_found";
    return Status(StatusCode::kNotFound, "no user '" + name + "'");
}

}  // namespace

Authenticator::Authenticator(AuthOptions options)
    : options_(std::move(options)), dummy_hash_(kDummyHash) {
    if (!options_.clock) options_.clock = [] { return std::chrono::system_clock::now(); };
}

void Authenticator::setUsersLocked(UsersFile users) {
    users_ = std::move(users);
    users_valid_ = true;
    unreadable_ = false;
    dummy_hash_ =
        users_.users.empty() ? kDummyHash : dummyHashLike(users_.users.front().password_hash);
}

TimePoint Authenticator::now() const { return options_.clock(); }

Status Authenticator::loadUsers() {
    if (options_.users_file.empty()) return Status::Ok();
    std::lock_guard<std::mutex> lock(mutex_);
    UsersFile fresh;
    const Status st = loadUsersFile(options_.users_file, &fresh);
    if (!st.ok()) {
        users_valid_ = false;
        return st;
    }
    const fs::path path = fs::u8path(options_.users_file);
    std::error_code ec;
    stamp_.exists = true;
    stamp_.size = fs::file_size(path, ec);
    stamp_.mtime = fs::last_write_time(path, ec);
    setUsersLocked(std::move(fresh));
    last_refresh_ = now();
    return Status::Ok();
}

std::size_t Authenticator::userCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return users_valid_ ? users_.users.size() : 0;
}

void Authenticator::refreshUsersLocked(TimePoint t, bool force) {
    if (options_.users_file.empty()) return;
    if (!force && t >= last_refresh_ && t - last_refresh_ < kRefreshInterval) return;
    last_refresh_ = t;

    const fs::path path = fs::u8path(options_.users_file);
    FileStamp stamp;
    std::error_code ec;
    stamp.exists = fs::is_regular_file(path, ec);
    if (stamp.exists) {
        stamp.size = fs::file_size(path, ec);
        stamp.mtime = fs::last_write_time(path, ec);
    }
    if (stamp == stamp_) return;  // 没改过（坏的文件也不重复报错）
    stamp_ = stamp;

    UsersFile fresh;
    const Status st = loadUsersFile(options_.users_file, &fresh);
    if (!st.ok()) {
        // 一时打不开（被杀毒、备份软件占着）的文件没有变，也要再读；日志只写一次。
        const bool logged = unreadable_;
        unreadable_ = st.code() == StatusCode::kInternal;
        if (unreadable_) stamp_.size = UINTMAX_MAX;
        users_valid_ = false;
        if (!logged || !unreadable_) {
            logError("[oi_station] " + st.message() + " (logins are refused until it is fixed)");
        }
        return;
    }
    dropSessionsLocked(fresh);
    setUsersLocked(std::move(fresh));
}

void Authenticator::dropSessionsLocked(const UsersFile& users) {
    sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(),
                                   [&](const Session& s) {
                                       const UserAccount* u = users.find(s.user);
                                       return u == nullptr || u->role != s.role ||
                                              u->password_hash != s.password_hash;
                                   }),
                    sessions_.end());
}

bool Authenticator::recordFailureLocked(const std::pair<std::string, std::string>& key,
                                        TimePoint t) {
    if (failures_.size() >= kMaxTrackedFailures / 4) {
        for (auto it = failures_.begin(); it != failures_.end();) {
            const bool idle = t - it->second.last > kForgetFailures && it->second.locked_until <= t;
            it = idle ? failures_.erase(it) : std::next(it);
        }
    }
    if (failures_.size() >= kMaxTrackedFailures && failures_.count(key) == 0) return false;
    Failures& f = failures_[key];
    if (f.count > 0 && t - f.last > kForgetFailures) f.count = 0;
    f.last = t;
    if (++f.count < options_.max_failures) return false;
    f.count = 0;
    f.locked_until = t + options_.lockout;
    return true;
}

void Authenticator::addSessionLocked(Session session, TimePoint t) {
    sessions_.erase(
        std::remove_if(sessions_.begin(), sessions_.end(),
                       [&](const Session& s) { return t >= s.expires_at + kKeepExpired; }),
        sessions_.end());
    while (!sessions_.empty() && sessions_.size() >= options_.max_sessions) {
        // 先丢已经过期的，再丢最早登录的。
        auto victim = std::min_element(sessions_.begin(), sessions_.end(),
                                       [&](const Session& a, const Session& b) {
                                           const bool a_expired = t >= a.expires_at;
                                           const bool b_expired = t >= b.expires_at;
                                           if (a_expired != b_expired) return a_expired;
                                           return a.issued_at < b.issued_at;
                                       });
        sessions_.erase(victim);
    }
    sessions_.push_back(std::move(session));
}

LoginOutcome Authenticator::verifyLocked(std::unique_lock<std::mutex>* lock,
                                         const std::string& client, const std::string& user,
                                         const std::string& password, const UserAccount** account,
                                         LoginResult* result) {
    const std::pair<std::string, std::string> key(client, user);
    TimePoint t = now();
    if (options_.users_file.empty()) return LoginOutcome::kNoAccounts;
    refreshUsersLocked(t, true);
    if (!users_valid_) return LoginOutcome::kUsersFileInvalid;
    if (users_.users.empty()) return LoginOutcome::kNoUsers;
    const auto it = failures_.find(key);
    if (it != failures_.end() && it->second.locked_until > t) {
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(it->second.locked_until - t);
        result->retry_after_sec = static_cast<int>((left.count() + 999) / 1000);
        return LoginOutcome::kLockedOut;
    }
    const UserAccount* found = users_.find(user);
    const std::string hash = found != nullptr ? found->password_hash : dummy_hash_;
    bool match = found != nullptr;
    lock->unlock();

    // 一次只算一个哈希。正在算的和排队的已经够多时直接拒绝。
    if (pending_logins_.fetch_add(1) >= options_.max_pending_logins) {
        pending_logins_.fetch_sub(1);
        lock->lock();
        return LoginOutcome::kBusy;
    }
    {
        std::lock_guard<std::mutex> hash_lock(hash_mutex_);
        match = verifyPassword(password, hash) && match;
    }
    pending_logins_.fetch_sub(1);

    lock->lock();
    t = now();
    if (match) {
        // 算哈希的时候账号文件可能改了：账号还在、密码没变才算数。
        refreshUsersLocked(t, true);
        if (!users_valid_) return LoginOutcome::kUsersFileInvalid;
        *account = users_.find(user);
        match = *account != nullptr && (*account)->password_hash == hash;
    }
    if (!match) {
        if (recordFailureLocked(key, t)) {
            result->locked_for_sec = static_cast<int>(options_.lockout.count());
        }
        return LoginOutcome::kBadCredentials;
    }
    failures_.erase(key);
    return LoginOutcome::kOk;
}

LoginOutcome Authenticator::login(const std::string& client, const std::string& user,
                                  const std::string& password, LoginResult* result) {
    std::unique_lock<std::mutex> lock(mutex_);
    const UserAccount* account = nullptr;
    const LoginOutcome outcome = verifyLocked(&lock, client, user, password, &account, result);
    if (outcome != LoginOutcome::kOk) return outcome;
    std::string token(kTokenBytes, '\0');
    if (!secureRandomBytes(&token[0], token.size()).ok()) return LoginOutcome::kInternal;
    const TimePoint t = now();
    Session session;
    session.token = encodeBase64(reinterpret_cast<const std::uint8_t*>(token.data()), token.size(),
                                 Base64Alphabet::kUrl);
    wipeString(&token);
    session.user = account->name;
    session.role = account->role;
    session.password_hash = account->password_hash;
    session.issued_at = t;
    session.expires_at = t + options_.token_lifetime;

    result->token = session.token;
    result->identity.user = session.user;
    result->identity.role = session.role;
    result->identity.expires_at = session.expires_at;
    addSessionLocked(std::move(session), t);
    return LoginOutcome::kOk;
}

LoginOutcome Authenticator::checkPassword(const std::string& client, const std::string& user,
                                          const std::string& password, UserAccount* account,
                                          LoginResult* result) {
    std::unique_lock<std::mutex> lock(mutex_);
    const UserAccount* found = nullptr;
    const LoginOutcome outcome = verifyLocked(&lock, client, user, password, &found, result);
    if (outcome == LoginOutcome::kOk) *account = *found;
    return outcome;
}

std::optional<Role> Authenticator::currentRole(const UserAccount& account) {
    std::lock_guard<std::mutex> lock(mutex_);
    refreshUsersLocked(now(), false);
    const UserAccount* found = users_.find(account.name);
    if (found == nullptr || found->password_hash != account.password_hash) return std::nullopt;
    return found->role;
}

TokenCheck Authenticator::check(const std::string& token, TokenIdentity* identity) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    refreshUsersLocked(t, false);
    for (const Session& s : sessions_) {
        if (!constantTimeEquals(token, s.token)) continue;
        if (t >= s.expires_at) return TokenCheck::kExpired;
        identity->user = s.user;
        identity->role = s.role;
        identity->expires_at = s.expires_at;
        return TokenCheck::kValid;
    }
    return TokenCheck::kInvalid;
}

bool Authenticator::logout(const std::string& token, TokenIdentity* identity) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
        if (!constantTimeEquals(token, it->token)) continue;
        const bool valid = t < it->expires_at;
        if (valid) {
            identity->user = it->user;
            identity->role = it->role;
            identity->expires_at = it->expires_at;
        }
        sessions_.erase(it);
        return valid;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 管账号（3.26）
// ---------------------------------------------------------------------------

Status Authenticator::listUsers(std::vector<UserAccount>* users) const {
    UsersFile file;
    const Status st = loadForChange(options_.users_file, &file);
    if (st.ok()) *users = std::move(file.users);
    return st;
}

Status Authenticator::hashNewPassword(const std::string& password, std::string* phc,
                                      std::string* reason) {
    Status st = validateNewPassword(password);
    if (!st.ok()) {
        *reason = "bad_password";
        return st;
    }
    if (pending_logins_.fetch_add(1) >= options_.max_pending_logins) {
        st = Status(StatusCode::kUnavailable, "too many logins at once, try again");
    } else {
        std::lock_guard<std::mutex> hash_lock(hash_mutex_);
        st = hashPassword(password, options_.hash_params, phc);
    }
    pending_logins_.fetch_sub(1);
    return st;
}

Status Authenticator::changeUsers(const std::string& token,
                                  const std::function<Status(UsersFile*)>& change,
                                  std::string* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TimePoint t = now();
    refreshUsersLocked(t, true);
    const auto self = std::find_if(sessions_.begin(), sessions_.end(), [&](const Session& s) {
        return constantTimeEquals(token, s.token) && t < s.expires_at;
    });
    if (self == sessions_.end()) {
        *reason = "token_invalid";
        return Status(StatusCode::kPermissionDenied, "your account was changed, log in again");
    }
    // 不拿内存里的改：文件的时间和大小看不出来的改动也不能盖掉。
    UsersFile users;
    Status st = loadForChange(options_.users_file, &users);
    if (!st.ok()) return st;
    const std::string before = serializeUsersFile(users);
    st = change(&users);
    if (!st.ok() || serializeUsersFile(users) == before) return st;
    st = saveUsersFile(options_.users_file, users);
    if (!st.ok()) return st;
    if (const UserAccount* own = users.find(self->user)) self->password_hash = own->password_hash;
    dropSessionsLocked(users);
    setUsersLocked(std::move(users));
    // 不会和真的文件一样：下次再读一遍，存完的一刹那命令行可能又改了。
    stamp_.size = UINTMAX_MAX;
    return Status::Ok();
}

Status Authenticator::addUser(const std::string& token, const std::string& name, Role role,
                              const std::string& password, std::string* reason) {
    UserAccount account;
    account.name = name;
    account.role = role;
    Status st = validateUserName(name);
    if (!st.ok()) {
        *reason = "bad_name";
        return st;
    }
    st = hashNewPassword(password, &account.password_hash, reason);
    if (!st.ok()) return st;
    return changeUsers(
        token,
        [&](UsersFile* users) {
            if (users->find(name) != nullptr) {
                *reason = "user_exists";
                return Status(StatusCode::kAlreadyExists, "user '" + name + "' already exists");
            }
            users->users.push_back(account);
            return Status::Ok();
        },
        reason);
}

Status Authenticator::setRole(const std::string& token, const std::string& name, Role role,
                              Role* old_role, std::string* reason) {
    return changeUsers(
        token,
        [&](UsersFile* users) {
            UserAccount* user = users->find(name);
            if (user == nullptr) return noSuchUser(name, reason);
            *old_role = user->role;
            user->role = role;
            return Status::Ok();
        },
        reason);
}

Status Authenticator::setPassword(const std::string& token, const std::string& name,
                                  const std::string& password, Role* role, std::string* reason) {
    std::string hash;
    const Status st = hashNewPassword(password, &hash, reason);
    if (!st.ok()) return st;
    return changeUsers(
        token,
        [&](UsersFile* users) {
            UserAccount* user = users->find(name);
            if (user == nullptr) return noSuchUser(name, reason);
            *role = user->role;
            user->password_hash = hash;
            return Status::Ok();
        },
        reason);
}

Status Authenticator::removeUser(const std::string& token, const std::string& name, Role* old_role,
                                 std::string* reason) {
    return changeUsers(
        token,
        [&](UsersFile* users) {
            const UserAccount* user = users->find(name);
            if (user == nullptr) return noSuchUser(name, reason);
            *old_role = user->role;
            users->users.erase(users->users.begin() + (user - users->users.data()));
            return Status::Ok();
        },
        reason);
}

}  // namespace station
}  // namespace oi
