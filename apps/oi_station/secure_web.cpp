// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "secure_web.h"

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

#include "config_files.h"
#include "file_write.h"
#include "httplib.h"
#include "station_log.h"

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)
#include <openssl/ssl.h>

#include "openssl_handles.h"
#endif

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kFormat[] = "openinspect.https";
constexpr std::size_t kMaxNames = 50;
// server.pem 的第一行，写着证书是哪来的。PEM 允许块以外有别的文字，读的时候会跳过。
constexpr char kSourceLine[] = "OpenInspect certificate source: ";

fs::path configFile(const std::string& data_dir) { return fs::u8path(data_dir) / "https.json"; }
fs::path certificateFile(const std::string& data_dir) {
    return fs::u8path(data_dir) / "https" / "server.pem";
}

bool sameName(const std::string& a, const std::string& b) {
    const auto lower = [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [&](char x, char y) { return lower(x) == lower(y); });
}

void addName(std::vector<std::string>* names, const std::string& name) {
    const bool known = std::any_of(names->begin(), names->end(),
                                   [&name](const std::string& n) { return sameName(n, name); });
    if (!known) names->push_back(name);
}

Json textOrNull(const std::string& text) { return text.empty() ? Json(nullptr) : Json(text); }

}  // namespace

Status parseHttpsConfig(const Json& json, HttpsConfig* out) {
    const auto bad = [](const std::string& message) {
        return Status(StatusCode::kInvalidArgument, message);
    };
    if (!json.is_object()) return bad("the settings must be a JSON object");
    HttpsConfig config;
    const auto enabled = json.find("enabled");
    if (enabled == json.end() || !enabled->is_boolean())
        return bad("'enabled' must be true or false");
    config.enabled = enabled->get<bool>();
    const auto port = json.find("port");
    if (port == json.end() || !port->is_number_integer() || *port < 1 || *port > 65535)
        return bad("'port' must be 1..65535");
    config.port = port->get<int>();
    const auto http = json.find("http");
    if (http == json.end() || (*http != "allow" && *http != "redirect"))
        return bad("'http' must be \"allow\" or \"redirect\"");
    config.https_only = *http == "redirect";
    *out = config;
    return Status::Ok();
}

Json httpsConfigJson(const HttpsConfig& config) {
    Json j;
    j["format"] = kFormat;
    j["version"] = 1;
    j["enabled"] = config.enabled;
    j["port"] = config.port;
    j["http"] = config.https_only ? "redirect" : "allow";
    return j;
}

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)

struct SecureWeb::Identity {
    LoadedCertificate loaded;
    STACK_OF(X509) * chain = nullptr;  // 指着 loaded.chain，不拥有
    CertificateInfo info;
    std::string source;  // "generated" 或 "imported"

    Identity() = default;
    ~Identity() { sk_X509_free(chain); }
    Identity(const Identity&) = delete;
    Identity& operator=(const Identity&) = delete;

    // text 是 server.pem 的内容。
    static std::shared_ptr<const Identity> read(const std::string& text) {
        auto identity = std::make_shared<Identity>();
        if (!loadCertificate({text, text}, &identity->loaded) ||
            !describeCertificate(text, &identity->info).ok()) {
            return nullptr;
        }
        identity->chain = sk_X509_new_null();
        if (identity->chain == nullptr) return nullptr;
        for (const auto& c : identity->loaded.chain) {
            if (sk_X509_push(identity->chain, c.get()) <= 0) return nullptr;
        }
        const std::string generated = std::string(kSourceLine) + "generated";
        identity->source =
            text.compare(0, generated.size(), generated) == 0 ? "generated" : "imported";
        return identity;
    }
};

struct SecureWeb::Listener {
    std::unique_ptr<httplib::SSLServer> server;
    int port = 0;
    std::thread thread;
    std::atomic<bool> done{false};
};

#else

struct SecureWeb::Identity {
    CertificateInfo info;
    std::string source;
    static std::shared_ptr<const Identity> read(const std::string&) { return nullptr; }
};
struct SecureWeb::Listener {
    std::unique_ptr<httplib::Server> server;
    int port = 0;
    std::thread thread;
    std::atomic<bool> done{false};
};

#endif

SecureWeb::SecureWeb(SecureWebOptions options) : options_(std::move(options)) {}

SecureWeb::~SecureWeb() { stop(); }

std::chrono::system_clock::time_point SecureWeb::now() const {
    return options_.clock ? options_.clock() : std::chrono::system_clock::now();
}

std::string SecureWeb::configPath() const {
    return displayPath(configFile(options_.data_dir).u8string());
}

