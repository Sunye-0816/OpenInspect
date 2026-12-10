// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "users_file.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <nlohmann/json.hpp>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "password_hash.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr const char* kFormat = "openinspect.users";
constexpr std::size_t kMaxNameChars = 32;
constexpr std::size_t kMinPasswordChars = 8;
constexpr std::size_t kMaxPasswordBytes = 128;
constexpr std::uintmax_t kMaxFileBytes = 1024 * 1024;

Status invalid(const std::string& message) { return Status(StatusCode::kInvalidArgument, message); }

// 把 UTF-8 解成 Unicode 码位。截断、多余的续字节、过长的编码、代理区和超出 U+10FFFF 都算不合法。
bool decodeUtf8(const std::string& s, std::vector<char32_t>* out) {
    out->clear();
    std::size_t i = 0;
    while (i < s.size()) {
        const auto lead = static_cast<unsigned char>(s[i]);
        char32_t cp = 0;
        std::size_t extra = 0;
        char32_t min_cp = 0;
        if (lead < 0x80) {
            cp = lead;
        } else if ((lead & 0xE0) == 0xC0) {
            cp = lead & 0x1Fu;
            extra = 1;
            min_cp = 0x80;
        } else if ((lead & 0xF0) == 0xE0) {
            cp = lead & 0x0Fu;
            extra = 2;
            min_cp = 0x800;
        } else if ((lead & 0xF8) == 0xF0) {
            cp = lead & 0x07u;
            extra = 3;
            min_cp = 0x10000;
        } else {
            return false;
        }
        if (s.size() - i <= extra) return false;
        for (std::size_t k = 1; k <= extra; ++k) {
            const auto cont = static_cast<unsigned char>(s[i + k]);
            if ((cont & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cont & 0x3Fu);
        }
        if (cp < min_cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        out->push_back(cp);
        i += extra + 1;
    }
    return true;
}

// Unicode 的 White_Space 字符（包括全角空格 U+3000）。
bool isWhiteSpace(char32_t c) {
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F ||
           c == 0x205F || c == 0x3000;
}

bool isControl(char32_t c) { return c <= 0x1F || (c >= 0x7F && c <= 0x9F); }

Status checkKeys(const nlohmann::json& object, const std::set<std::string>& allowed,
                 const std::string& where) {
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (allowed.count(it.key()) == 0) return invalid(where + "unknown key '" + it.key() + "'");
    }
    return Status::Ok();
}

Status getString(const nlohmann::json& object, const char* key, const std::string& where,
                 std::string* out) {
    const auto it = object.find(key);
    if (it == object.end()) return invalid(where + "missing '" + key + "'");
    if (!it->is_string()) return invalid(where + "'" + key + "' must be a string");
    *out = it->get<std::string>();
    return Status::Ok();
}

}  // namespace

const char* roleName(Role role) {
    switch (role) {
        case Role::kViewer:
            return "viewer";
        case Role::kEngineer:
            return "engineer";
        case Role::kAdmin:
            return "admin";
    }
    return "viewer";
}

bool parseRole(const std::string& text, Role* out) {
    for (Role r : {Role::kViewer, Role::kEngineer, Role::kAdmin}) {
        if (text == roleName(r)) {
            *out = r;
            return true;
        }
    }
    return false;
}

const UserAccount* UsersFile::find(const std::string& name) const {
    for (const auto& user : users) {
        if (user.name == name) return &user;
    }
    return nullptr;
}

UserAccount* UsersFile::find(const std::string& name) {
    for (auto& user : users) {
        if (user.name == name) return &user;
    }
    return nullptr;
}

Status validateUserName(const std::string& name) {
    std::vector<char32_t> chars;
    if (!decodeUtf8(name, &chars)) return invalid("the user name is not valid UTF-8");
    if (chars.empty() || chars.size() > kMaxNameChars) {
        return invalid("the user name must be 1 to 32 characters");
    }
    for (char32_t c : chars) {
        if (isWhiteSpace(c) || isControl(c)) {
            return invalid("the user name must not contain spaces or control characters");
        }
    }
    return Status::Ok();
}

Status validateNewPassword(const std::string& password) {
    if (password.size() > kMaxPasswordBytes)
        return invalid("the password must be at most 128 bytes");
    std::vector<char32_t> chars;
    if (!decodeUtf8(password, &chars)) return invalid("the password is not valid UTF-8");
    if (chars.size() < kMinPasswordChars) {
        return invalid("the password must be at least 8 characters");
    }
    return Status::Ok();
}

