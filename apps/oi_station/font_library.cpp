// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "font_library.h"

#include <algorithm>
#include <filesystem>
#include <set>
#include <system_error>
#include <utility>

#include "named_dirs.h"
#include "oi/ocr_font_file.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kExtension[] = ".json";

// 是不是字模文件的名字。写到一半的临时文件扩展名不是 .json，不算。
bool isFontPath(const fs::path& path) {
    const std::string file = path.filename().u8string();
    return !file.empty() && file[0] != '.' && path.extension() == kExtension;
}

FontInfo readFont(const fs::path& path, ConfigText* file) {
    FontInfo info;
    info.name = path.stem().u8string();
    info.path = displayPath(path.u8string());
    std::error_code ec;
    const fs::file_time_type time = fs::last_write_time(path, ec);
    if (!ec) info.time = toSystemTime(time);
    ConfigText text;
    std::vector<OcrGlyph> glyphs;
    Status st = readConfigText(path.u8string(), &text);
    if (st.ok()) {
        info.revision = text.revision;
        info.size_bytes = text.bytes.size();
        st = parseOcrFont(text.bytes, &glyphs);
    } else {
        const std::uintmax_t size = fs::file_size(path, ec);
        if (!ec) info.size_bytes = size;
    }
    if (st.ok()) {
        info.glyphs = glyphs.size();
        // UTF-8 按字节比大小和按码位比是一样的。
        std::set<std::string> chars;
        for (OcrGlyph& glyph : glyphs) chars.insert(std::move(glyph.text));
        info.chars.assign(chars.begin(), chars.end());
    } else {
        info.problem = st.message();
    }
    if (file != nullptr) *file = std::move(text);
    return info;
}

}  // namespace

FontLibrary::FontLibrary(std::string dir) : dir_(std::move(dir)) {}

std::vector<FontInfo> FontLibrary::list() const {
    std::vector<FontInfo> fonts;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir_), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_error;
        if (!isFontPath(it->path()) || !it->is_regular_file(entry_error)) continue;
        fonts.push_back(readFont(it->path(), nullptr));
    }
    std::sort(fonts.begin(), fonts.end(), [](const FontInfo& a, const FontInfo& b) {
        return a.time != b.time ? a.time > b.time : a.name < b.name;
    });
    return fonts;
}

bool FontLibrary::find(const std::string& name, FontInfo* out, ConfigText* file) const {
    // 和目录里实际有的名字比，不拿 name 拼路径。
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir_), ec), end; !ec && it != end; it.increment(ec)) {
        if (!isFontPath(it->path()) || it->path().stem().u8string() != name) continue;
        std::error_code entry_error;
        if (!it->is_regular_file(entry_error)) return false;
        *out = readFont(it->path(), file);
        return true;
    }
    return false;
}

bool FontLibrary::taken(const std::string& name) const {
    return nameTaken(fs::u8path(dir_), name + kExtension);
}

std::string FontLibrary::pathOf(const std::string& name) const {
    return (fs::u8path(dir_) / fs::u8path(name + kExtension)).u8string();
}

}  // namespace station
}  // namespace oi
