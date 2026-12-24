// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 格式见 PKWARE 的 APPNOTE.TXT（ZIP）和 RFC 1951（deflate）。
#include "zip_file.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>

namespace oi {
namespace station {
namespace {

constexpr std::uint16_t kStored = 0, kDeflated = 8;
constexpr std::uint32_t kEndSignature = 0x06054b50, kCentralSignature = 0x02014b50,
                        kLocalSignature = 0x04034b50;
constexpr std::size_t kEndSize = 22, kCentralSize = 46, kLocalSize = 30;
constexpr std::size_t kWindow = 32 * 1024;

using WriteFn = std::function<Status(const char* data, std::size_t size)>;

Status bad(const std::string& why) {
    return Status(StatusCode::kInvalidArgument, "not a usable ZIP file: " + why);
}

std::uint32_t u16(const char* p) {
    return static_cast<unsigned char>(p[0]) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8;
}
std::uint32_t u32(const char* p) { return u16(p) | u16(p + 2) << 16; }

bool readAt(std::ifstream& file, std::uint64_t offset, char* data, std::size_t size) {
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset));
    file.read(data, static_cast<std::streamsize>(size));
    return static_cast<std::size_t>(file.gcount()) == size;
}

std::array<std::uint32_t, 256> crcTable() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) != 0 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    return table;
}

// 数大小、算校验值，再往外交。
class Output {
public:
    Output(const WriteFn& write, std::uint64_t limit) : write_(write), limit_(limit) {}

    Status write(const char* data, std::size_t size) {
        static const std::array<std::uint32_t, 256> kTable = crcTable();
        size_ += size;
        if (size_ > limit_) return bad("a file is larger than it says");
        for (std::size_t i = 0; i < size; ++i) {
            crc_ = kTable[(crc_ ^ static_cast<unsigned char>(data[i])) & 0xff] ^ (crc_ >> 8);
        }
        return write_(data, size);
    }
    std::uint64_t size() const { return size_; }
    std::uint32_t crc() const { return ~crc_; }

private:
    const WriteFn& write_;
    const std::uint64_t limit_;
    std::uint64_t size_ = 0;
    std::uint32_t crc_ = 0xffffffffu;
};

// 一段压缩过的内容，读到头以后都是 0。
class BitReader {
public:
    BitReader(std::ifstream& file, std::uint64_t size)
        : file_(file), left_(size), buffer_(64 * 1024) {}

    // 接下来的 count（最多 32）位，先不用掉。
    std::uint32_t peek(int count) {
        while (count_ < count) {
            bits_ |= static_cast<std::uint64_t>(nextByte()) << count_;
            count_ += 8;
        }
        return static_cast<std::uint32_t>(bits_ & ((std::uint64_t{1} << count) - 1));
    }
    void skip(int count) {
        bits_ >>= count;
        count_ -= count;
    }
    std::uint32_t take(int count) {
        const std::uint32_t value = peek(count);
        skip(count);
        return value;
    }
    void alignToByte() { skip(count_ % 8); }
    // 用掉的比有的多。
    bool overrun() const { return padding_ > count_ / 8; }

private:
    unsigned char nextByte() {
        if (at_ == filled_) {
            const auto want = static_cast<std::size_t>(
                std::min<std::uint64_t>(left_, static_cast<std::uint64_t>(buffer_.size())));
            if (want > 0) file_.read(buffer_.data(), static_cast<std::streamsize>(want));
            filled_ = want > 0 ? static_cast<std::size_t>(file_.gcount()) : 0;
            at_ = 0;
            left_ = filled_ == want ? left_ - filled_ : 0;
            if (filled_ == 0) {
                ++padding_;
                return 0;
            }
        }
        return static_cast<unsigned char>(buffer_[at_++]);
    }

    std::ifstream& file_;
    std::uint64_t left_;
    std::vector<char> buffer_;
    std::size_t at_ = 0, filled_ = 0;
    std::uint64_t bits_ = 0;
    int count_ = 0;
    int padding_ = 0;  // 读到头以后补了几个 0
};

