// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "opcua_security.h"

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

#include "config_files.h"
#include "file_write.h"
#include "station_log.h"
#include "time_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kFormat[] = "openinspect.opcua_clients";
constexpr std::chrono::seconds kLogInterval{10};  // 有人不停地换证书来连，也刷不满日志

std::string pathOf(const std::string& data_dir, const char* name) {
    return (fs::u8path(data_dir) / "opcua" / name).u8string();
}

Status writePrivate(const std::string& path, const std::string& text) {
    std::error_code ec;
    fs::create_directories(fs::u8path(path).parent_path(), ec);
    return replaceFileDurably(path, text, FileAccess::kPrivate);
}

}  // namespace

OpcUaSecurity::OpcUaSecurity(std::string data_dir,
                             std::function<std::chrono::system_clock::time_point()> clock)
    : data_dir_(std::move(data_dir)), clock_(std::move(clock)) {
    if (!data_dir_.empty() && tlsSupported()) load();
}

std::string OpcUaSecurity::now() const {
    return formatLocalTime(clock_ ? clock_() : std::chrono::system_clock::now());
}

void OpcUaSecurity::load() {
    ConfigText file;
    Status st = readConfigText(pathOf(data_dir_, "server.pem"), &file);
    if (st.ok()) {
        // 证书和私钥在一个文件里。私钥对不对，用的时候 OPC UA 库会查。
        CertificateInfo info;
        st = describeCertificate(file.bytes, &info);
        if (st.ok()) {
            server_ = {file.bytes, file.bytes};
            server_info_ = std::move(info);
        }
    }
    if (!st.ok() && st.code() != StatusCode::kNotFound)
        logError("[opcua] opcua/server.pem: " + st.message());

    st = readConfigText(pathOf(data_dir_, "clients.json"), &file);
    if (st.code() == StatusCode::kNotFound) return;
    const Json json = Json::parse(file.bytes, nullptr, false);
    if (st.ok() &&
        (!json.is_object() || json.value("format", Json()) != kFormat ||
         json.value("version", Json()) != 1 || !json.value("clients", Json()).is_array()))
        st = Status(StatusCode::kInvalidArgument, "not an " + std::string(kFormat) + " file");
    if (!st.ok()) {
        logError("[opcua] opcua/clients.json: " + st.message() + "; no client is trusted");
        return;
    }
    for (const auto& item : json["clients"]) {
        const Json pem = item.is_object() ? item.value("certificate", Json()) : Json();
        const Json time = item.is_object() ? item.value("time", Json()) : Json();
        Client client;
        if (!pem.is_string() || !time.is_string() ||
            !describeCertificate(pem.get<std::string>(), &client.certificate).ok()) {
            logError("[opcua] opcua/clients.json: skipped an entry that is damaged");
            continue;
        }
        client.time = time.get<std::string>();
        trusted_.push_back(std::move(client));
    }
}

// ---------------------------------------------------------------------------
// 服务器的证书
// ---------------------------------------------------------------------------

Status OpcUaSecurity::generate(const std::string& uri, CertificateAndKey* out) {
    CertificateRequest request;
    request.names = localHostNames();
    request.names.push_back("localhost");
    request.common_name = "OpenInspect";
    request.uri = uri;
    request.for_opcua = true;
    request.now = clock_ ? clock_() : std::chrono::system_clock::now();
    CertificateAndKey pem;
    CertificateInfo info;
    Status st = generateCertificate(request, &pem);
    if (st.ok()) st = describeCertificate(pem.certificate, &info);
    if (st.ok())
        st = writePrivate(pathOf(data_dir_, "server.pem"), pem.certificate + pem.private_key);
    if (!st.ok()) return st;
    server_ = pem;
    server_info_ = std::move(info);
    if (out != nullptr) *out = std::move(pem);
    return st;
}

Status OpcUaSecurity::serverCertificate(const std::string& uri, CertificateAndKey* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!server_info_ || server_info_->uri != uri) return generate(uri, out);
    *out = server_;
    return Status::Ok();
}

Status OpcUaSecurity::renew() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!server_info_) return Status(StatusCode::kNotFound, "there is no OPC UA certificate yet");
    const std::string uri = server_info_->uri;
    return generate(uri, nullptr);
}

std::optional<Json> OpcUaSecurity::certificateJson() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!server_info_) return std::nullopt;
    Json j = station::certificateJson(*server_info_);
    j["application_uri"] = server_info_->uri;
    return j;
}

