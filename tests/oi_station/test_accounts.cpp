// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_station 账号部分的测试（docs/api/service-api.md 第 2 节“账号文件”）：
// 1. 不补 '=' 的 base64（RFC 4648 第 10 节的例子）和系统随机数；
// 2. Argon2id：Monocypher 按 C++ 编译后对上 RFC 9106 第 5.3 节的测试向量；PHC 字符串对上参考实现
//    （phc-winner-argon2 的 src/test.c，另用 argon2-cffi 25.1.0
//    算过）的结果；格式不对、参数超范围的 哈希一律不认；
// 3. 名字和密码的规定、账号文件的严格解析、保存（中文路径、覆盖已有文件、不留临时文件）；
// 4. 管账号的命令：加、改密码、改角色、删、列，出错时账号文件不变，文件里没有明文密码；改了账号
//    文件的命令给出审计日志的一条。
// 退出码 = 失败的检查数。
#include <monocypher.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "account_cli.h"
#include "base64.h"
#include "file_write.h"
#include "password_hash.h"
#include "secure_random.h"
#include "users_file.h"

namespace {

namespace fs = std::filesystem;
using oi::StatusCode;
using oi::station::Argon2Params;
using oi::station::Base64Alphabet;
using oi::station::Role;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() /
               fs::u8path("oi_station_账号_" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void writeFile(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

std::vector<std::uint8_t> bytesOf(const std::string& s) {
    return std::vector<std::uint8_t>(s.begin(), s.end());
}

std::string hex(const std::uint8_t* data, std::size_t size) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < size; ++i) {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 15];
    }
    return out;
}

Argon2Params cheapParams() {
    Argon2Params p;
    p.memory_kib = 64;
    p.passes = 1;
    p.lanes = 1;
    return p;
}

// ---------------------------------------------------------------------------
// base64 和随机数
// ---------------------------------------------------------------------------

void testBase64() {
    const struct {
        const char* plain;
        const char* encoded;
    } kRfc4648[] = {
        {"", ""},           {"f", "Zg"},          {"fo", "Zm8"},         {"foo", "Zm9v"},
        {"foob", "Zm9vYg"}, {"fooba", "Zm9vYmE"}, {"foobar", "Zm9vYmFy"}};
    for (const auto& v : kRfc4648) {
        const std::vector<std::uint8_t> plain = bytesOf(v.plain);
        CHECK(oi::station::encodeBase64(plain.data(), plain.size(), Base64Alphabet::kStandard) ==
              v.encoded);
        std::vector<std::uint8_t> decoded{0xEE};
        CHECK(oi::station::decodeBase64(v.encoded, Base64Alphabet::kStandard, &decoded));
        CHECK(decoded == plain);
    }

    // 两个字母表只有 62、63 两个字符不同。
    const std::uint8_t high[] = {0xFB, 0xFF, 0xBF};
    CHECK(oi::station::encodeBase64(high, 3, Base64Alphabet::kStandard) == "+/+/");
    CHECK(oi::station::encodeBase64(high, 3, Base64Alphabet::kUrl) == "-_-_");
    std::vector<std::uint8_t> out;
    CHECK(oi::station::decodeBase64("-_-_", Base64Alphabet::kUrl, &out) &&
          out == std::vector<std::uint8_t>(high, high + 3));
    CHECK(!oi::station::decodeBase64("-_-_", Base64Alphabet::kStandard, &out));
    CHECK(!oi::station::decodeBase64("+/+/", Base64Alphabet::kUrl, &out));

    // 各种长度来回一遍。
    std::mt19937 rng(7);
    for (std::size_t n = 0; n <= 40; ++n) {
        std::vector<std::uint8_t> data(n);
        for (auto& b : data) b = static_cast<std::uint8_t>(rng());
        for (Base64Alphabet a : {Base64Alphabet::kStandard, Base64Alphabet::kUrl}) {
            const std::string text = oi::station::encodeBase64(data.data(), data.size(), a);
            CHECK(text.size() == (n * 4 + 2) / 3);
            std::vector<std::uint8_t> back;
            CHECK(oi::station::decodeBase64(text, a, &back) && back == data);
        }
    }

    // 补了 '='、长度不对、字母表以外的字符、多出来的位不是 0（同一串字节只有一种写法）。
    out = {1, 2, 3};
    CHECK(!oi::station::decodeBase64("Zg==", Base64Alphabet::kStandard, &out));
    CHECK(!oi::station::decodeBase64("Zm9vY", Base64Alphabet::kStandard, &out));
    CHECK(!oi::station::decodeBase64("Zm9v!", Base64Alphabet::kStandard, &out));
    CHECK(!oi::station::decodeBase64("Zm 9v", Base64Alphabet::kStandard, &out));
    CHECK(!oi::station::decodeBase64("Zh", Base64Alphabet::kStandard, &out));
    CHECK(!oi::station::decodeBase64("Zm9", Base64Alphabet::kStandard, &out));
    CHECK((out == std::vector<std::uint8_t>{1, 2, 3}));  // 失败时不改
}

