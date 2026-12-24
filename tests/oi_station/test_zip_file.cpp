// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 从 ZIP 文件里取文件（zip_file.h）和 SHA-256（sha256.h）的测试。退出码 = 失败的检查数。
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "base64.h"
#include "sha256.h"
#include "zip_file.h"

namespace {

namespace fs = std::filesystem;
using oi::Status;
using oi::StatusCode;
using oi::station::ZipEntry;

int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// Python 的 zipfile 写的：一个目录；lib/repeat.txt 是 deflate 的动态编码，内容比 32 KB 的窗口长；
// lib/short.txt 是固定编码；stored.bin 没压缩；empty 是空文件；最后带一段注释。
const std::string kZip =
    "UEsDBBQAAAAAAAAAIQAAAAAAAAAAAAAAAAAEAAAAbGliL1BLAwQUAAAACAAAQJhdeUZybGUAAACDOAEADgAAAGxpYi9y"
    "ZXBlYXQudHh07cIxDQAACAMwrSPw4v9EABaaNhUAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAHhm+wBQSwMEFAAAAAgAAECYXUCmLQEKAAAACwAAAA0A"
    "AABsaWIvc2hvcnQudHh0y0jNyclXyACRAFBLAwQUAAAAAAAAQJhdin4mkSAAAAAgAAAACgAAAHN0b3JlZC5iaW4AAQID"
    "BAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eH1BLAwQUAAAACAAAQJhdAAAAAAIAAAAAAAAABQAAAGVtcHR5AwBQSwEC"
    "FAMUAAAAAAAAACEAAAAAAAAAAAAAAAAABAAAAAAAAAAAABAA/0EAAAAAbGliL1BLAQIUAxQAAAAIAABAmF15RnJsZQAA"
    "AIM4AQAOAAAAAAAAAAAAAACAASIAAABsaWIvcmVwZWF0LnR4dFBLAQIUAxQAAAAIAABAmF1Api0BCgAAAAsAAAANAAAA"
    "AAAAAAAAAACAAbMAAABsaWIvc2hvcnQudHh0UEsBAhQDFAAAAAAAAECYXYp+JpEgAAAAIAAAAAoAAAAAAAAAAAAAAIAB"
    "6AAAAHN0b3JlZC5iaW5QSwECFAMUAAAACAAAQJhdAAAAAAIAAAAAAAAABQAAAAAAAAAAAAAAgAEwAQAAZW1wdHlQSwUG"
    "AAAAAAUABQAUAQAAVQEAAAcAY29tbWVudA";

struct Fixture {
    fs::path dir = fs::temp_directory_path() / fs::u8path("oi_解压测试");
    std::string path = (dir / "a.zip").u8string();
    std::string bytes;

    Fixture() {
        fs::remove_all(dir);
        fs::create_directories(dir);
        std::vector<std::uint8_t> decoded;
        CHECK(oi::station::decodeBase64(kZip, oi::station::Base64Alphabet::kStandard, &decoded));
        bytes.assign(decoded.begin(), decoded.end());
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    void write(const std::string& content) const {
        std::ofstream(fs::u8path(path), std::ios::binary | std::ios::trunc)
            .write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    // 全部解出来；出错的不放进去。
    std::map<std::string, std::string> extractAll() const {
        std::vector<ZipEntry> entries;
        std::map<std::string, std::string> files;
        if (!oi::station::listZip(path, &entries).ok()) return files;
        for (const ZipEntry& entry : entries) {
            std::string content;
            const Status st =
                oi::station::extractZipEntry(path, entry, [&](const char* data, std::size_t size) {
                    content.append(data, size);
                    return Status::Ok();
                });
            if (st.ok()) files[entry.name] = std::move(content);
        }
        return files;
    }
};

std::map<std::string, std::string> expected() {
    std::map<std::string, std::string> files;
    for (int i = 0; i < 40000; ++i) files["lib/repeat.txt"] += "ab";
    files["lib/repeat.txt"] += "end";
    files["lib/short.txt"] = "hello hello";
    for (char c = 0; c < 32; ++c) files["stored.bin"] += c;
    files["empty"];
    return files;
}

void testExtract() {
    Fixture f;
    f.write(f.bytes);
    CHECK(f.extractAll() == expected());

    // write 出错就停下，把错误带出来。
    std::vector<ZipEntry> entries;
    CHECK(oi::station::listZip(f.path, &entries).ok() && entries.size() == 4);
    int calls = 0;
    const Status st =
        oi::station::extractZipEntry(f.path, entries.at(0), [&](const char*, std::size_t) {
            ++calls;
            return Status(StatusCode::kInternal, "disk full");
        });
    CHECK(calls == 1 && st.code() == StatusCode::kInternal && st.message() == "disk full");
}

// 改坏任意一个字节、从任意地方截断，都不会崩；解得出来的内容一定和原来的一样。
void testDamaged() {
    Fixture f;
    const std::map<std::string, std::string> good = expected();
    std::vector<ZipEntry> entries;
    CHECK(oi::station::listZip(f.path, &entries).code() == StatusCode::kNotFound);
    const auto contentsOk = [&] {
        for (const auto& file : f.extractAll()) {
            const auto it = good.find(file.first);
            // 名字也可能被改坏；校验值一样，内容一定是四个里的一个。
            bool same = it != good.end() && it->second == file.second;
            for (const auto& g : good) same = same || g.second == file.second;
            if (!same) return false;
        }
        return true;
    };
    bool ok = true;
    for (std::size_t i = 0; i < f.bytes.size(); ++i) {
        std::string damaged = f.bytes;
        damaged[i] = static_cast<char>(damaged[i] ^ 0x15);
        f.write(damaged);
        ok = ok && contentsOk();
    }
    CHECK(ok);
    // 只少了最后的注释（7 个字节）不算坏。
    for (std::size_t size = 0; size < f.bytes.size() - 7; size += 7) {
        f.write(f.bytes.substr(0, size));
        CHECK(f.extractAll().empty());
    }
    f.write(std::string(100, 'x'));
    CHECK(oi::station::listZip(f.path, &entries).code() == StatusCode::kInvalidArgument);
}

std::string sha256(const std::string& text, std::size_t step) {
    oi::station::Sha256 hash;
    for (std::size_t i = 0; i < text.size(); i += step) {
        const std::string part = text.substr(i, step);
        hash.update(part.data(), part.size());
    }
    return hash.finish();
}

void testSha256() {
    // FIPS 180-4 附带的例子。
    CHECK(sha256("", 1) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(sha256("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 5) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    const std::string million(1000000, 'a');
    for (const std::size_t step : {std::size_t{1}, std::size_t{63}, std::size_t{1000}}) {
        CHECK(sha256(million, step) ==
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    }
    Fixture f;
    f.write("abc");
    std::string hash;
    CHECK(oi::station::fileSha256(f.path, &hash).ok() && hash == sha256("abc", 1));
    CHECK(oi::station::fileSha256(f.path + "x", &hash).code() == StatusCode::kNotFound);
}

}  // namespace

int main() {
    testExtract();
    testDamaged();
    testSha256();
    if (g_failures == 0) std::cout << "zip file tests passed\n";
    return g_failures;
}