std::vector<std::string> SecureWeb::suggestedNames() const {
    std::vector<std::string> names = localHostNames();
    for (const auto& name : options_.extra_names) {
        if (isCertificateName(name)) addName(&names, name);
    }
    return names;
}

void SecureWeb::loadFiles() {
    ConfigText file;
    Status st = readConfigText(configFile(options_.data_dir).u8string(), &file);
    if (st.code() != StatusCode::kNotFound) {
        const Json json = Json::parse(file.bytes, nullptr, false);
        if (st.ok() && (!json.is_object() || json.value("format", Json()) != kFormat ||
                        json.value("version", Json()) != 1))
            st = Status(StatusCode::kInvalidArgument, "not an " + std::string(kFormat) + " file");
        if (st.ok()) st = parseHttpsConfig(json, &config_);
        if (!st.ok()) config_error_ = "https.json: " + st.message();
    }
    // 读不出来时不知道原来是不是只收加密的，按是处理：宁可别的电脑连不上，也不悄悄退回明文。
    https_only_ = !config_error_.empty() || (config_.enabled && config_.https_only);
    https_port_ = config_.port;
    if (config_.enabled && !tlsSupported())
        listen_error_ = "encryption is turned on, but this build has none";

    st = readConfigText(certificateFile(options_.data_dir).u8string(), &file);
    if (st.ok()) {
        identity_ = Identity::read(file.bytes);
        if (!identity_ && tlsSupported())
            st = Status(StatusCode::kInvalidArgument, "the certificate or its key is damaged");
    }
    if (!st.ok() && st.code() != StatusCode::kNotFound)
        certificate_error_ = "https/server.pem: " + st.message();
    for (const std::string& error : {config_error_, certificate_error_, listen_error_}) {
        if (!error.empty()) logError("[https] " + error);
    }
}

void SecureWeb::start(const std::string& listen, int http_port) {
    std::lock_guard<std::mutex> edit(edit_mutex_);
    if (started_) return;
    listen_ = listen;
    http_port_ = http_port;
    if (!options_.data_dir.empty()) loadFiles();
    if (!tlsSupported()) return;
    initTls();
    started_ = true;
    reconcile();
    thread_ = std::thread([this] { loop(); });
}

void SecureWeb::stop() {
    {
        std::lock_guard<std::mutex> edit(edit_mutex_);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_ || stopping_) return;
            stopping_ = true;
        }
        reconcile();
    }
    wake_.notify_all();
    thread_.join();
    // 以后没有人往里放了。
    for (auto& listener : retired_) listener->thread.join();
    retired_.clear();
}

void SecureWeb::loop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        // 换下来的还没做完时勤看着点。
        const auto wait = retired_.empty()
                              ? options_.retry
                              : std::min(options_.retry, std::chrono::milliseconds(200));
        wake_.wait_for(lock, wait);
        if (stopping_) break;
        std::vector<std::unique_ptr<Listener>> finished;
        for (auto it = retired_.begin(); it != retired_.end();) {
            if ((*it)->done) {
                finished.push_back(std::move(*it));
                it = retired_.erase(it);
            } else {
                ++it;
            }
        }
        lock.unlock();
        for (auto& listener : finished) listener->thread.join();
        finished.clear();
        {
            std::lock_guard<std::mutex> edit(edit_mutex_);
            reconcile();
        }
        lock.lock();
    }
}

void SecureWeb::reconcile() {
#if defined(CPPHTTPLIB_OPENSSL_SUPPORT)
    std::unique_lock<std::mutex> lock(mutex_);
    const bool want =
        !stopping_ && config_.enabled && config_error_.empty() && identity_ != nullptr;
    const int port = config_.port;
    if (listener_ && (!want || listener_->port != port || listener_->done)) {
        // 只关掉监听：正在处理的请求（可能就是改设置的这一个）照样做完，WebSocket 用 1001 断开。
        listener_->server->stop();
        retired_.push_back(std::move(listener_));
        logInfo("[https] stopped");
        wake_.notify_all();
    }
    if (!want) listen_error_.clear();
    if (!want || listener_) return;
    const std::string old_error = listen_error_;
    lock.unlock();

    auto next = std::make_unique<Listener>();
    next->port = port;
    next->server = std::make_unique<httplib::SSLServer>([this](httplib::tls::ctx_t ctx) {
        // 每次握手都来拿现在的证书，换证书时不用动这个对象。
        const auto give = [](SSL* ssl, void* self) -> int {
            const auto* web = static_cast<SecureWeb*>(self);
            std::shared_ptr<const Identity> identity;
            {
                std::lock_guard<std::mutex> guard(web->mutex_);
                identity = web->identity_;
            }
            return identity != nullptr &&
                   SSL_use_cert_and_key(ssl, identity->loaded.certificate.get(),
                                        identity->loaded.key.get(), identity->chain, 1) == 1;
        };
        SSL_CTX_set_cert_cb(static_cast<SSL_CTX*>(ctx), give, this);
        return true;
    });
    options_.configure(*next->server);
    const std::string where = listen_ + " port " + std::to_string(port);
    std::string error;
    if (next->server->is_valid() && next->server->bind_to_port(listen_, port)) {
        Listener* raw = next.get();
        next->thread = std::thread([raw] {
            raw->server->listen_after_bind();
            raw->done = true;
        });
        next->server->wait_until_ready();
        logInfo("[https] listening on " + where);
    } else {
        error = "cannot listen on " + where + " (address not available or port in use)";
        next.reset();
        if (error != old_error) logError("[https] " + error);
    }
    lock.lock();
    listen_error_ = error;
    listener_ = std::move(next);
#endif
}

