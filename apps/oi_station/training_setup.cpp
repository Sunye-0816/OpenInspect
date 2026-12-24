// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "training_setup.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h 要在前面
#include <aclapi.h>
#include <sddl.h>
#endif

#include "child_process.h"
#include "config_files.h"
#include "named_dirs.h"
#include "oi/net.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

#if defined(_WIN32)
constexpr char kUv[] = "uv.exe";
#else
constexpr char kUv[] = "uv";
#endif
constexpr char kManifest[] = "oi_tools/training_packages.json";
// 装的 PyTorch 是 CUDA 13.2 的（tools/update_training_packages.py）：要 580 以上的驱动，
// 编了 Turing（7.5）以后的型号。
constexpr int kMinDriver = 580;
constexpr double kMinComputeCapability = 7.5;
// 下载的安装包、解开以后的、留在缓存里的，一共大约是安装包的几倍。
constexpr std::uint64_t kDiskPerDownload = 4;
constexpr std::chrono::seconds kNvidiaSmiTimeout{15};
constexpr int kConnectTimeoutMs = 5000;

std::string trimmed(const std::string& s) {
    const auto space = [](unsigned char c) { return std::isspace(c) != 0; };
    const auto first = std::find_if_not(s.begin(), s.end(), space);
    const auto last = std::find_if_not(s.rbegin(), std::make_reverse_iterator(first), space).base();
    return std::string(first, last);
}

std::string nvidiaSmi() {
#if defined(_WIN32)
    wchar_t dir[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return "";
    return (fs::path(dir) / "nvidia-smi.exe").u8string();
#else
    return "/usr/bin/nvidia-smi";
#endif
}

// 运行 nvidia-smi，返回它输出的各行；失败时为空。
std::vector<std::string> queryGpus(const std::string& fields, const std::string& work_dir) {
    auto lines = std::make_shared<std::vector<std::string>>();
    ChildOptions options;
    options.program = nvidiaSmi();
    options.args = {"--query-gpu=" + fields, "--format=csv,noheader"};
    options.work_dir = work_dir;
    options.log_path = (fs::u8path(work_dir) / ".nvidia-smi.log").u8string();
    options.on_line = [lines](const std::string& line) { lines->push_back(line); };
    std::unique_ptr<ChildProcess> child;
    const std::string log = options.log_path;
    if (!ChildProcess::start(std::move(options), &child).ok()) return {};
    // 驱动坏了时它会一直不返回。
    auto exited = std::async(std::launch::async, [&child] { return child->wait(); });
    if (exited.wait_for(kNvidiaSmiTimeout) != std::future_status::ready) child->kill();
    const ChildResult result = exited.get();
    std::error_code ec;
    fs::remove(fs::u8path(log), ec);
    return result.exit_code == 0 && !result.killed ? *lines : std::vector<std::string>();
}

Status connectSite(const std::string& host, const std::string& proxy) {
    TcpConnection connection;
    if (proxy.empty()) return connection.connect(host, 443, kConnectTimeoutMs);
    std::string proxy_host;
    std::uint16_t port = 0;
    if (!parseProxy(proxy, &proxy_host, &port)) {
        return Status(StatusCode::kInvalidArgument, "the proxy must be http://<host>:<port>");
    }
    Status st = connection.connect(proxy_host, port, kConnectTimeoutMs);
    if (!st.ok()) return st;
    const std::string request =
        "CONNECT " + host + ":443 HTTP/1.1\r\nHost: " + host + ":443\r\n\r\n";
    st = connection.sendAll(request.data(), request.size(), kConnectTimeoutMs);
    std::string answer(12, '\0');  // “HTTP/1.1 200”
    if (st.ok()) st = connection.receiveExact(&answer[0], answer.size(), kConnectTimeoutMs);
    if (st.ok() && answer.substr(8) != " 200") {
        return Status(StatusCode::kUnavailable, "the proxy refused to connect to " + host);
    }
    return st;
}

Status badDir(const std::string& why) {
    return Status(StatusCode::kInvalidArgument, "the training directory " + why);
}

#if defined(_WIN32)
Status lastError(const std::string& what) {
    return Status(
        StatusCode::kInternal,
        what + ": " +
            std::error_code(static_cast<int>(GetLastError()), std::system_category()).message());
}

// 运行服务的账号的 SID。
Status processSid(std::wstring* out) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return lastError("cannot read the service account");
    }
    std::unique_ptr<void, decltype(&CloseHandle)> token_owner(token, &CloseHandle);
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> buffer(size);
    LPWSTR text = nullptr;
    if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size) ||
        !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &text)) {
        return lastError("cannot read the service account");
    }
    *out = text;
    LocalFree(text);
    return Status::Ok();
}
#endif

}  // namespace