// ---------------------------------------------------------------------------
// 客户端
// ---------------------------------------------------------------------------

std::vector<OpcUaSecurity::Client>::iterator OpcUaSecurity::find(std::vector<Client>* list,
                                                                 const std::string& sha256) {
    return std::find_if(list->begin(), list->end(),
                        [&](const Client& c) { return c.certificate.sha256 == sha256; });
}

bool OpcUaSecurity::admit(const unsigned char* data, std::size_t size) {
    Client client;
    if (!describeCertificate(pemFromDer(data, size), &client.certificate).ok()) return false;
    std::string log;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (find(&trusted_, client.certificate.sha256) != trusted_.end()) return true;
        const auto known = find(&rejected_, client.certificate.sha256);
        const auto time = std::chrono::steady_clock::now();
        if (known != rejected_.end()) {
            rejected_.erase(known);
        } else if (!last_log_ || time - *last_log_ >= kLogInterval) {
            last_log_ = time;
            log = "[opcua] refused a client whose certificate is not trusted: " +
                  client.certificate.subject + ", SHA-256 " + client.certificate.sha256;
        }
        client.time = now();
        rejected_.push_back(std::move(client));
        if (rejected_.size() > kMaxRejected) rejected_.erase(rejected_.begin());
    }
    if (!log.empty()) logError(log);
    return false;
}

Json OpcUaSecurity::clientJson(const Client& client) {
    Json j;
    j["certificate"] = station::certificateJson(client.certificate);
    j["application_uri"] = client.certificate.uri;
    j["time"] = client.time;
    return j;
}

Json OpcUaSecurity::clientsJson() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Json j;
    j["trusted"] = Json::array();
    j["rejected"] = Json::array();
    for (const auto& client : trusted_) j["trusted"].push_back(clientJson(client));
    // 最近来的在前面。
    for (auto it = rejected_.rbegin(); it != rejected_.rend(); ++it)
        j["rejected"].push_back(clientJson(*it));
    return j;
}

std::size_t OpcUaSecurity::rejectedCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return rejected_.size();
}

Status OpcUaSecurity::save(const std::vector<Client>& trusted) const {
    Json j;
    j["format"] = kFormat;
    j["version"] = 1;
    j["clients"] = Json::array();
    for (const auto& client : trusted) {
        Json item;
        item["certificate"] = client.certificate.pem;
        item["time"] = client.time;
        j["clients"].push_back(std::move(item));
    }
    return writePrivate(pathOf(data_dir_, "clients.json"), configFileText(j));
}

// 拿着 mutex_ 调用。先存下来，存成了才算。
Status OpcUaSecurity::trust(Client client, Json* out) {
    const std::string sha256 = client.certificate.sha256;
    auto known = find(&trusted_, sha256);
    if (known == trusted_.end()) {
        if (trusted_.size() >= kMaxTrusted) {
            return Status(StatusCode::kFailedPrecondition,
                          "at most " + std::to_string(kMaxTrusted) + " clients can be trusted");
        }
        client.time = now();
        std::vector<Client> next = trusted_;
        next.push_back(std::move(client));
        const Status st = save(next);
        if (!st.ok()) return st;
        trusted_ = std::move(next);
        known = trusted_.end() - 1;
    }
    *out = clientJson(*known);
    const auto refused = find(&rejected_, sha256);
    if (refused != rejected_.end()) rejected_.erase(refused);
    return Status::Ok();
}

Status OpcUaSecurity::trustRejected(const std::string& sha256, Json* client) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto refused = find(&rejected_, sha256);
    if (refused == rejected_.end())
        return Status(StatusCode::kNotFound, "no client with this certificate was refused");
    return trust(*refused, client);
}

Status OpcUaSecurity::trustCertificate(const std::string& pem, Json* client) {
    Client added;
    const Status st = describeCertificate(pem, &added.certificate);
    if (!st.ok()) return st;
    std::lock_guard<std::mutex> lock(mutex_);
    return trust(std::move(added), client);
}

Status OpcUaSecurity::forget(const std::string& sha256) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Client> next = trusted_;
    const auto known = find(&next, sha256);
    if (known == next.end())
        return Status(StatusCode::kNotFound, "no trusted client has this certificate");
    next.erase(known);
    const Status st = save(next);
    if (st.ok()) trusted_ = std::move(next);
    return st;
}

}  // namespace station
}  // namespace oi