void testSecureRandom() {
    std::uint8_t a[32] = {};
    std::uint8_t b[32] = {};
    CHECK(oi::station::secureRandomBytes(a, sizeof(a)).ok());
    CHECK(oi::station::secureRandomBytes(b, sizeof(b)).ok());
    CHECK(hex(a, sizeof(a)) != hex(b, sizeof(b)));
    CHECK(hex(a, sizeof(a)) != std::string(64, '0'));
    CHECK(oi::station::secureRandomBytes(nullptr, 0).ok());
}

// ---------------------------------------------------------------------------
// Argon2id
// ---------------------------------------------------------------------------

// RFC 9106 第 5.3 节：m=32 KiB、t=3、p=4，带密钥和附加数据。直接调 Monocypher，确认它按 C++
// 编译以后（三个平台、各个编译器）算得对。
void testArgon2idRfc9106() {
    namespace mc = ::oi_monocypher;
    std::vector<std::uint8_t> password(32, 0x01);
    std::vector<std::uint8_t> salt(16, 0x02);
    std::vector<std::uint8_t> secret(8, 0x03);
    std::vector<std::uint8_t> ad(12, 0x04);
    std::vector<std::uint64_t> work(32 * 128);
    mc::crypto_argon2_config config{};
    config.algorithm = CRYPTO_ARGON2_ID;
    config.nb_blocks = 32;
    config.nb_passes = 3;
    config.nb_lanes = 4;
    mc::crypto_argon2_inputs inputs{};
    inputs.pass = password.data();
    inputs.pass_size = static_cast<std::uint32_t>(password.size());
    inputs.salt = salt.data();
    inputs.salt_size = static_cast<std::uint32_t>(salt.size());
    mc::crypto_argon2_extras extras{};
    extras.key = secret.data();
    extras.key_size = static_cast<std::uint32_t>(secret.size());
    extras.ad = ad.data();
    extras.ad_size = static_cast<std::uint32_t>(ad.size());
    std::uint8_t tag[32] = {};
    mc::crypto_argon2(tag, sizeof(tag), work.data(), config, inputs, extras);
    CHECK(hex(tag, sizeof(tag)) ==
          "0d640df58d78766c08c037a34a8b53c9d01ef0452d75b65eb52520e96b01e659");
}

void testPasswordHashKnownAnswers() {
    // 参考实现的测试向量：密码 "password"，盐 "somesalt"，m=256 KiB、t=2，p=1 和 p=2。
    Argon2Params p1;
    p1.memory_kib = 256;
    p1.passes = 2;
    p1.lanes = 1;
    std::string phc;
    CHECK(oi::station::hashPasswordWithSalt("password", p1, bytesOf("somesalt"), &phc).ok());
    CHECK(phc ==
          "$argon2id$v=19$m=256,t=2,p=1$c29tZXNhbHQ$nf65EOgLrQMR/uIPnA4rEsF5h7TKyQwu9U1bMCHGi/4");
    CHECK(oi::station::verifyPassword("password", phc));
    CHECK(!oi::station::verifyPassword("Password", phc));
    CHECK(!oi::station::verifyPassword("password ", phc));
    CHECK(!oi::station::verifyPassword("", phc));

    Argon2Params p2 = p1;
    p2.lanes = 2;
    CHECK(oi::station::hashPasswordWithSalt("password", p2, bytesOf("somesalt"), &phc).ok());
    CHECK(phc ==
          "$argon2id$v=19$m=256,t=2,p=2$c29tZXNhbHQ$bQk8UB/VmZZF4Oo79iDXuL5/0ttZwg2f/5U52iv1cDc");

    // 中文密码按 UTF-8 字节算；4 个通道。
    Argon2Params p4;
    p4.memory_kib = 64;
    p4.passes = 1;
    p4.lanes = 4;
    std::vector<std::uint8_t> salt16(16);
    for (std::size_t i = 0; i < salt16.size(); ++i) salt16[i] = static_cast<std::uint8_t>(i);
    CHECK(oi::station::hashPasswordWithSalt(u8"密码 Pass-12345", p4, salt16, &phc).ok());
    CHECK(phc ==
          "$argon2id$v=19$m=64,t=1,p=4$AAECAwQFBgcICQoLDA0ODw$5pg7GC66gBP/"
          "WBwcoaY2GmVRiUJwbSX8EWMZAVtqkMU");

    // 参考实现写的 64 字节盐、64 字节哈希也认（以后调参数不影响已有账号）。
    const std::string long_phc =
        "$argon2id$v=19$m=8,t=1,p=1$"
        "paWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpaWlpQ$"
        "o+FWve0sObfttYOfBN2VCo0PZSKA/pVOA3w434gCiq+UyYRk/rm/gi6DxmSuAOA5sH5/6mwJ1HmqCRZC6hXLig";
    CHECK(oi::station::isValidPasswordHash(long_phc));
    CHECK(oi::station::verifyPassword("edge-case-pw", long_phc));
    CHECK(!oi::station::verifyPassword("edge-case-pW", long_phc));
}