// 哈夫曼编码：用接下来的 15 位直接查。
class Huffman {
public:
    // lengths 是每个符号的编码长度，0 表示没有这个符号。编码多出来（一个编码两种意思）时返回
    // false。
    bool build(const std::uint8_t* lengths, std::size_t count) {
        std::array<std::uint32_t, kMaxBits + 1> per_length{}, next{};
        for (std::size_t i = 0; i < count; ++i) ++per_length[lengths[i]];
        std::uint32_t code = 0;
        per_length[0] = 0;
        for (std::size_t bits = 1; bits <= kMaxBits; ++bits) {
            code = (code + per_length[bits - 1]) << 1;
            next[bits] = code;
            if (code + per_length[bits] > (1u << bits)) return false;
        }
        table_.assign(std::size_t{1} << kMaxBits, 0);
        for (std::size_t symbol = 0; symbol < count; ++symbol) {
            const std::uint32_t bits = lengths[symbol];
            if (bits == 0) continue;
            std::uint32_t reversed = 0;  // 编码的高位在前，别的都是低位在前
            for (std::uint32_t i = 0, c = next[bits]++; i < bits; ++i, c >>= 1) {
                reversed = reversed << 1 | (c & 1);
            }
            const auto entry = static_cast<std::uint16_t>(symbol << 4 | bits);
            for (std::size_t i = reversed; i < table_.size(); i += std::size_t{1} << bits) {
                table_[i] = entry;
            }
        }
        return true;
    }
    // 没有这个编码时返回 -1。
    int decode(BitReader& in) const {
        const std::uint16_t entry = table_[in.peek(kMaxBits)];
        if (entry == 0) return -1;
        in.skip(entry & 15);
        return entry >> 4;
    }

private:
    static constexpr std::size_t kMaxBits = 15;
    std::vector<std::uint16_t> table_;
};

class Inflater {
public:
    Inflater(BitReader& in, Output& out) : in_(in), out_(out), window_(kWindow) {}

    Status run() {
        for (bool last = false; !last;) {
            last = in_.take(1) != 0;
            Status st;
            switch (in_.take(2)) {
                case 0:
                    st = stored();
                    break;
                case 1:
                    st = fixedCodes();
                    break;
                case 2:
                    st = dynamicCodes();
                    break;
                default:
                    st = bad("unknown block type");
            }
            if (!st.ok()) return st;
        }
        return flush();
    }

private:
    Status flush() {
        const Status st = at_ == 0 ? Status::Ok() : out_.write(window_.data(), at_);
        at_ = 0;
        return st;
    }
    Status put(char c) {
        window_[at_++] = c;
        filled_ = std::max(filled_, at_);
        return at_ == kWindow ? flush() : Status::Ok();
    }

    Status stored() {
        in_.alignToByte();
        const std::uint32_t size = in_.take(16);
        if (in_.take(16) != (size ^ 0xffffu)) return bad("a stored block is damaged");
        for (std::uint32_t i = 0; i < size; ++i) {
            const Status st = put(static_cast<char>(in_.take(8)));
            if (!st.ok()) return st;
            if (in_.overrun()) return bad("it ends too early");
        }
        return Status::Ok();
    }

    Status fixedCodes() {
        std::array<std::uint8_t, 288> lengths{};
        for (std::size_t i = 0; i < lengths.size(); ++i) {
            lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        }
        std::array<std::uint8_t, 30> distances{};
        distances.fill(5);
        if (!literals_.build(lengths.data(), lengths.size()) ||
            !distances_.build(distances.data(), distances.size())) {
            return bad("damaged codes");
        }
        return codes();
    }

    Status dynamicCodes() {
        constexpr std::uint8_t kOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                             11, 4,  12, 3, 13, 2, 14, 1, 15};
        const std::size_t literal_count = in_.take(5) + 257;
        const std::size_t distance_count = in_.take(5) + 1;
        const std::size_t order_count = in_.take(4) + 4;
        std::array<std::uint8_t, 19> order{};
        for (std::size_t i = 0; i < order_count; ++i) {
            order[kOrder[i]] = static_cast<std::uint8_t>(in_.take(3));
        }
        if (literal_count > 286 || distance_count > 30 ||
            !literals_.build(order.data(), order.size())) {
            return bad("damaged codes");
        }
        std::array<std::uint8_t, 286 + 30> lengths{};
        for (std::size_t i = 0; i < literal_count + distance_count;) {
            const int symbol = literals_.decode(in_);
            if (symbol < 0 || in_.overrun()) return bad("damaged codes");
            if (symbol < 16) {
                lengths[i++] = static_cast<std::uint8_t>(symbol);
                continue;
            }
            if (symbol == 16 && i == 0) return bad("damaged codes");
            const std::uint8_t value = symbol == 16 ? lengths[i - 1] : std::uint8_t{0};
            const std::size_t repeat = symbol == 16   ? 3 + in_.take(2)
                                       : symbol == 17 ? 3 + in_.take(3)
                                                      : 11 + in_.take(7);
            if (i + repeat > literal_count + distance_count) return bad("damaged codes");
            for (std::size_t end = i + repeat; i < end; ++i) lengths[i] = value;
        }
        if (!literals_.build(lengths.data(), literal_count) ||
            !distances_.build(lengths.data() + literal_count, distance_count)) {
            return bad("damaged codes");
        }
        return codes();
    }

    Status codes() {
        constexpr std::uint16_t kLengthBase[29] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                                   15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                                   67, 83, 99, 115, 131, 163, 195, 227, 258};
        constexpr std::uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                   2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        constexpr std::uint16_t kDistanceBase[30] = {
            1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
            193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        for (;;) {
            const int symbol = literals_.decode(in_);
            if (in_.overrun()) return bad("it ends too early");
            if (symbol == 256) return Status::Ok();
            if (symbol < 0 || symbol > 285) return bad("damaged data");
            if (symbol < 256) {
                const Status st = put(static_cast<char>(symbol));
                if (!st.ok()) return st;
                continue;
            }
            const std::size_t length =
                kLengthBase[symbol - 257] + in_.take(kLengthExtra[symbol - 257]);
            const int code = distances_.decode(in_);
            if (code < 0 || code > 29) return bad("damaged data");
            const std::size_t distance =
                kDistanceBase[code] + in_.take(code < 4 ? 0 : code / 2 - 1);
            // window_ 转着用：写满过一圈以后 filled_ 就是整个窗口。
            if (distance > filled_) return bad("damaged data");
            for (std::size_t i = 0; i < length; ++i) {
                const Status st = put(window_[(at_ + kWindow - distance) % kWindow]);
                if (!st.ok()) return st;
            }
        }
    }

    BitReader& in_;
    Output& out_;
    std::vector<char> window_;
    std::size_t at_ = 0;      // 下一个字节写在哪
    std::size_t filled_ = 0;  // 窗口里有多少字节是写过的
    Huffman literals_, distances_;
};

}  // namespace

