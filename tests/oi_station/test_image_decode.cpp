// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 样图的解码（apps/oi_station/image_decode.h，docs/api/service-api.md 3.12）：
// 1. 只看文件头：PNG（颜色类型、16 位、tRNS）、JPEG（前面有别的段、填充字节）、BMP（两种信息头、
//    从上到下存）、PGM、PPM。
// 2. 解码：PGM、PPM（8 位、16 位）；带 OpenCV 时 PNG 的灰度、16 位、彩色、带透明通道（丢掉）、
//    带透明通道的灰度（变成灰度），JPEG，BMP；不带 OpenCV 时 PNG 报 bad_image。
// 3. 坏文件、认不出来的格式：bad_image；按文件头算超过上限：image_too_large，不解码。
// PNG 测试图用不压缩的 deflate 块自己拼，不依赖 zlib。

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "image_decode.h"

#if defined(OI_TEST_WITH_OPENCV)
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#endif

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

using oi::station::ImageFileInfo;
using oi::station::ImageFormat;

constexpr std::size_t kLimit = std::size_t{256} << 20;  // 3.12：解码后最多 256 MiB

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

void putBe32(std::string* s, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8)
        s->push_back(static_cast<char>((v >> shift) & 0xFF));
}

void putLe16(std::string* s, std::uint32_t v) {
    s->push_back(static_cast<char>(v & 0xFF));
    s->push_back(static_cast<char>((v >> 8) & 0xFF));
}

void putLe32(std::string* s, std::uint32_t v) {
    putLe16(s, v & 0xFFFF);
    putLe16(s, v >> 16);
}