void testPasswordHashRoundtrip() {
    std::string a;
    std::string b;
    CHECK(oi::station::hashPassword("correct horse", cheapParams(), &a).ok());
    CHECK(oi::station::hashPassword("correct horse", cheapParams(), &b).ok());
    CHECK(a != b);  // 每次的盐不一样
    CHECK(a.rfind("$argon2id$v=19$m=64,t=1,p=1$", 0) == 0);
    // 16 字节的盐写成 22 个字符，32 字节的哈希写成 43 个字符。
    CHECK(a.size() == std::string("$argon2id$v=19$m=64,t=1,p=1$").size() + 22 + 1 + 43);
    CHECK(oi::station::isValidPasswordHash(a));
    CHECK(oi::station::verifyPassword("correct horse", a));
    CHECK(oi::station::verifyPassword("correct horse", b));
    CHECK(!oi::station::verifyPassword("correct horse!", a));

    // 默认参数是契约规定的 RFC 9106 第二推荐参数。
    std::string real;
    CHECK(oi::station::hashPassword(u8"产线-密码-01", Argon2Params{}, &real).ok());
    CHECK(real.rfind("$argon2id$v=19$m=65536,t=3,p=4$", 0) == 0);
    CHECK(oi::station::verifyPassword(u8"产线-密码-01", real));

    std::string s = "secret-password";
    oi::station::wipeString(&s);
    CHECK(s.empty());
}

void testPasswordHashRejects() {
    const std::string good =
        "$argon2id$v=19$m=256,t=2,p=1$c29tZXNhbHQ$nf65EOgLrQMR/uIPnA4rEsF5h7TKyQwu9U1bMCHGi/4";
    const std::string hash_part = "$nf65EOgLrQMR/uIPnA4rEsF5h7TKyQwu9U1bMCHGi/4";
    const std::vector<std::string> bad = {
        "",
        "password",  // 明文
        "$argon2i$v=19$m=256,t=2,p=1$c29tZXNhbHQ" + hash_part,
        "$argon2d$v=19$m=256,t=2,p=1$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=16$m=256,t=2,p=1$c29tZXNhbHQ" + hash_part,
        "$argon2id$m=256,t=2,p=1$c29tZXNhbHQ" + hash_part,  // 没写版本
        "$argon2id$v=19$m=0,t=2,p=1$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$m=7,t=2,p=1$c29tZXNhbHQ" + hash_part,        // m < 8p
        "$argon2id$v=19$m=31,t=2,p=4$c29tZXNhbHQ" + hash_part,       // m < 8p
        "$argon2id$v=19$m=1048577,t=2,p=1$c29tZXNhbHQ" + hash_part,  // 超过 1 GiB
        "$argon2id$v=19$m=99999999999,t=2,p=1$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$m=256,t=0,p=1$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$m=256,t=65,p=1$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$m=256,t=2,p=0$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$m=4096,t=2,p=65$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$m=0256,t=2,p=1$c29tZXNhbHQ" + hash_part,  // 前导 0
        "$argon2id$v=19$m=+256,t=2,p=1$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$t=2,m=256,p=1$c29tZXNhbHQ" + hash_part,  // 顺序不对
        "$argon2id$v=19$m=256,t=2,p=1,data=AA$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$m=256,t=2$c29tZXNhbHQ" + hash_part,
        "$argon2id$v=19$m=256,t=2,p=1$c29tZXNhbA" + hash_part,            // 盐 7 字节
        "$argon2id$v=19$m=256,t=2,p=1$c29tZXNhbHQ=" + hash_part,          // 补了 '='
        "$argon2id$v=19$m=256,t=2,p=1$c29tZXNhbHQ$nf65EOgLrQMR/uIPnA4r",  // 哈希 15 字节
        "$argon2id$v=19$m=256,t=2,p=1$c29tZXNhbHQ$nf65EOgLrQMR_uIPnA4rEsF5h7TKyQwu9U1bMCHGi_4",
        "$argon2id$v=19$m=256,t=2,p=1$c29tZXNhbHQ" + hash_part + "$",
        "$argon2id$v=19$m=256,t=2,p=1$c29tZXNhbHQ$",
        " " + good,
        good + "\n",
    };
    for (const auto& phc : bad) {
        if (oi::station::isValidPasswordHash(phc)) {
            ++g_failures;
            std::cerr << "accepted a bad hash: " << phc << "\n";
        }
        CHECK(!oi::station::verifyPassword("password", phc));
    }

    // 格式对、哈希改了一个字符：格式照样认，密码对不上。
    std::string tampered = good;
    tampered[tampered.size() - 43] = 'm';
    CHECK(oi::station::isValidPasswordHash(tampered));
    CHECK(!oi::station::verifyPassword("password", tampered));

    // 参数、盐超出范围时不算。
    std::string phc = "unchanged";
    Argon2Params p = cheapParams();
    p.memory_kib = 7;
    CHECK(oi::station::hashPasswordWithSalt("password", p, bytesOf("somesalt"), &phc).code() ==
          StatusCode::kInvalidArgument);
    p = cheapParams();
    p.lanes = 0;
    CHECK(oi::station::hashPasswordWithSalt("password", p, bytesOf("somesalt"), &phc).code() ==
          StatusCode::kInvalidArgument);
    CHECK(oi::station::hashPasswordWithSalt("password", cheapParams(), bytesOf("short"), &phc)
              .code() == StatusCode::kInvalidArgument);
    CHECK(phc == "unchanged");

    // 太长的密码不去算。
    CHECK(!oi::station::verifyPassword(std::string(5000, 'a'), good));
}

