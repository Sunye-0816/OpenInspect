// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "console_input.h"

#include <cstddef>
#include <iostream>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

namespace oi {
namespace station {
namespace {

// 不是终端（管道、文件）时按字节读一行，当成 UTF-8。
Status readLineFromStream(std::string* out) {
    std::string line;
    if (!std::getline(std::cin, line)) {
        return Status(StatusCode::kInvalidArgument, "no password on standard input");
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();
    *out = std::move(line);
    return Status::Ok();
}

}  // namespace

#if defined(_WIN32)

bool stdinIsTerminal() {
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    return h != INVALID_HANDLE_VALUE && h != nullptr && GetConsoleMode(h, &mode) != 0;
}

Status readPasswordLine(const std::string& prompt, std::string* out) {
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (h == INVALID_HANDLE_VALUE || h == nullptr || GetConsoleMode(h, &mode) == 0) {
        return readLineFromStream(out);
    }
    // 控制台：关掉回显，按宽字符读（窄字符接口读到的是控制台代码页，中文 Windows 上是 GBK），
    // 再转成 UTF-8。
    std::cerr << prompt << std::flush;
    SetConsoleMode(h, (mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT)) | ENABLE_LINE_INPUT |
                          ENABLE_PROCESSED_INPUT);
    std::wstring wline;
    wchar_t buf[256];
    bool got_line = false;
    bool lf_pending = false;
    while (!got_line) {
        DWORD n = 0;
        if (ReadConsoleW(h, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])), &n, nullptr) ==
                0 ||
            n == 0) {
            break;
        }
        for (DWORD i = 0; i < n; ++i) {
            if (buf[i] == L'\r' || buf[i] == L'\n') {
                got_line = true;
                // 一行以 \r\n 结尾。\r 正好是这次读到的最后一个字符时 \n 还在输入缓冲区里，
                // 不读掉的话下一次读密码会读到空行。
                lf_pending = buf[i] == L'\r' && i + 1 == n;
                break;
            }
            wline.push_back(buf[i]);
        }
    }
    if (lf_pending) {
        DWORD n = 0;
        ReadConsoleW(h, buf, 1, &n, nullptr);
    }
    SetConsoleMode(h, mode);
    SecureZeroMemory(buf, sizeof(buf));
    std::cerr << "\n";
    if (!got_line) {
        SecureZeroMemory(&wline[0], wline.size() * sizeof(wchar_t));
        return Status(StatusCode::kInvalidArgument, "no password on standard input");
    }
    std::string utf8;
    if (!wline.empty()) {
        const int wlen = static_cast<int>(wline.size());
        const int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wline.data(), wlen,
                                            nullptr, 0, nullptr, nullptr);
        if (len > 0) {
            utf8.resize(static_cast<std::size_t>(len));
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wline.data(), wlen, &utf8[0], len,
                                nullptr, nullptr);
        }
        SecureZeroMemory(&wline[0], wline.size() * sizeof(wchar_t));
        if (len <= 0) {
            return Status(StatusCode::kInvalidArgument, "the password is not valid Unicode");
        }
    }
    *out = std::move(utf8);
    return Status::Ok();
}

#else

bool stdinIsTerminal() { return isatty(STDIN_FILENO) == 1; }

Status readPasswordLine(const std::string& prompt, std::string* out) {
    if (!stdinIsTerminal()) return readLineFromStream(out);
    std::cerr << prompt << std::flush;
    termios old_mode{};
    bool restore = false;
    if (tcgetattr(STDIN_FILENO, &old_mode) == 0) {
        termios silent = old_mode;
        silent.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        restore = tcsetattr(STDIN_FILENO, TCSAFLUSH, &silent) == 0;
    }
    const Status st = readLineFromStream(out);
    if (restore) tcsetattr(STDIN_FILENO, TCSAFLUSH, &old_mode);
    std::cerr << "\n";
    return st;
}

#endif

}  // namespace station
}  // namespace oi