std::uint32_t crc32(const std::string& data) {
    std::uint32_t c = 0xFFFFFFFFu;
    for (const char ch : data) {
        c ^= static_cast<std::uint8_t>(ch);
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

std::string pngChunk(const std::string& type, const std::string& data) {
    std::string out;
    putBe32(&out, static_cast<std::uint32_t>(data.size()));
    out += type;
    out += data;
    putBe32(&out, crc32(type + data));
    return out;
}

// 不压缩的 PNG：rows 是每行的原始字节（不含过滤类型）。extra 是 IHDR 和 IDAT 之间的块。
// with_data 为 false 时只有 IHDR 和 IEND（只给只看文件头的测试用）。
std::string makePng(std::uint32_t width, std::uint32_t height, int bit_depth, int color_type,
                    const std::vector<std::string>& rows, const std::string& extra = "",
                    bool with_data = true) {
    std::string ihdr;
    putBe32(&ihdr, width);
    putBe32(&ihdr, height);
    ihdr.push_back(static_cast<char>(bit_depth));
    ihdr.push_back(static_cast<char>(color_type));
    ihdr.append(3, '\0');  // 压缩、过滤、隔行
    std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + pngChunk("IHDR", ihdr) + extra;
    if (with_data) {
        std::string raw;
        for (const auto& row : rows) {
            raw.push_back('\0');  // 不过滤
            raw += row;
        }
        // zlib：78 01，一个不压缩的块（BFINAL=1，BTYPE=00），Adler-32。
        std::string z("\x78\x01\x01", 3);
        putLe16(&z, static_cast<std::uint32_t>(raw.size()));
        putLe16(&z, static_cast<std::uint32_t>(~raw.size()) & 0xFFFF);
        z += raw;
        std::uint32_t a = 1;
        std::uint32_t b = 0;
        for (const char ch : raw) {
            a = (a + static_cast<std::uint8_t>(ch)) % 65521;
            b = (b + a) % 65521;
        }
        putBe32(&z, (b << 16) | a);
        png += pngChunk("IDAT", z);
    }
    return png + pngChunk("IEND", "");
}

// 信息头 40 字节的 BMP 的前 30 个字节（只给只看文件头的测试用）。
std::string bmpHeader(std::int32_t width, std::int32_t height, std::uint32_t bits) {
    std::string b = "BM";
    putLe32(&b, 0);   // 文件大小
    putLe32(&b, 0);   // 保留
    putLe32(&b, 54);  // 像素数据的位置
    putLe32(&b, 40);
    putLe32(&b, static_cast<std::uint32_t>(width));
    putLe32(&b, static_cast<std::uint32_t>(height));
    putLe16(&b, 1);
    putLe16(&b, bits);
    return b;
}

std::uint8_t at8(const oi::Image& img, int x, int y, int c = 0) {
    return img.data.get()[static_cast<std::size_t>(y) * img.stride +
                          static_cast<std::size_t>(x * img.channels + c)];
}

std::uint16_t at16(const oi::Image& img, int x, int y, int c = 0) {
    const std::uint8_t* row = img.data.get() + static_cast<std::size_t>(y) * img.stride;
    return reinterpret_cast<const std::uint16_t*>(row)[x * img.channels + c];
}

// 解码应当失败：返回 reason，错误信息放进 *message。
std::string decodeReason(const std::string& bytes, std::string* message = nullptr,
                         std::size_t limit = kLimit) {
    oi::Image img;
    std::string reason;
    const oi::Status st = oi::station::decodeImageFile(bytes, limit, &img, &reason);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    if (message != nullptr) *message = st.message();
    return reason;
}

bool decodeOk(const std::string& bytes, oi::Image* img) {
    std::string reason = "unchanged";
    const oi::Status st = oi::station::decodeImageFile(bytes, kLimit, img, &reason);
    if (!st.ok()) std::cerr << "  (decode failed: " << st.message() << ")\n";
    return st.ok() && reason.empty();
}

void testSniff() {
    ImageFileInfo info;
    // PNG：灰度加透明、彩色（有没有 tRNS）、16 位灰度。
    CHECK(oi::station::sniffImageFile(makePng(2, 1, 8, 4, {std::string(4, '\0')}), &info));
    CHECK(info.format == ImageFormat::kPng && info.width == 2 && info.height == 1);
    CHECK(info.gray && info.decoded_channels == 4 && info.sample_bytes == 1);
    CHECK(oi::station::sniffImageFile(makePng(3, 2, 8, 2, {}, "", false), &info));
    CHECK(!info.gray && info.decoded_channels == 3);
    CHECK(oi::station::sniffImageFile(
        makePng(3, 2, 8, 2, {}, pngChunk("tRNS", std::string(6, '\0')), false), &info));
    CHECK(info.decoded_channels == 4);
    CHECK(oi::station::sniffImageFile(makePng(70000, 5, 16, 0, {}, "", false), &info));
    CHECK(info.width == 70000 && info.gray && info.decoded_channels == 1 && info.sample_bytes == 2);
    CHECK(!oi::station::sniffImageFile(makePng(0, 5, 8, 0, {}, "", false), &info));
    CHECK(!oi::station::sniffImageFile(makePng(5, 5, 8, 5, {}, "", false), &info));
    CHECK(!oi::station::sniffImageFile(makePng(5, 5, 3, 0, {}, "", false), &info));

    // JPEG：APP0 段和填充字节在 SOF 前面。
    std::string jpeg("\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00", 20);
    jpeg += std::string("\xFF\xFF\xC0\x00\x11\x08\x00\x10\x00\x20\x03", 11) + std::string(9, '\0');
    CHECK(oi::station::sniffImageFile(jpeg, &info));
    CHECK(info.format == ImageFormat::kJpeg && info.width == 32 && info.height == 16);
    CHECK(!info.gray && info.decoded_channels == 3 && info.sample_bytes == 1);
    // 还没有 SOF 就开始扫描。
    CHECK(!oi::station::sniffImageFile(std::string("\xFF\xD8\xFF\xDA\x00\x08", 6) + "xxxxxxxx",
                                       &info));

    // BMP：负的高度是从上到下存；32 位的算 4 个通道；12 字节的老信息头。
    CHECK(oi::station::sniffImageFile(bmpHeader(5, -7, 24), &info));
    CHECK(info.format == ImageFormat::kBmp && info.width == 5 && info.height == 7);
    CHECK(info.decoded_channels == 3);
    CHECK(oi::station::sniffImageFile(bmpHeader(5, 7, 32), &info));
    CHECK(info.decoded_channels == 4);
    std::string core = "BM";
    putLe32(&core, 0);
    putLe32(&core, 0);
    putLe32(&core, 26);
    putLe32(&core, 12);
    putLe16(&core, 3);
    putLe16(&core, 2);
    putLe16(&core, 1);
    putLe16(&core, 8);
    CHECK(oi::station::sniffImageFile(core, &info));
    CHECK(info.width == 3 && info.height == 2 && info.decoded_channels == 3);
    CHECK(!oi::station::sniffImageFile(bmpHeader(0, 7, 24), &info));
    CHECK(!oi::station::sniffImageFile(bmpHeader(5, 7, 12), &info));

    // PGM、PPM。
    CHECK(oi::station::sniffImageFile("P5 640 480 65535\n", &info));
    CHECK(info.format == ImageFormat::kPgm && info.gray && info.sample_bytes == 2);
    CHECK(oi::station::sniffImageFile("P3 2 2 255\n", &info));
    CHECK(info.format == ImageFormat::kPpm && info.decoded_channels == 3);

    CHECK(!oi::station::sniffImageFile("GIF89a", &info));
    CHECK(!oi::station::sniffImageFile("", &info));
    CHECK(std::string(oi::station::imageFormatName(ImageFormat::kJpeg)) == "JPEG");
}

void testNetpbm() {
    oi::Image img;
    CHECK(decodeOk(std::string("P5 2 1 255\n\x05\xfa", 13), &img));
    CHECK(img.width == 2 && img.channels == 1 && img.depth == oi::PixelDepth::kU8);
    CHECK(at8(img, 0, 0) == 5 && at8(img, 1, 0) == 250);
    // 16 位原样保留。
    CHECK(decodeOk(std::string("P5 1 1 65535\n\x12\x34", 15), &img));
    CHECK(img.depth == oi::PixelDepth::kU16 && at16(img, 0, 0) == 0x1234);
    // 彩色是 B、G、R。
    CHECK(decodeOk("P3 1 1 255\n1 2 3\n", &img));
    CHECK(img.channels == 3 && at8(img, 0, 0, 0) == 3 && at8(img, 0, 0, 2) == 1);

    std::string message;
    CHECK(decodeReason(std::string("P5 2 2 255\n\x01", 12), &message) == "bad_image");
    CHECK(message == "PGM image: truncated pixel data");
    // 按文件头算：20000 × 20000 × 2 字节超过 256 MiB，不用读到像素就知道。
    CHECK(decodeReason("P5 20000 20000 65535\n", &message) == "image_too_large");
    CHECK(contains(message, "20000x20000") && contains(message, "763 MiB") &&
          contains(message, "256 MiB"));
    // 上限按解码后的字节算：2 × 1 × 2 字节的图，上限 3 字节就不行。
    CHECK(decodeReason(std::string("P5 2 1 65535\n\x00\x01\x00\x02", 17), nullptr, 3) ==
          "image_too_large");
}

void testUnknown() {
    std::string message;
    CHECK(decodeReason("GIF89a\x01\x00\x01\x00", &message) == "bad_image");
#if defined(OI_TEST_WITH_OPENCV)
    CHECK(message == "not a PNG, JPEG, BMP, PGM or PPM image");
#else
    CHECK(message == "not a PGM or PPM image");
#endif
    CHECK(decodeReason("") == "bad_image");
    // 按文件头算超过上限的 PNG：只有头，不解码。
    CHECK(decodeReason(makePng(100000, 100000, 8, 2, {}, "", false), &message) ==
          "image_too_large");
}

#if defined(OI_TEST_WITH_OPENCV)

std::string encode(const char* ext, const cv::Mat& mat) {
    std::vector<unsigned char> bytes;
    CHECK(cv::imencode(ext, mat, bytes));
    return std::string(bytes.begin(), bytes.end());
}

void testOpenCvFormats() {
    oi::Image img;
    // 带透明通道的灰度 PNG：变成灰度。
    CHECK(decodeOk(makePng(2, 1, 8, 4, {std::string("\x0a\xff\xc8\x00", 4)}), &img));
    CHECK(img.width == 2 && img.channels == 1 && img.depth == oi::PixelDepth::kU8);
    CHECK(at8(img, 0, 0) == 10 && at8(img, 1, 0) == 200);

    // 彩色加透明：丢掉透明通道，B、G、R 原样。
    cv::Mat bgra(2, 3, CV_8UC4, cv::Scalar(10, 20, 30, 40));
    bgra.at<cv::Vec4b>(1, 2) = cv::Vec4b(1, 2, 3, 0);
    CHECK(decodeOk(encode(".png", bgra), &img));
    CHECK(img.width == 3 && img.height == 2 && img.channels == 3);
    CHECK(at8(img, 0, 0, 0) == 10 && at8(img, 0, 0, 1) == 20 && at8(img, 0, 0, 2) == 30);
    CHECK(at8(img, 2, 1, 0) == 1 && at8(img, 2, 1, 1) == 2 && at8(img, 2, 1, 2) == 3);

    // 16 位灰度 PNG：原样保留。
    cv::Mat gray16(2, 2, CV_16UC1, cv::Scalar(4095));
    gray16.at<std::uint16_t>(1, 1) = 65535;
    CHECK(decodeOk(encode(".png", gray16), &img));
    CHECK(img.channels == 1 && img.depth == oi::PixelDepth::kU16);
    CHECK(at16(img, 0, 0) == 4095 && at16(img, 1, 1) == 65535);

    // 8 位彩色 PNG、BMP：无损，原样。
    cv::Mat bgr(3, 4, CV_8UC3, cv::Scalar(7, 8, 9));
    bgr.at<cv::Vec3b>(2, 3) = cv::Vec3b(200, 100, 50);
    for (const char* ext : {".png", ".bmp"}) {
        CHECK(decodeOk(encode(ext, bgr), &img));
        CHECK(img.width == 4 && img.height == 3 && img.channels == 3);
        CHECK(img.depth == oi::PixelDepth::kU8);
        CHECK(at8(img, 0, 0, 0) == 7 && at8(img, 3, 2, 0) == 200 && at8(img, 3, 2, 2) == 50);
    }

    // JPEG：灰度 1 个通道，彩色 3 个通道（有损，只看尺寸）。
    CHECK(decodeOk(encode(".jpg", cv::Mat(16, 24, CV_8UC1, cv::Scalar(128))), &img));
    CHECK(img.width == 24 && img.height == 16 && img.channels == 1);
    CHECK(decodeOk(encode(".jpg", cv::Mat(16, 24, CV_8UC3, cv::Scalar(10, 100, 200))), &img));
    CHECK(img.width == 24 && img.height == 16 && img.channels == 3);

    // 坏文件：头是对的，数据断了或者是乱的。
    const std::string png = encode(".png", bgr);
    std::string message;
    CHECK(decodeReason(png.substr(0, png.size() / 2), &message) == "bad_image");
    CHECK(contains(message, "PNG"));
    std::string garbled = makePng(4, 3, 8, 2, {}, pngChunk("IDAT", "not zlib data"), false);
    CHECK(decodeReason(garbled) == "bad_image");
    const std::string jpeg = encode(".jpg", bgr);
    CHECK(decodeReason(jpeg.substr(0, 30)) == "bad_image");
}

#else

void testWithoutOpenCv() {
    std::string message;
    CHECK(decodeReason(makePng(2, 1, 8, 0, {std::string(2, '\0')}), &message) == "bad_image");
    CHECK(message == "this build reads only PGM and PPM images; PNG needs a build with OpenCV");
}

#endif

}  // namespace

int main() {
    testSniff();
    testNetpbm();
    testUnknown();
#if defined(OI_TEST_WITH_OPENCV)
    testOpenCvFormats();
#else
    testWithoutOpenCv();
#endif
    if (g_failures == 0) std::cout << "all oi_station image decode tests passed\n";
    return g_failures;
}