// ---------------------------------------------------------------------------
// 名字、密码、账号文件
// ---------------------------------------------------------------------------

void testNamesAndPasswords() {
    using oi::station::validateNewPassword;
    using oi::station::validateUserName;
    CHECK(validateUserName("zhang").ok());
    CHECK(validateUserName(u8"张三").ok());
    CHECK(validateUserName("engineer_01.line-2@plant").ok());
    CHECK(validateUserName(std::string(32, 'a')).ok());
    std::string chinese32;
    for (int i = 0; i < 32; ++i) chinese32 += u8"工";
    CHECK(validateUserName(chinese32).ok());  // 按字符数算，不按字节
    CHECK(validateUserName(u8"\U0001F600").ok());
    CHECK(!validateUserName(std::string(33, 'a')).ok());
    CHECK(!validateUserName(chinese32 + u8"工").ok());
    CHECK(!validateUserName("").ok());
    CHECK(!validateUserName("a b").ok());
    CHECK(!validateUserName("a\tb").ok());
    CHECK(!validateUserName(u8"张　三").ok());  // 全角空格
    CHECK(!validateUserName(u8"a b").ok());
    CHECK(!validateUserName("a\x7F").ok());
    CHECK(!validateUserName("a\xC2\x85").ok());  // U+0085
    CHECK(!validateUserName("a\nb").ok());
    CHECK(!validateUserName("\xFF").ok());
    CHECK(!validateUserName("\xC0\xAF").ok());      // 过长的编码
    CHECK(!validateUserName("\xED\xA0\x80").ok());  // 代理区
    CHECK(!validateUserName("\xE5\xBC").ok());      // 截断

    CHECK(validateNewPassword("12345678").ok());
    CHECK(!validateNewPassword("1234567").ok());
    CHECK(validateNewPassword(u8"密码密码密码密码").ok());  // 8 个字符
    CHECK(!validateNewPassword(u8"密码密码密码密").ok());   // 7 个字符
    CHECK(validateNewPassword(std::string(128, 'x')).ok());
    CHECK(!validateNewPassword(std::string(129, 'x')).ok());
    CHECK(!validateNewPassword("12345678\xFF").ok());

    Role role = Role::kViewer;
    CHECK(oi::station::parseRole("admin", &role) && role == Role::kAdmin);
    CHECK(oi::station::parseRole("engineer", &role) && role == Role::kEngineer);
    CHECK(!oi::station::parseRole("Admin", &role) && role == Role::kEngineer);
    CHECK(std::string(oi::station::roleName(Role::kViewer)) == "viewer");
}

std::string usersJson(const std::string& users) {
    return R"({"format": "openinspect.users", "version": 1, "users": [)" + users + "]}";
}

std::string userJson(const std::string& name, const std::string& role, const std::string& phc) {
    return R"({"name": ")" + name + R"(", "role": ")" + role + R"(", "password": ")" + phc +
           R"("})";
}

