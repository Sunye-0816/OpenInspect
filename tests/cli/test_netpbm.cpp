// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli 读取 PGM/PPM 的代码（apps/oi_cli/netpbm.h）的测试：读文件、解码内存里的内容、只读头，
// 8 位和 16 位。退出码 = 失败的检查数。
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>

#include "netpbm.h"

namespace fs = std::filesystem;

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

// 测试文件放在临时目录下的中文目录里，顺便检查中文路径。
const fs::path& testDir() {
    static const fs::path dir = [] {
        std::random_device rd;
        const std::uint64_t nonce =
            (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        return fs::temp_directory_path() / fs::u8path("oi_cli_图片测试_" + std::to_string(nonce));
    }();
    return dir;
}

// 把 bytes 写成测试目录里的文件，返回它的 UTF-8 路径。
std::string writeFile(const std::string& name, const std::string& bytes) {
    fs::create_directories(testDir());
    const fs::path path = testDir() / fs::u8path(name);
    std::ofstream file(path, std::ios::binary);
    file << bytes;
    return path.u8string();
}

std::uint8_t at(const oi::Image& img, int x, int y, int c = 0) {
    const std::size_t offset =
        static_cast<std::size_t>(y) * img.stride +
        static_cast<std::size_t>(x) * static_cast<std::size_t>(img.channels) +
        static_cast<std::size_t>(c);
    return img.data.get()[offset];
}

std::uint16_t at16(const oi::Image& img, int x, int y, int c = 0) {
    const std::uint8_t* row = img.data.get() + static_cast<std::size_t>(y) * img.stride;
    return reinterpret_cast<const std::uint16_t*>(
        row)[static_cast<std::size_t>(x) * static_cast<std::size_t>(img.channels) +
             static_cast<std::size_t>(c)];
}

// 读取 bytes 应当失败，返回错误信息。
std::string readError(const std::string& name, const std::string& bytes) {
    oi::Image img;
    const oi::Status st = oi::cli::readNetpbm(writeFile(name, bytes), &img);
    CHECK(!st.ok());
    return st.message();
}

void testGray() {
    oi::Image img;
    // P2（文本），带注释。
    CHECK(oi::cli::readNetpbm(writeFile("灰度.pgm", "P2\n# 注释\n3 2\n255\n0 1 2\n3 4 255\n"), &img)
              .ok());
    CHECK(img.width == 3 && img.height == 2 && img.channels == 1);
    CHECK(img.depth == oi::PixelDepth::kU8);
    CHECK(at(img, 0, 0) == 0 && at(img, 2, 0) == 2 && at(img, 0, 1) == 3 && at(img, 2, 1) == 255);

    // P5（二进制）：头部最后一个数字后面恰好一个空白，之后的字节都是像素，包括 0x0A（换行）。
    CHECK(oi::cli::readNetpbm(
              writeFile("gray.pgm", std::string("P5 2 2 255\n\x0a\x7f\x80\xff", 15)), &img)
              .ok());
    CHECK(img.width == 2 && img.height == 2 && img.channels == 1);
    CHECK(at(img, 0, 0) == 0x0a && at(img, 1, 0) == 0x7f && at(img, 0, 1) == 0x80 &&
          at(img, 1, 1) == 0xff);

    // maxval 不是 255 时按比例换算到 0~255。
    CHECK(oi::cli::readNetpbm(writeFile("scaled.pgm", "P2 3 1 15\n0 7 15\n"), &img).ok());
    CHECK(at(img, 0, 0) == 0 && at(img, 1, 0) == 119 && at(img, 2, 0) == 255);
}

void testColor() {
    oi::Image img;
    // P3：文件里是 RGB，读出来是 BGR（与 OpenCV 相同）。
    CHECK(oi::cli::readNetpbm(writeFile("color.ppm", "P3 2 1 255\n255 0 0  1 2 3\n"), &img).ok());
    CHECK(img.width == 2 && img.height == 1 && img.channels == 3);
    CHECK(at(img, 0, 0, 0) == 0 && at(img, 0, 0, 1) == 0 && at(img, 0, 0, 2) == 255);
    CHECK(at(img, 1, 0, 0) == 3 && at(img, 1, 0, 1) == 2 && at(img, 1, 0, 2) == 1);

    // P6
    CHECK(oi::cli::readNetpbm(writeFile("彩色.ppm", "P6\n1 1\n255\n\x10\x20\x30"), &img).ok());
    CHECK(img.channels == 3 && at(img, 0, 0, 0) == 0x30 && at(img, 0, 0, 2) == 0x10);
}

void testErrors() {
    oi::Image img;
    const oi::Status missing =
        oi::cli::readNetpbm((testDir() / fs::u8path("不存在.pgm")).u8string(), &img);
    CHECK(missing.code() == oi::StatusCode::kNotFound);
    CHECK(contains(missing.message(), "cannot open image file"));

    CHECK(contains(readError("empty.pgm", ""), "not a PGM/PPM file"));
    CHECK(contains(readError("p7.pam", "P7\nWIDTH 1\n"), "not a PGM/PPM file"));
    CHECK(contains(readError("zero.pgm", "P2 0 1 255\n"), "bad PGM/PPM header"));
    CHECK(contains(readError("nomaxval.pgm", "P2 1 1\n"), "bad PGM/PPM header"));
    CHECK(contains(readError("eof.pgm", "P5 1 1 255"), "bad PGM/PPM header"));
    CHECK(contains(readError("maxval.pgm", "P2 1 1 65536\n1\n"), "bad PGM/PPM header"));
    CHECK(contains(readError("short.pgm", std::string("P5 2 2 255\n\x00\x01", 13)), "truncated"));
    CHECK(contains(readError("text.pgm", "P2 2 1 255\n1 x\n"), "bad pixel data"));
    CHECK(contains(readError("over.pgm", "P2 1 1 10\n11\n"), "bad pixel data"));
    CHECK(contains(readError("short.ppm", "P3 1 1 255\n1 2\n"), "bad pixel data"));
    CHECK(contains(readError("huge.pgm", "P5 999999999 999999999 255\n"), "too large"));
}

// maxval 超过 255：U16，值原样保留，二进制的每个值两个字节、高位在前。
void testSixteenBit() {
    oi::Image img;
    CHECK(oi::cli::readNetpbm(
              writeFile("16位.pgm", std::string("P5 2 1 65535\n\x01\x02\xff\xfe", 17)), &img)
              .ok());
    CHECK(img.width == 2 && img.height == 1 && img.channels == 1);
    CHECK(img.depth == oi::PixelDepth::kU16);
    CHECK(at16(img, 0, 0) == 0x0102 && at16(img, 1, 0) == 0xfffe);

    // 12 位相机常见的 maxval 4095：不换算。
    CHECK(oi::cli::decodeNetpbm("P2 2 1 4095\n0 4095\n", "文本", &img).ok());
    CHECK(img.depth == oi::PixelDepth::kU16 && at16(img, 0, 0) == 0 && at16(img, 1, 0) == 4095);

    // P6：RGB 转成 BGR。
    CHECK(oi::cli::decodeNetpbm(std::string("P6 1 1 1000\n\x00\x01\x00\x02\x03\xe8", 18), "彩色",
                                &img)
              .ok());
    CHECK(img.channels == 3 && img.depth == oi::PixelDepth::kU16);
    CHECK(at16(img, 0, 0, 0) == 1000 && at16(img, 0, 0, 1) == 2 && at16(img, 0, 0, 2) == 1);

    const oi::Status truncated =
        oi::cli::decodeNetpbm(std::string("P5 1 1 65535\n\x00", 14), "样图", &img);
    CHECK(!truncated.ok() && truncated.message() == "样图: truncated pixel data");
    const oi::Status over =
        oi::cli::decodeNetpbm(std::string("P5 1 1 1000\n\x03\xe9", 14), "样图", &img);
    CHECK(!over.ok() && contains(over.message(), "bad pixel data"));
}

// 只读头：尺寸、通道数、maxval、像素从哪里开始。
void testHeader() {
    oi::cli::NetpbmHeader h;
    CHECK(oi::cli::readNetpbmHeader("P6\n# 注释\n640 480\n65535\nxyz", "头", &h).ok());
    CHECK(h.width == 640 && h.height == 480 && h.channels == 3 && h.maxval == 65535);
    CHECK(!h.ascii && h.data_offset == 26);
    CHECK(oi::cli::readNetpbmHeader("P2 3 2 15 1 2", "头", &h).ok());
    CHECK(h.ascii && h.channels == 1 && h.data_offset == 9);
    const oi::Status png = oi::cli::readNetpbmHeader("\x89PNG", "头", &h);
    CHECK(png.code() == oi::StatusCode::kInvalidArgument);
    CHECK(png.message() == "头: not a PGM/PPM file (expected P2, P3, P5 or P6)");
}

}  // namespace

int main() {
    testGray();
    testColor();
    testErrors();
    testSixteenBit();
    testHeader();
    std::error_code ec;
    fs::remove_all(testDir(), ec);
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