Status loadTrainingTools(const std::string& dir, TrainingTools* out) {
    ConfigText text;
    const fs::path root = fs::u8path(dir);
    const Status st = readConfigText((root / fs::u8path(kManifest)).u8string(), &text);
    if (!st.ok()) return st;
    const Json manifest = Json::parse(text.bytes, nullptr, false);
    const auto invalid = [&text] {
        return Status(StatusCode::kInvalidArgument, text.path + " is not a valid package list");
    };
    if (!manifest.is_object() || !manifest.contains("version") ||
        !manifest["version"].is_string() || !manifest.contains("python") ||
        !manifest["python"].is_string() || !manifest.contains("packages") ||
        !manifest["packages"].is_array()) {
        return invalid();
    }
    TrainingTools tools;
    tools.dir = root.u8string();
    tools.packages = manifest["version"].get<std::string>();
    tools.python = manifest["python"].get<std::string>();
    for (const auto& package : manifest["packages"]) {
        if (!package.is_object() || !package.contains("size") ||
            !package["size"].is_number_unsigned()) {
            return invalid();
        }
        const std::uint64_t bytes = package["size"].get<std::uint64_t>() * kDiskPerDownload;
        const std::string device = package.contains("device") && package["device"].is_string()
                                       ? package["device"].get<std::string>()
                                       : "";
        if (device != "cuda") tools.cpu_bytes += bytes;
        if (device != "cpu") tools.cuda_bytes += bytes;
    }
    std::error_code ec;
    if (fs::is_regular_file(root / kUv, ec)) tools.uv = (root / kUv).u8string();
    *out = std::move(tools);
    return Status::Ok();
}

bool parseGpuLine(const std::string& line, GpuInfo* out) {
    std::vector<std::string> fields;
    std::size_t begin = 0;
    for (std::size_t comma = 0; comma != std::string::npos; begin = comma + 1) {
        comma = line.find(',', begin);
        fields.push_back(trimmed(line.substr(begin, comma - begin)));
    }
    if (fields.size() < 2 || fields[0].empty() || fields[1].empty() ||
        std::isdigit(static_cast<unsigned char>(fields[1][0])) == 0) {
        return false;
    }
    *out = GpuInfo();
    out->name = fields[0];
    out->driver = fields[1];
    if (fields.size() > 2) out->compute = std::atof(fields[2].c_str());
    if (std::atoi(fields[1].c_str()) < kMinDriver) {
        out->problem = "driver_too_old";
    } else if (fields.size() > 2 && out->compute < kMinComputeCapability) {
        out->problem = "not_supported";
    }
    return true;
}

std::vector<GpuInfo> findNvidiaGpus(const std::string& work_dir) {
    std::error_code ec;
    if (!fs::exists(fs::u8path(nvidiaSmi()), ec)) return {};
    std::vector<std::string> lines = queryGpus("name,driver_version,compute_cap", work_dir);
    if (lines.empty())
        lines = queryGpus("name,driver_version", work_dir);  // 旧驱动没有 compute_cap
    std::vector<GpuInfo> gpus;
    for (const auto& line : lines) {
        GpuInfo gpu;
        if (parseGpuLine(line, &gpu)) gpus.push_back(std::move(gpu));
    }
    return gpus;
}