Status listZip(const std::string& utf8_path, std::vector<ZipEntry>* out) {
    std::ifstream file(std::filesystem::u8path(utf8_path), std::ios::binary | std::ios::ate);
    if (!file) return Status(StatusCode::kNotFound, "cannot open " + utf8_path);
    const auto file_size = static_cast<std::uint64_t>(file.tellg());
    // 目录的位置写在文件最后，后面可能还有一段最长 65535 字节的注释。
    std::string tail(static_cast<std::size_t>(std::min<std::uint64_t>(file_size, 65535 + kEndSize)),
                     '\0');
    if (tail.size() < kEndSize || !readAt(file, file_size - tail.size(), &tail[0], tail.size())) {
        return bad("it is too short");
    }
    std::size_t end = tail.size() - kEndSize;
    while (u32(&tail[end]) != kEndSignature) {
        if (end-- == 0) return bad("no directory found");
    }
    const std::uint32_t count = u16(&tail[end + 10]);
    const std::uint64_t size = u32(&tail[end + 12]), offset = u32(&tail[end + 16]);
    if (offset + size > file_size) return bad("the directory is damaged");
    std::string directory(static_cast<std::size_t>(size), '\0');
    if (!readAt(file, offset, &directory[0], directory.size())) {
        return bad("the directory is damaged");
    }
    std::vector<ZipEntry> entries;
    std::size_t at = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (at + kCentralSize > directory.size() || u32(&directory[at]) != kCentralSignature) {
            return bad("the directory is damaged");
        }
        const char* p = &directory[at];
        const std::size_t name_size = u16(p + 28);
        if (at + kCentralSize + name_size > directory.size()) return bad("a name is damaged");
        ZipEntry entry;
        entry.name.assign(p + kCentralSize, name_size);
        entry.method = static_cast<std::uint16_t>(u16(p + 10));
        entry.crc32 = u32(p + 16);
        entry.compressed_size = u32(p + 20);
        entry.size = u32(p + 24);
        entry.header_offset = u32(p + 42);
        at += kCentralSize + name_size + u16(p + 30) + u16(p + 32);
        if (!entry.name.empty() && entry.name.back() != '/') entries.push_back(std::move(entry));
    }
    *out = std::move(entries);
    return Status::Ok();
}

Status extractZipEntry(const std::string& utf8_path, const ZipEntry& entry, const WriteFn& write) {
    std::ifstream file(std::filesystem::u8path(utf8_path), std::ios::binary);
    if (!file) return Status(StatusCode::kNotFound, "cannot open " + utf8_path);
    char header[kLocalSize];
    if (!readAt(file, entry.header_offset, header, kLocalSize) || u32(header) != kLocalSignature) {
        return bad("the header of " + entry.name + " is damaged");
    }
    file.seekg(static_cast<std::streamoff>(u16(header + 26) + u16(header + 28)), std::ios::cur);
    Output out(write, entry.size);
    BitReader in(file, entry.compressed_size);
    Status st;
    if (entry.method == kDeflated) {
        st = Inflater(in, out).run();
        if (st.ok() && in.overrun()) st = bad("it ends too early");
    } else if (entry.method == kStored) {
        std::vector<char> buffer(kWindow);
        std::uint64_t left = entry.compressed_size;
        while (left > 0 && st.ok()) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, buffer.size()));
            file.read(buffer.data(), static_cast<std::streamsize>(n));
            if (static_cast<std::size_t>(file.gcount()) != n) return bad("it ends too early");
            st = out.write(buffer.data(), n);
            left -= n;
        }
    } else {
        st = bad(entry.name + " uses an unsupported compression method");
    }
    if (st.ok() && (out.size() != entry.size || out.crc() != entry.crc32)) {
        st = bad(entry.name + " is damaged");
    }
    return st;
}

}  // namespace station
}  // namespace oi