Status parseUsersFile(const std::string& json_text, UsersFile* out) {
    nlohmann::json root;
    try {
        root = nlohmann::json::parse(json_text);
    } catch (const std::exception& e) {
        return invalid(std::string("not valid JSON: ") + e.what());
    }
    if (!root.is_object()) return invalid("the top level must be a JSON object");
    Status st = checkKeys(root, {"format", "version", "users"}, "");
    if (!st.ok()) return st;
    std::string format;
    st = getString(root, "format", "", &format);
    if (!st.ok()) return st;
    if (format != kFormat) return invalid("'format' must be \"openinspect.users\"");
    const auto version = root.find("version");
    if (version == root.end() || !version->is_number_integer() || *version != 1) {
        return invalid("'version' must be 1");
    }
    const auto users = root.find("users");
    if (users == root.end() || !users->is_array()) return invalid("'users' must be an array");

    UsersFile file;
    for (std::size_t i = 0; i < users->size(); ++i) {
        const nlohmann::json& u = (*users)[i];
        const std::string where = "users[" + std::to_string(i) + "]: ";
        if (!u.is_object()) return invalid(where + "must be an object");
        st = checkKeys(u, {"name", "role", "password"}, where);
        if (!st.ok()) return st;
        UserAccount account;
        std::string role;
        if (!(st = getString(u, "name", where, &account.name)).ok() ||
            !(st = getString(u, "role", where, &role)).ok() ||
            !(st = getString(u, "password", where, &account.password_hash)).ok()) {
            return st;
        }
        st = validateUserName(account.name);
        if (!st.ok()) return invalid(where + st.message());
        if (!parseRole(role, &account.role)) {
            return invalid(where + "'role' must be viewer, engineer or admin");
        }
        if (!isValidPasswordHash(account.password_hash)) {
            return invalid(where +
                           "'password' must be an Argon2id hash written by oi_station, never the "
                           "password itself");
        }
        if (file.find(account.name) != nullptr) {
            return invalid(where + "duplicate user name '" + account.name + "'");
        }
        file.users.push_back(std::move(account));
    }
    *out = std::move(file);
    return Status::Ok();
}

std::string serializeUsersFile(const UsersFile& file) {
    nlohmann::ordered_json root;
    root["format"] = kFormat;
    root["version"] = 1;
    nlohmann::ordered_json users = nlohmann::ordered_json::array();
    for (const auto& account : file.users) {
        nlohmann::ordered_json u;
        u["name"] = account.name;
        u["role"] = roleName(account.role);
        u["password"] = account.password_hash;
        users.push_back(std::move(u));
    }
    root["users"] = std::move(users);
    return root.dump(2, ' ', false, nlohmann::ordered_json::error_handler_t::replace) + "\n";
}

Status loadUsersFile(const std::string& utf8_path, UsersFile* out) {
    const fs::path path = fs::u8path(utf8_path);
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        return Status(StatusCode::kNotFound, "users file not found: " + utf8_path);
    }
    const std::uintmax_t size = fs::file_size(path, ec);
    if (ec || size > kMaxFileBytes) {
        return invalid(utf8_path + ": the users file is larger than 1 MiB");
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return Status(StatusCode::kNotFound, "cannot open users file: " + utf8_path);
    std::ostringstream text;
    text << in.rdbuf();
    UsersFile file;
    const Status st = parseUsersFile(text.str(), &file);
    if (!st.ok()) return Status(st.code(), utf8_path + ": " + st.message());
    *out = std::move(file);
    return Status::Ok();
}

Status saveUsersFile(const std::string& utf8_path, const UsersFile& file) {
    const fs::path target = fs::u8path(utf8_path);
    std::error_code ec;
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    std::random_device rd;
    fs::path tmp = target;
    tmp += fs::u8path(".tmp-" + std::to_string(rd()));
    const std::string text = serializeUsersFile(file);
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            out.close();
            fs::remove(tmp, ec);
            return Status(StatusCode::kInternal, "cannot write " + tmp.u8string());
        }
    }
    // 账号文件里只有哈希，但也不需要别人能读。Windows 上这只影响只读属性，权限看目录的设置。
    fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace,
                    ec);
    fs::rename(tmp, target, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(tmp, ignored);
        return Status(StatusCode::kInternal,
                      "cannot replace users file " + utf8_path + ": " + ec.message());
    }
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
