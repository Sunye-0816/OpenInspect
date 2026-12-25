// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 对接的配置文件 integration.json，放在数据目录里，服务启动时读，也可以从接口改（3.16）。
// 写法见 docs/io-opcua.md、docs/io-mes-http.md、docs/io-plc-trigger.md。
// 里面有 MES 的口令，所以错误信息只写键名和位置，不带文件里的值；请求头的值也不从接口给出去。
#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

// 把每件结果推给 MES。
struct MesConfig {
    bool tls = false;  // https://
    std::string host;  // 主机名或 IP，IPv6 不带方括号
    int port = 80;
    std::string target;       // 请求行里的路径和查询参数，至少是 "/"
    std::string display_url;  // 给人看的地址，不带查询参数（里面可能有口令）
    std::vector<std::pair<std::string, std::string>> headers;
    std::chrono::milliseconds timeout{5000};
    // tls 时只认的证书（PEM）。为空时按这台电脑系统里信任的机构检查。
    std::string certificate;
    // 2xx 的正文里 pointer（JSON Pointer）指的值等于 equals 才算收下。没配时只看状态码。
    struct Success {
        std::string pointer;
        Json equals;
    };
    std::optional<Success> success;
};

// mes.url 那样的地址，只填 *out 里和地址有关的几项。出错时返回 kInvalidArgument。
Status parseMesUrl(const std::string& url, MesConfig* out);

// OPC UA 服务器。
struct OpcUaConfig {
    enum class Anonymous { kNone, kRead, kWrite };
    // 不加密；加密不加密都能连；只有加密的能连。
    enum class Security { kNone, kOptional, kRequired };

    std::string listen = "127.0.0.1";  // 监听的地址，0.0.0.0 是全部网卡
    int port = 4840;
    // 不登录的客户端能做什么：不让连、只能读、还能写工件编号。
    Anonymous anonymous = Anonymous::kRead;
    int max_measurements = 32;  // 测量值数组的长度
    Security security = Security::kNone;
    // 加密的客户端用什么证书都让连。false 时要管理员信任过它的证书。
    bool trust_any_client = false;
};

// 用 Modbus TCP 从 PLC 收拍照信号。寄存器都是保持寄存器，地址从 0 数。
struct PlcConfig {
    std::string host;
    int port = 502;
    int unit_id = 1;
    int command_address = 0;            // PLC 写的触发号，一个工位一个
    int status_address = 0;             // 写回去的一块：心跳，然后每个工位 4 个
    std::vector<std::string> stations;  // 1~30 个，顺序就是寄存器的顺序
    std::chrono::milliseconds poll{20};
    std::chrono::milliseconds timeout{1000};
};

bool operator==(const MesConfig& a, const MesConfig& b);
bool operator==(const OpcUaConfig& a, const OpcUaConfig& b);
bool operator==(const PlcConfig& a, const PlcConfig& b);
inline bool operator!=(const MesConfig& a, const MesConfig& b) { return !(a == b); }
inline bool operator!=(const OpcUaConfig& a, const OpcUaConfig& b) { return !(a == b); }
inline bool operator!=(const PlcConfig& a, const PlcConfig& b) { return !(a == b); }

struct IntegrationConfig {
    std::string device;  // 这台设备的名字，写进每条消息
    // 没写，或者写了 "enabled": false 时为空。
    std::optional<OpcUaConfig> opcua;
    std::optional<MesConfig> mes;
    std::optional<PlcConfig> plc;
};

// 出错时返回 kInvalidArgument，*out 不变。未知的键算写错。
Status parseIntegrationConfig(const std::string& json_text, IntegrationConfig* out);

// 请求头的值都换成 null，给接口用。content 是检查通过的文件内容。
void hideHeaderValues(Json* content);

// 把 *content 里为 null 的请求头的值换成 saved（磁盘上的内容）里同名的。saved 里没有时返回
// kInvalidArgument。
Status fillHeaderValues(const Json& saved, Json* content);

// 配置文件的路径（UTF-8）。
std::string integrationConfigPath(const std::string& data_dir);

// 读 <data_dir>/integration.json。没有这个文件返回 Ok，*out 是空的配置（什么都不开）。
Status loadIntegrationConfig(const std::string& data_dir, IntegrationConfig* out);

}  // namespace station
}  // namespace oi