void testUsersFileParse() {
    std::string h1;
    std::string h2;
    CHECK(oi::station::hashPassword("password-1", cheapParams(), &h1).ok());
    CHECK(oi::station::hashPassword("password-2", cheapParams(), &h2).ok());

    oi::station::UsersFile file;
    CHECK(oi::station::parseUsersFile(
              usersJson(userJson("zhang", "engineer", h1) + "," + userJson(u8"李四", "admin", h2)),
              &file)
              .ok());
    CHECK(file.users.size() == 2);
    const oi::station::UserAccount* li = file.find(u8"李四");
    CHECK(li != nullptr && li->role == Role::kAdmin && li->password_hash == h2);
    CHECK(file.find("Zhang") == nullptr);  // 区分大小写
    CHECK(oi::station::parseUsersFile(usersJson(""), &file).ok() && file.users.empty());

    // 写出来再读回来一样。
    oi::station::UsersFile two;
    two.users.push_back({"zhang", Role::kEngineer, h1});
    two.users.push_back({u8"李四", Role::kViewer, h2});
    const std::string text = oi::station::serializeUsersFile(two);
    CHECK(!text.empty() && text.back() == '\n');
    CHECK(text.find(u8"李四") != std::string::npos);  // 中文不转义
    oi::station::UsersFile back;
    CHECK(oi::station::parseUsersFile(text, &back).ok());
    CHECK(back.users.size() == 2 && back.users[1].name == u8"李四" &&
          back.users[1].role == Role::kViewer && back.users[0].password_hash == h1);

    const std::string ok_user = userJson("zhang", "engineer", h1);
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"{", "not valid JSON"},
        {"[]", "top level"},
        {R"({"format": "openinspect.users", "version": 1, "users": [], "extra": 1})",
         "unknown key"},
        {R"({"format": "openinspect.station", "version": 1, "users": []})", "format"},
        {R"({"version": 1, "users": []})", "format"},
        {R"({"format": "openinspect.users", "version": 2, "users": []})", "version"},
        {R"({"format": "openinspect.users", "version": "1", "users": []})", "version"},
        {R"({"format": "openinspect.users", "version": 1, "users": {}})", "users"},
        {usersJson("1"), "users[0]: must be an object"},
        {usersJson(R"({"name": "zhang", "role": "engineer", "password": ")" + h1 +
                   R"(", "email": "z@example.com"})"),
         "unknown key 'email'"},
        {usersJson(R"({"role": "engineer", "password": ")" + h1 + R"("})"), "missing 'name'"},
        {usersJson(R"({"name": 7, "role": "engineer", "password": ")" + h1 + R"("})"),
         "'name' must be a string"},
        {usersJson(userJson("zhang san", "engineer", h1)), "spaces"},
        {usersJson(userJson("zhang", "root", h1)), "'role'"},
        {usersJson(userJson("zhang", "engineer", "secret-password")), "never the password"},
        {usersJson(ok_user + "," + userJson("li", "viewer", h2) + "," + ok_user),
         "users[2]: duplicate user name 'zhang'"},
    };
    for (const auto& [json, expect] : bad) {
        oi::station::UsersFile out;
        out.users.push_back({"keep", Role::kViewer, h1});
        const oi::Status st = oi::station::parseUsersFile(json, &out);
        CHECK(st.code() == StatusCode::kInvalidArgument);
        if (st.message().find(expect) == std::string::npos) {
            ++g_failures;
            std::cerr << "expected '" << expect << "' in: " << st.message() << "\n";
        }
        CHECK(out.users.size() == 1 && out.users[0].name == "keep");  // 失败时不改
    }
}