bool parseProxy(const std::string& proxy, std::string* host, std::uint16_t* port) {
    const std::string scheme = "http://";
    if (proxy.compare(0, scheme.size(), scheme) != 0) return false;
    std::string rest = proxy.substr(scheme.size());
    if (!rest.empty() && rest.back() == '/') rest.pop_back();
    const std::size_t colon = rest.rfind(':');
    if (colon == std::string::npos || colon == 0) return false;
    const std::string digits = rest.substr(colon + 1);
    *host = rest.substr(0, colon);
    const bool host_ok = std::all_of(host->begin(), host->end(), [](unsigned char c) {
        return c < 0x80 && (std::isalnum(c) != 0 || c == '.' || c == '-' || c == '_');
    });
    const bool port_ok =
        !digits.empty() && digits.size() <= 5 &&
        std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!host_ok || !port_ok) return false;
    const int value = std::stoi(digits);
    if (value < 1 || value > 65535) return false;
    *port = static_cast<std::uint16_t>(value);
    return true;
}

Status checkDownloadSites(const std::string& source, const std::string& proxy) {
    // 和 python/oi_tools/training_env.py 的 SOURCES 一致，另加 Python 的下载地址。
    const std::vector<std::string> hosts =
        source == "china" ? std::vector<std::string>{"mirrors.aliyun.com", "registry.npmmirror.com"}
                          : std::vector<std::string>{"files.pythonhosted.org",
                                                     "download.pytorch.org", "github.com"};
    for (const auto& host : hosts) {
        const Status st = connectSite(host, proxy);
        if (!st.ok()) return st;
    }
    return Status::Ok();
}

Status checkTrainingDir(const std::string& dir) {
    const fs::path path = fs::u8path(dir).lexically_normal();
    if (!path.is_absolute()) return badDir("must be an absolute path");
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (exists && !fs::is_directory(path, ec)) return badDir("is a file");
    if (exists && !fs::is_empty(path, ec)) return badDir("must be new or empty");
#if defined(_WIN32)
    if (path.parent_path() != path.root_path() || path.filename().empty() ||
        path.root_name().native().size() != 2) {
        return badDir("must be directly under the root of a local drive, like D:\\Training");
    }
    const std::wstring root = path.root_path().wstring();
    DWORD flags = 0;
    if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED ||
        !GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, &flags, nullptr, 0) ||
        (flags & FILE_PERSISTENT_ACLS) == 0) {
        return badDir("must be on a local NTFS drive");
    }
#endif
    return Status::Ok();
}

Status createProtectedDir(const std::string& dir) {
    const fs::path path = fs::u8path(dir).lexically_normal();
    std::error_code ec;
    // 空目录可能是别人建的，建它的人改得了权限，所以重新建。
    if (fs::exists(path, ec)) fs::remove(path, ec);
    if (ec)
        return Status(StatusCode::kInvalidArgument, "cannot replace " + dir + ": " + ec.message());
#if defined(_WIN32)
    std::wstring sid;
    const Status st = processSid(&sid);
    if (!st.ok()) return st;
    // 系统、管理员、运行服务的账号全部权限，别的用户只读；不继承上一级的。
    const std::wstring sddl =
        L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + sid + L")(A;OICI;FRFX;;;BU)";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                              &descriptor, nullptr)) {
        return lastError("cannot build the permissions of " + dir);
    }
    std::unique_ptr<void, decltype(&LocalFree)> descriptor_owner(descriptor, &LocalFree);
    SECURITY_ATTRIBUTES attributes = {};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    if (!CreateDirectoryW(path.c_str(), &attributes)) return lastError("cannot create " + dir);
#else
    fs::create_directories(path, ec);
    if (ec)
        return Status(StatusCode::kInvalidArgument, "cannot create " + dir + ": " + ec.message());
    fs::permissions(path, fs::perms::group_write | fs::perms::others_write,
                    fs::perm_options::remove, ec);
#endif
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