Json SecureWeb::toJson() const {
    const std::vector<std::string> names = suggestedNames();
    std::lock_guard<std::mutex> lock(mutex_);
    std::string error = config_error_;
    if (error.empty() && config_.enabled) {
        error = certificate_error_;
        if (error.empty() && !identity_ && tlsSupported()) error = "https/server.pem is missing";
    }
    if (error.empty()) error = listen_error_;
    Json j;
    j["supported"] = tlsSupported();
    j["enabled"] = config_.enabled;
    j["port"] = config_.port;
    j["http"] = config_.https_only ? "redirect" : "allow";
    j["listen"] = listen_;
    j["running"] = listener_ != nullptr && !listener_->done;
    j["error"] = textOrNull(error);
    j["certificate"] = nullptr;
    if (identity_) {
        Json certificate;
        certificate["source"] = identity_->source;
        certificate.update(certificateJson(identity_->info));
        j["certificate"] = std::move(certificate);
    }
    j["suggested_names"] = names;
    return j;
}

std::optional<CertificateInfo> SecureWeb::certificate() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!identity_) return std::nullopt;
    return identity_->info;
}

Status SecureWeb::apply(const HttpsConfig& next) {
    if (next.port == http_port_) {
        return Status(StatusCode::kInvalidArgument, "'port' is already used for http://");
    }
    bool need_certificate = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        need_certificate = next.enabled && !identity_ && certificate_error_.empty();
    }
    if (need_certificate) {
        std::string reason;
        std::vector<std::string> names = suggestedNames();
        if (names.empty()) names.push_back("localhost");
        const Status st = generate(std::move(names), &reason);
        if (!st.ok()) return st;
    }
    std::lock_guard<std::mutex> edit(edit_mutex_);
    const Status st =
        replaceFileDurably(configFile(options_.data_dir).u8string(),
                           configFileText(httpsConfigJson(next)), FileAccess::kPrivate);
    if (!st.ok()) return st;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = next;
        config_error_.clear();
    }
    https_port_ = next.port;
    https_only_ = next.enabled && next.https_only;
    reconcile();
    return Status::Ok();
}

Status SecureWeb::generate(std::vector<std::string> names, std::string* reason) {
    *reason = "bad_names";
    if (names.empty() || names.size() > kMaxNames) {
        return Status(StatusCode::kInvalidArgument,
                      "give 1 to " + std::to_string(kMaxNames) + " names");
    }
    CertificateRequest request;
    for (const auto& name : names) {
        if (!isCertificateName(name)) {
            return Status(StatusCode::kInvalidArgument,
                          "not a host name or IP address: '" + name + "'");
        }
        addName(&request.names, name);
    }
    for (const char* name : {"localhost", "127.0.0.1", "::1"}) addName(&request.names, name);
    reason->clear();
    request.common_name = request.names.front();
    request.now = now();
    CertificateAndKey pem;
    const Status st = generateCertificate(request, &pem);
    return st.ok() ? setCertificate(pem, "generated") : st;
}

Status SecureWeb::setCertificate(const CertificateAndKey& pem, const char* source) {
    const std::string text =
        std::string(kSourceLine) + source + "\n" + pem.certificate + pem.private_key;
    std::shared_ptr<const Identity> identity = Identity::read(text);
    if (!identity) return Status(StatusCode::kInternal, "cannot use the new certificate");
    std::lock_guard<std::mutex> edit(edit_mutex_);
    const fs::path path = certificateFile(options_.data_dir);
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const Status st = replaceFileDurably(path.u8string(), text, FileAccess::kPrivate);
    if (!st.ok()) return st;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        identity_ = std::move(identity);
        certificate_error_.clear();
    }
    reconcile();
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