void testUsersFileSaveLoad() {
    TempDir dir;
    const fs::path path = dir.path / fs::u8path(u8"子目录/账号.json");
    oi::station::UsersFile file;
    CHECK(oi::station::loadUsersFile(path.u8string(), &file).code() == StatusCode::kNotFound);

    std::string h1;
    CHECK(oi::station::hashPassword("password-1", cheapParams(), &h1).ok());
    file.users.push_back({u8"王五", Role::kAdmin, h1});
    CHECK(oi::station::saveUsersFile(path.u8string(), file).ok());  // 顺便建好子目录
    oi::station::UsersFile back;
    CHECK(oi::station::loadUsersFile(path.u8string(), &back).ok());
    CHECK(back.users.size() == 1 && back.users[0].name == u8"王五");

    // 覆盖已有的文件（Windows 上改名替换要求目标可以被替换）。
    file.users.push_back({"zhao", Role::kViewer, h1});
    CHECK(oi::station::saveUsersFile(path.u8string(), file).ok());
    CHECK(oi::station::loadUsersFile(path.u8string(), &back).ok() && back.users.size() == 2);
    std::size_t entries = 0;
    for (const auto& entry : fs::directory_iterator(path.parent_path())) {
        (void)entry;
        ++entries;
    }
    CHECK(entries == 1);  // 没留下临时文件
#if !defined(_WIN32)
    const fs::perms perms = fs::status(path).permissions();
    CHECK((perms & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    CHECK((perms & fs::perms::owner_read) != fs::perms::none);
#endif

    // 在但是读不了（这里拿目录代替没有权限）：不能当成没有，否则加账号会把它盖掉。
    CHECK(oi::station::loadUsersFile(path.parent_path().u8string(), &back).code() ==
          StatusCode::kInternal);

    // 太大的不存：存了以后就读不了，谁也登录不了。
    oi::station::UsersFile many = file;
    while (many.users.size() < 10000) many.users.push_back({"zhao", Role::kViewer, h1});
    CHECK(oi::station::saveUsersFile(path.u8string(), many).code() ==
          StatusCode::kFailedPrecondition);
    CHECK(oi::station::loadUsersFile(path.u8string(), &back).ok() && back.users.size() == 2);

    // 坏文件：报文件名和原因。
    const fs::path broken = dir.path / "broken.json";
    writeFile(broken, usersJson(userJson("zhang", "engineer", "plain-text-password")));
    const oi::Status st = oi::station::loadUsersFile(broken.u8string(), &back);
    CHECK(st.code() == StatusCode::kInvalidArgument);
    CHECK(st.message().find("broken.json") != std::string::npos);
    CHECK(back.users.size() == 2);

    // 超过 1 MiB 的不读。
    const fs::path huge = dir.path / "huge.json";
    writeFile(huge, usersJson("") + std::string(1024 * 1024, ' '));
    CHECK(oi::station::loadUsersFile(huge.u8string(), &back).code() ==
          StatusCode::kInvalidArgument);
}

// ---------------------------------------------------------------------------
// 管账号的命令
// ---------------------------------------------------------------------------

// 按顺序给出准备好的密码，记下提示。
struct ScriptedInput {
    std::deque<std::string> answers;
    std::vector<std::string> prompts;
    bool fail = false;

    oi::station::AccountCommandOptions options(bool confirm) {
        oi::station::AccountCommandOptions o;
        o.confirm_password = confirm;
        o.hash_params = cheapParams();
        o.read_password = [this](const std::string& prompt, std::string* out) {
            prompts.push_back(prompt);
            if (fail || answers.empty()) {
                return oi::Status(StatusCode::kInvalidArgument, "no password on standard input");
            }
            *out = answers.front();
            answers.pop_front();
            return oi::Status::Ok();
        };
        return o;
    }
};

oi::station::AccountCommand command(oi::station::AccountAction action, const fs::path& users,
                                    const std::string& name = "", Role role = Role::kViewer) {
    oi::station::AccountCommand c;
    c.action = action;
    c.users_file = users.u8string();
    c.name = name;
    c.role = role;
    return c;
}

const oi::station::UserAccount* findUser(const fs::path& users, const std::string& name,
                                         oi::station::UsersFile* storage) {
    if (!oi::station::loadUsersFile(users.u8string(), storage).ok()) return nullptr;
    return storage->find(name);
}

void testAccountCommands() {
    using oi::station::AccountAction;
    TempDir dir;
    const fs::path users = dir.path / fs::u8path(u8"一号线/账号.json");

    // 账号文件还不存在时只有加账号能用。
    for (AccountAction action :
         {AccountAction::kList, AccountAction::kRemove, AccountAction::kSetPassword}) {
        ScriptedInput in;
        std::ostringstream out;
        CHECK(
            oi::station::runAccountCommand(command(action, users, "zhang"), in.options(false), out)
                .code() == StatusCode::kNotFound);
        CHECK(in.prompts.empty());
    }
    CHECK(!fs::exists(users));

    // 加：终端上输两遍。
    {
        ScriptedInput in;
        in.answers = {"pass-word-1", "pass-word-1"};
        std::ostringstream out;
        CHECK(oi::station::runAccountCommand(
                  command(AccountAction::kAdd, users, "zhang", Role::kEngineer), in.options(true),
                  out)
                  .ok());
        CHECK(in.prompts.size() == 2 && in.prompts[0] == "New password for 'zhang': ");
        CHECK(out.str().find("added user 'zhang' (engineer)") != std::string::npos);
    }
    oi::station::UsersFile storage;
    const oi::station::UserAccount* zhang = findUser(users, "zhang", &storage);
    CHECK(zhang != nullptr && zhang->role == Role::kEngineer &&
          oi::station::verifyPassword("pass-word-1", zhang->password_hash));
    CHECK(readFile(users).find("pass-word-1") == std::string::npos);  // 文件里没有明文

    // 出错时账号文件不变。
    const std::string before = readFile(users);
    struct Failing {
        oi::station::AccountCommand cmd;
        std::deque<std::string> answers;
        bool confirm;
        StatusCode code;
        std::size_t prompts;
    };
    const std::vector<Failing> failing = {
        // 名字已经有了：不读密码
        {command(AccountAction::kAdd, users, "zhang", Role::kAdmin),
         {},
         true,
         StatusCode::kAlreadyExists,
         0},
        // 名字不合规定：不读密码
        {command(AccountAction::kAdd, users, "li si", Role::kViewer),
         {},
         true,
         StatusCode::kInvalidArgument,
         0},
        // 两遍不一样
        {command(AccountAction::kAdd, users, "lisi", Role::kViewer),
         {"pass-word-2", "pass-word-3"},
         true,
         StatusCode::kInvalidArgument,
         2},
        // 太短：第一遍就不往下问
        {command(AccountAction::kAdd, users, "lisi", Role::kViewer),
         {"short", "short"},
         true,
         StatusCode::kInvalidArgument,
         1},
        // 读不到密码（标准输入已经结束）
        {command(AccountAction::kAdd, users, "lisi", Role::kViewer),
         {},
         false,
         StatusCode::kInvalidArgument,
         1},
        // 要改的人没有
        {command(AccountAction::kSetPassword, users, "nobody"),
         {"pass-word-9"},
         false,
         StatusCode::kNotFound,
         0},
        {command(AccountAction::kSetRole, users, "nobody", Role::kAdmin),
         {},
         false,
         StatusCode::kNotFound,
         0},
        {command(AccountAction::kRemove, users, "nobody"), {}, false, StatusCode::kNotFound, 0},
    };
    for (const auto& f : failing) {
        ScriptedInput in;
        in.answers = f.answers;
        std::ostringstream out;
        const oi::Status st = oi::station::runAccountCommand(f.cmd, in.options(f.confirm), out);
        CHECK(st.code() == f.code);
        CHECK(in.prompts.size() == f.prompts);
        CHECK(readFile(users) == before);
    }

    // 从管道读：只读一遍。再加一个中文名字。
    {
        ScriptedInput in;
        in.answers = {u8"李四的密码-1234"};
        std::ostringstream out;
        CHECK(oi::station::runAccountCommand(
                  command(AccountAction::kAdd, users, u8"李四", Role::kViewer), in.options(false),
                  out)
                  .ok());
        CHECK(in.prompts.size() == 1);
    }

    // 列出来：按加的顺序，名字和角色。
    {
        ScriptedInput in;
        std::ostringstream out;
        CHECK(oi::station::runAccountCommand(command(AccountAction::kList, users),
                                             in.options(false), out)
                  .ok());
        CHECK(out.str() == std::string("zhang  engineer\n") + u8"李四  viewer\n");
    }

    // 改密码：旧密码不能用了。
    {
        ScriptedInput in;
        in.answers = {"new-pass-word", "new-pass-word"};
        std::ostringstream out;
        CHECK(oi::station::runAccountCommand(command(AccountAction::kSetPassword, users, "zhang"),
                                             in.options(true), out)
                  .ok());
        zhang = findUser(users, "zhang", &storage);
        CHECK(zhang != nullptr &&
              oi::station::verifyPassword("new-pass-word", zhang->password_hash));
        CHECK(zhang != nullptr &&
              !oi::station::verifyPassword("pass-word-1", zhang->password_hash));
        CHECK(zhang != nullptr && zhang->role == Role::kEngineer);
    }

    // 改角色；角色一样时不动文件。
    {
        ScriptedInput in;
        std::ostringstream out;
        CHECK(oi::station::runAccountCommand(
                  command(AccountAction::kSetRole, users, u8"李四", Role::kAdmin),
                  in.options(false), out)
                  .ok());
        CHECK(out.str().find("from viewer to admin") != std::string::npos);
        const oi::station::UserAccount* li = findUser(users, u8"李四", &storage);
        CHECK(li != nullptr && li->role == Role::kAdmin &&
              oi::station::verifyPassword(u8"李四的密码-1234", li->password_hash));
        const std::string same_before = readFile(users);
        std::ostringstream again;
        CHECK(oi::station::runAccountCommand(
                  command(AccountAction::kSetRole, users, u8"李四", Role::kAdmin),
                  in.options(false), again)
                  .ok());
        CHECK(again.str().find("already admin") != std::string::npos);
        CHECK(readFile(users) == same_before);
        CHECK(in.prompts.empty());
    }

    // 删。
    {
        ScriptedInput in;
        std::ostringstream out;
        CHECK(oi::station::runAccountCommand(command(AccountAction::kRemove, users, "zhang"),
                                             in.options(false), out)
                  .ok());
        CHECK(findUser(users, "zhang", &storage) == nullptr);
        CHECK(storage.users.size() == 1 && storage.users[0].name == u8"李四");
    }

    // 账号文件坏了：什么命令都不改它（不会用空列表覆盖）。
    const fs::path broken = dir.path / "broken.json";
    const std::string broken_text = usersJson(userJson("zhang", "engineer", "plain-password"));
    writeFile(broken, broken_text);
    {
        ScriptedInput in;
        in.answers = {"pass-word-1"};
        std::ostringstream out;
        CHECK(
            oi::station::runAccountCommand(
                command(AccountAction::kAdd, broken, "wang", Role::kViewer), in.options(false), out)
                .code() == StatusCode::kInvalidArgument);
        CHECK(in.prompts.empty());
        CHECK(readFile(broken) == broken_text);
    }
}

// 改了账号文件的命令给出审计日志的一条，没改的不给。
// 等人输密码的时候，服务也改了账号文件（在界面上管账号）：两边的都在。
void testChangedWhileTyping() {
    using oi::station::AccountAction;
    TempDir dir;
    const fs::path users = dir.path / "users.json";
    const auto run = [&](AccountAction action, const std::string& name, const char* password,
                         const std::function<void()>& meanwhile) {
        oi::station::AccountCommandOptions options;
        options.hash_params = cheapParams();
        options.read_password = [&](const std::string&, std::string* out) {
            meanwhile();
            *out = password;
            return oi::Status::Ok();
        };
        std::ostringstream out;
        return oi::station::runAccountCommand(command(action, users, name, Role::kEngineer),
                                              options, out);
    };
    const auto add = [&](const std::string& name) {
        CHECK(run(AccountAction::kAdd, name, "pass-word-1", [] {}).ok());
    };
    CHECK(run(AccountAction::kAdd, "zhang", "pass-word-1", [&] { add("li"); }).ok());
    CHECK(run(AccountAction::kSetPassword, "zhang", "pass-word-2", [&] { add("wang"); }).ok());
    oi::station::UsersFile file;
    CHECK(oi::station::loadUsersFile(users.u8string(), &file).ok());
    CHECK(file.users.size() == 3 && file.find("li") != nullptr && file.find("wang") != nullptr);
    CHECK(file.find("zhang") != nullptr &&
          oi::station::verifyPassword("pass-word-2", file.find("zhang")->password_hash));
    // 这时候别人已经加了同名的，或者删掉了要改的。
    CHECK(run(AccountAction::kAdd, "zhao", "pass-word-1", [&] { add("zhao"); }).code() ==
          StatusCode::kAlreadyExists);
    CHECK(run(AccountAction::kSetPassword, "zhao", "pass-word-2", [&] {
              CHECK(run(AccountAction::kRemove, "zhao", "", [] {}).ok());
          }).code() == StatusCode::kNotFound);
    CHECK(findUser(users, "zhao", &file) == nullptr && file.users.size() == 3);
}

void testAccountChangeRecords() {
    using oi::station::AccountAction;
    TempDir dir;
    const fs::path users = dir.path / "users.json";
    const std::string path = users.u8string();
    const auto run = [&](const oi::station::AccountCommand& cmd, std::deque<std::string> answers,
                         oi::station::AuditRecord* change) {
        ScriptedInput in;
        in.answers = std::move(answers);
        std::ostringstream out;
        change->action = "stale";  // 每次都要重新填
        return oi::station::runAccountCommand(cmd, in.options(false), out, change);
    };
    oi::station::AuditRecord change;

    CHECK(
        run(command(AccountAction::kAdd, users, "zhang", Role::kEngineer), {"pass-word-1"}, &change)
            .ok());
    CHECK(change.action == "user.add" && change.target == "zhang" && change.result == "ok" &&
          !change.user && !change.role && !change.client);
    CHECK((change.detail.dump() ==
           oi::station::Json{{"role", "engineer"}, {"users_file", path}}.dump()));

    CHECK(run(command(AccountAction::kSetPassword, users, "zhang"), {"pass-word-2"}, &change).ok());
    CHECK(change.action == "user.set_password" && change.target == "zhang");
    CHECK((change.detail.dump() == oi::station::Json{{"users_file", path}}.dump()));

    CHECK(run(command(AccountAction::kSetRole, users, "zhang", Role::kAdmin), {}, &change).ok());
    CHECK(change.action == "user.set_role" && change.target == "zhang");
    CHECK((change.detail.dump() ==
           oi::station::Json{{"old_role", "engineer"}, {"new_role", "admin"}, {"users_file", path}}
               .dump()));

    // 角色本来就是这个、列账号、出错：没改文件，action 为空。
    CHECK(run(command(AccountAction::kSetRole, users, "zhang", Role::kAdmin), {}, &change).ok());
    CHECK(change.action.empty());
    CHECK(run(command(AccountAction::kList, users), {}, &change).ok());
    CHECK(change.action.empty());
    CHECK(run(command(AccountAction::kRemove, users, "nobody"), {}, &change).code() ==
          StatusCode::kNotFound);
    CHECK(change.action.empty());
    CHECK(
        run(command(AccountAction::kAdd, users, "li", Role::kViewer), {"short"}, &change).code() ==
        StatusCode::kInvalidArgument);
    CHECK(change.action.empty());

    CHECK(run(command(AccountAction::kRemove, users, "zhang"), {}, &change).ok());
    CHECK(change.action == "user.remove" && change.target == "zhang");
    CHECK((change.detail.dump() ==
           oi::station::Json{{"role", "admin"}, {"users_file", path}}.dump()));

    // 不要审计记录时可以不给。
    ScriptedInput in;
    in.answers = {"pass-word-3"};
    std::ostringstream out;
    CHECK(oi::station::runAccountCommand(command(AccountAction::kAdd, users, "wang", Role::kViewer),
                                         in.options(false), out)
              .ok());
}

// 要替换的文件正好有人在读（别的请求、杀毒软件）：Windows 上这时换不掉，要等它读完。
void testReplaceWhileOpen() {
    TempDir dir;
    const auto replaceWhileOpen = [](const fs::path& path, const auto& replace) {
        std::ofstream(path) << "old";
        std::ifstream reader(path);
        CHECK(reader.is_open());
        std::thread closer([&reader] {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            reader.close();
        });
        const oi::Status st = replace(path.u8string());
        CHECK(st.ok());
        if (!st.ok()) std::cerr << st.message() << "\n";
        closer.join();
    };
    const fs::path text = dir.path / "text.json";
    replaceWhileOpen(
        text, [](const std::string& path) { return oi::station::replaceFileDurably(path, "new"); });
    std::string back;
    std::ifstream(text) >> back;
    CHECK(back == "new");
    const fs::path users = dir.path / "users.json";
    replaceWhileOpen(users, [](const std::string& path) {
        return oi::station::saveUsersFile(path, oi::station::UsersFile());
    });
    oi::station::UsersFile file;
    CHECK(oi::station::loadUsersFile(users.u8string(), &file).ok());
}

}  // namespace

int main() {
    testBase64();
    testSecureRandom();
    testArgon2idRfc9106();
    testPasswordHashKnownAnswers();
    testPasswordHashRoundtrip();
    testPasswordHashRejects();
    testNamesAndPasswords();
    testUsersFileParse();
    testUsersFileSaveLoad();
    testReplaceWhileOpen();
    testAccountCommands();
    testChangedWhileTyping();
    testAccountChangeRecords();
    if (g_failures == 0) std::cout << "all tests passed (0 failures)\n";
    return g_failures;
}
