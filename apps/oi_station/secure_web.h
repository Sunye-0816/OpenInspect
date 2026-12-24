// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 网页和接口的加密（docs/api/service-api.md 3.29）：在另一个端口上收 https://，和 http://
// 用同样的处理函数。 设置存在数据目录的 https.json，证书和私钥在
// https/server.pem。开关、换端口、换证书都不用重启服务。 不带 OpenSSL 的版本里什么都不开，toJson()
// 的 supported 为 false。
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "api_json.h"
#include "oi/status.h"
#include "tls_certificate.h"

namespace httplib {
class Server;
}

namespace oi {
namespace station {

constexpr int kDefaultHttpsPort = 8643;

// https.json。
struct HttpsConfig {
    bool enabled = false;
    int port = kDefaultHttpsPort;
    // true：别的电脑只能用 https://（"http": "redirect"）。
    bool https_only = false;
};
// 出错时返回 kInvalidArgument，*out 不变。
Status parseHttpsConfig(const Json& json, HttpsConfig* out);
// https.json 的内容，去掉 format 和 version 就是 PUT 的正文。
Json httpsConfigJson(const HttpsConfig& config);

struct SecureWebOptions {
    std::string data_dir;                  // UTF-8 路径，空表示没有，什么都不开
    std::vector<std::string> extra_names;  // 证书里默认也写上的主机名（--allow-host）
    // 给新建的服务器挂上路由、检查和各种上限。
    std::function<void(httplib::Server&)> configure;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
    std::chrono::milliseconds retry{5000};                         // 端口被占用时多久再试
};

class SecureWeb {
public:
    explicit SecureWeb(SecureWebOptions options);
    ~SecureWeb();  // 会先 stop()

    SecureWeb(const SecureWeb&) = delete;
    SecureWeb& operator=(const SecureWeb&) = delete;

    // 读设置和证书，按设置打开。文件坏了、端口被占用只是不开，原因在 toJson() 里。
    void start(const std::string& listen, int http_port);
    // 不再接受新连接，断开 WebSocket，等正在处理的请求做完。可以重复调用。
    void stop();

    // 别的电脑用 http:// 来的请求要不要拒绝、转到 https://。每个请求都查。
    bool httpsOnly() const { return https_only_; }
    int httpsPort() const { return https_port_; }

    // GET /api/v1/https 的正文。
    Json toJson() const;
    std::string configPath() const;  // 显示用的绝对路径
    // 现在用的证书，没有时为空。
    std::optional<CertificateInfo> certificate() const;

    // 换设置，存下来，马上按它开、关或者换端口；还没有证书时先生成一张。旧端口上正在处理的请求做完才断开，
    // 所以可以在它自己的请求里调用。*reason 见 3.29。
    Status apply(const HttpsConfig& next);
    // 换证书，存下来，新的连接马上用它。
    Status generate(std::vector<std::string> names, std::string* reason);
    Status setCertificate(const CertificateAndKey& pem, const char* source);

private:
    struct Identity;
    struct Listener;

    std::chrono::system_clock::time_point now() const;
    std::vector<std::string> suggestedNames() const;
    void loadFiles();
    // 按 config_ 开、关。拿着 edit_mutex_ 调用。
    void reconcile();
    void loop();

    const SecureWebOptions options_;
    std::string listen_;
    int http_port_ = 0;

    std::atomic<bool> https_only_{false};
    std::atomic<int> https_port_{kDefaultHttpsPort};

    std::mutex edit_mutex_;  // 一次只改一样，也保护 listener_ 的换
    // 下面几样在 mutex_ 里读写。
    mutable std::mutex mutex_;
    HttpsConfig config_;
    std::string config_error_;
    std::string certificate_error_;
    std::string listen_error_;
    std::shared_ptr<const Identity> identity_;
    std::unique_ptr<Listener> listener_;
    std::vector<std::unique_ptr<Listener>> retired_;  // 已经不收新连接，等请求做完
    std::condition_variable wake_;
    bool started_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

}  // namespace station
}  // namespace oi
