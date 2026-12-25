// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "opcua_server.h"

#include <httplib.h>
#include <open62541.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "oi/net.h"
#include "output_json.h"
#include "part_ids.h"
#include "plc_link.h"
#include "station_log.h"

namespace oi {
namespace station {
namespace {

constexpr const char* kNamespace = "urn:openinspect:station";
constexpr const char* kRoot = "OpenInspect";
constexpr double kTickMs = 10.0;               // 多久把队列里的结果写进变量
constexpr std::size_t kMaxQueued = 4096;       // 满了丢最早的
constexpr std::uint32_t kMaxQueueSize = 1000;  // 客户端订阅一个变量最多攒几个
constexpr std::uint32_t kMaxMessageBytes = 4 * 1024 * 1024;

// 一件的结果。只拿要用的，不留着图和别的输出。
struct Piece {
    cli::CycleResult cycle;
    std::vector<Measurement> measurements;
    std::vector<Json> cameras;  // 几台相机的工位：各项是哪台相机的（outputInput）；一台时为空
    Json texts = Json::array();  // textJson
};

struct Event {
    enum class Kind { kRunState, kStationState, kPiece, kTrigger } kind = Kind::kRunState;
    RunState run_state = RunState::kStopped;
    std::string station;  // kStationState
    std::string text;     // kStationState：工位的状态
    Piece piece;
    cli::TriggerEvent trigger;
    std::chrono::system_clock::time_point time;
};

struct Counters {
    std::uint32_t total = 0;
    std::uint32_t pass = 0;
    std::uint32_t fail = 0;
    std::uint32_t none = 0;
    std::uint32_t error = 0;

    void add(cli::CycleOutcome outcome) {
        ++total;
        switch (outcome) {
            case cli::CycleOutcome::kPass:
                ++pass;
                break;
            case cli::CycleOutcome::kFail:
                ++fail;
                break;
            case cli::CycleOutcome::kNone:
                ++none;
                break;
            case cli::CycleOutcome::kError:
                ++error;
                break;
        }
    }
};

struct Station {
    std::string id;
    std::string state = "stopped";
    std::uint32_t sequence = 0;  // 服务启动以来第几件，0 表示还没有
    Counters counters;           // 这次运行的
    std::uint64_t counted = 0;  // 打开时计数里已经有这次运行的前几件，它们还可能在队列里
    std::optional<Piece> last;
    std::chrono::system_clock::time_point last_time;

    // 拍照信号。只有等信号拍照的工位有 can_shoot：现在能不能给信号。
    std::optional<bool> can_shoot;
    std::uint32_t number = 0;      // 客户端最近写的触发号
    std::uint64_t trigger_id = 0;  // 正在做的信号，0 表示没有
    std::uint32_t captured = 0;    // 图已经收到的触发号
    std::uint32_t done = 0;        // 做完的触发号
    PlcResult result = PlcResult::kNone;
};

UA_String view(const std::string& s) {
    UA_String out;
    out.length = s.size();
    out.data = reinterpret_cast<UA_Byte*>(const_cast<char*>(s.data()));
    return out;
}

std::string text(const UA_String& s) {
    return s.length == 0 ? std::string()
                         : std::string(reinterpret_cast<const char*>(s.data), s.length);
}

UA_DateTime uaTime(std::chrono::system_clock::time_point t) {
    const auto ns100 =
        std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count() / 100;
    return UA_DATETIME_UNIX_EPOCH + static_cast<UA_DateTime>(ns100);
}

// 工位文件夹的节点 ID，里面的节点接在它后面。工位 ID 里的 / 换掉，免得和别的节点撞上。
std::string stationNode(const std::string& station) {
    std::string out = "Stations/";
    for (const char c : station) {
        if (c == '/')
            out += "%2F";
        else if (c == '%')
            out += "%25";
        else
            out += c;
    }
    return out;
}

std::int32_t verdictNumber(Verdict v) {
    switch (v) {
        case Verdict::kPass:
            return 1;
        case Verdict::kFail:
            return 2;
        case Verdict::kUnknown:
            break;
    }
    return 0;
}

std::int32_t outcomeNumber(cli::CycleOutcome o) {
    switch (o) {
        case cli::CycleOutcome::kPass:
            return 1;
        case cli::CycleOutcome::kFail:
            return 2;
        case cli::CycleOutcome::kError:
            return 3;
        case cli::CycleOutcome::kNone:
            break;
    }
    return 0;
}

struct NodeIdLess {
    bool operator()(const UA_NodeId& a, const UA_NodeId& b) const {
        return UA_NodeId_order(&a, &b) == UA_ORDER_LESS;
    }
};

}  // namespace

struct OpcUaServer::Impl {
    explicit Impl(OpcUaServerOptions o) : options(std::move(o)) {
        const std::string& host = options.config.listen;
        endpoint = "opc.tcp://" + (host.find(':') == std::string::npos ? host : "[" + host + "]") +
                   ":" + std::to_string(options.config.port);
    }

    const OpcUaServerOptions options;
    std::string endpoint;

    mutable std::mutex mutex;  // 保护下面几项
    std::condition_variable changed;
    bool stopping = false;
    std::deque<Event> queue;
    std::string error;  // 没启动起来的原因
    std::string last_log;
    std::atomic<std::size_t> sessions{0};
    std::thread thread;

    // 下面的只在 OPC UA 的线程里用。
    UA_Server* server = nullptr;
    UA_UInt16 ns = 0;
    RunState run_state = RunState::kStopped;
    std::map<std::string, Station> stations;
    // 登录过的账号，按名字和密码的哈希。会话的上下文指向这里，没登录的是空指针，所以只加不删。
    std::map<std::pair<std::string, std::string>, UserAccount> logins;
    // 登录了的会话。库给的会话 ID 是 GUID，不占堆内存，可以直接复制。
    std::map<UA_NodeId, const UserAccount*, NodeIdLess> clients;
    decltype(UA_AccessControl::activateSession) activate = nullptr;  // 库自带的

    std::string applicationUri() const {
        return "urn:openinspect:" + httplib::encode_uri_component(options.device);
    }
    void push(Event event) {
        std::lock_guard<std::mutex> lock(mutex);
        if (queue.size() >= kMaxQueued) queue.pop_front();
        queue.push_back(std::move(event));
    }
    bool stopRequested() const {
        std::lock_guard<std::mutex> lock(mutex);
        return stopping;
    }

    void restore(const Json& run);
    void loop();
    bool open(std::string* problem);
    // 加上加密的连法。config 里已经有不加密的那一种。
    UA_StatusCode addEncryption(UA_ServerConfig* config, std::string* problem);
    void close();

    void dropRemovedAccounts();
    void drain();
    void apply(Event event);
    void syncStations();
    Station& station(const std::string& id);

    // 建节点。id 是命名空间里的字符串节点 ID。
    void addFolder(const std::string& parent, const std::string& id, const std::string& name);
    void addVariable(const std::string& parent, const std::string& id, const std::string& name,
                     const char* description, const UA_Variant& value);
    void addStation(Station* s);
    // 客户端能写的变量，值从 source 读、写给 source。
    void addWritable(Station* s, const char* name, const char* description, int type,
                     const UA_DataSource& source);
    void removeStation(const Station& s);

    // 写变量，time 是来源时间。
    void write(const std::string& id, const UA_Variant& value,
               std::chrono::system_clock::time_point time);
    void writeStatus(const Station& s, std::chrono::system_clock::time_point time);
    void writeResult(const Station& s);
    void writeTriggerState(const Station& s, std::chrono::system_clock::time_point time);
    void finishTrigger(Station* s, PlcResult result);
    UA_StatusCode shoot(Station* s, std::uint32_t number);
    // 工位的 Result 里的全部变量：变量名、说明、值。
    void forEachResult(const Station& s,
                       const std::function<void(const char*, const char*, const UA_Variant&)>& f);

    UA_NodeId node(const std::string& id) const {
        UA_NodeId out;
        UA_NodeId_init(&out);
        out.namespaceIndex = ns;
        out.identifierType = UA_NODEIDTYPE_STRING;
        out.identifier.string = view(id);
        return out;
    }

    // 给 OPC UA 库的回调。
    static void onLog(void* context, UA_LogLevel level, UA_LogCategory, const char* format,
                      va_list args);
    static void onTick(UA_Server*, void* data);
    static UA_StatusCode onClientCertificate(const UA_CertificateVerification* pki,
                                             const UA_ByteString* certificate);
    static UA_StatusCode onLogin(const UA_String* user, const UA_ByteString* password, size_t,
                                 const UA_UsernamePasswordLogin*, void** session, void* context);
    static UA_StatusCode onActivate(UA_Server* server, UA_AccessControl* control,
                                    const UA_EndpointDescription* endpoint,
                                    const UA_ByteString* certificate, const UA_NodeId* id,
                                    const UA_ExtensionObject* identity, void** session);
    static void onClose(UA_Server* server, UA_AccessControl*, const UA_NodeId* id, void*);
    static UA_Byte userAccess(UA_Server* server, UA_AccessControl*, const UA_NodeId*, void* session,
                              const UA_NodeId*, void*);
    static UA_StatusCode readPartId(UA_Server* server, const UA_NodeId*, void*, const UA_NodeId*,
                                    void* node, UA_Boolean, const UA_NumericRange* range,
                                    UA_DataValue* value);
    static UA_StatusCode writePartId(UA_Server* server, const UA_NodeId*, void*, const UA_NodeId*,
                                     void* node, const UA_NumericRange* range,
                                     const UA_DataValue* value);
    static UA_StatusCode readTrigger(UA_Server* server, const UA_NodeId*, void*, const UA_NodeId*,
                                     void* node, UA_Boolean, const UA_NumericRange* range,
                                     UA_DataValue* value);
    static UA_StatusCode writeTrigger(UA_Server* server, const UA_NodeId*, void*, const UA_NodeId*,
                                      void* node, const UA_NumericRange* range,
                                      const UA_DataValue* value);
    static Impl* from(UA_Server* server) {
        return static_cast<Impl*>(UA_Server_getConfig(server)->context);
    }
};

namespace {

template <typename T>
UA_Variant scalar(const T& value, int type) {
    UA_Variant v;
    UA_Variant_init(&v);
    UA_Variant_setScalar(&v, const_cast<T*>(&value), &UA_TYPES[type]);
    return v;
}

template <typename T>
UA_Variant array(const std::vector<T>& values, int type) {
    UA_Variant v;
    UA_Variant_init(&v);
    UA_Variant_setArray(&v, const_cast<T*>(values.data()), values.size(), &UA_TYPES[type]);
    return v;
}

}  // namespace

// 打开时的状态和计数，在线程启动以前调用。
void OpcUaServer::Impl::restore(const Json& run) {
    if (!run.is_object()) return;
    for (const RunState s :
         {RunState::kStopped, RunState::kStarting, RunState::kRunning, RunState::kStopping}) {
        if (run.at("state") == runStateName(s)) run_state = s;
    }
    for (const auto& item : run.at("stations")) {
        Station& s = station(item.at("id").get<std::string>());
        s.state = item.at("state").get<std::string>();
        const Json& can_shoot = item.at("trigger_ready");
        if (can_shoot.is_boolean()) s.can_shoot = can_shoot.get<bool>();
        const Json& total = item.at("total");
        if (!total.is_object()) continue;
        s.counted = total.at("cycles").get<std::uint64_t>();
        s.counters.total = total.at("cycles").get<std::uint32_t>();
        s.counters.pass = total.at("pass_count").get<std::uint32_t>();
        s.counters.fail = total.at("fail_count").get<std::uint32_t>();
        s.counters.none = total.at("none_count").get<std::uint32_t>();
        s.counters.error = total.at("error_count").get<std::uint32_t>();
    }
}

// ---------------------------------------------------------------------------
// 线程：启动不了就隔一会儿再试
// ---------------------------------------------------------------------------

void OpcUaServer::Impl::loop() {
    std::string logged;
    while (!stopRequested()) {
        std::string problem;
        if (open(&problem)) {
            logInfo("[opcua] listening on " + endpoint);
            logged.clear();
            {
                std::lock_guard<std::mutex> lock(mutex);
                error.clear();
            }
            while (!stopRequested()) UA_Server_run_iterate(server, true);  // onTick 让它及时返回
            close();
            return;
        }
        close();
        if (problem != logged) logError("[opcua] " + problem + ", trying again");
        logged = problem;
        std::unique_lock<std::mutex> lock(mutex);
        error = problem;
        changed.wait_for(lock, options.retry, [&] { return stopping; });
    }
}

bool OpcUaServer::Impl::open(std::string* problem) {
    const OpcUaConfig& c = options.config;
    {
        // 先自己占一下端口：下面打开了 tcpReuseAddr，别的程序也在监听同一个端口时库查不出来。
        TcpListener probe;
        const Status st = probe.listen(c.listen, static_cast<std::uint16_t>(c.port));
        if (!st.ok()) {
            *problem = "cannot listen on " + endpoint + ": " + st.message();
            return false;
        }
    }
    UA_ServerConfig config;
    std::memset(&config, 0, sizeof(config));
    // 日志对象由配置释放（UA_free），所以用 UA_malloc。
    auto* logger = static_cast<UA_Logger*>(UA_malloc(sizeof(UA_Logger)));
    if (logger == nullptr) {
        *problem = "out of memory";
        return false;
    }
    logger->log = &Impl::onLog;
    logger->context = this;
    logger->clear = [](UA_Logger* self) { UA_free(self); };
    config.logging = logger;
    UA_StatusCode code =
        UA_ServerConfig_setMinimal(&config, static_cast<UA_UInt16>(c.port), nullptr);
    if (code == UA_STATUSCODE_GOOD) {
        config.context = this;
        // 监听全部网卡时主机名留空，不然发给客户端的地址是连不上的 0.0.0.0。
        const bool any = c.listen == "0.0.0.0" || c.listen == "::";
        const std::string url = any ? "opc.tcp://:" + std::to_string(c.port) : endpoint;
        UA_String_clear(&config.serverUrls[0]);
        config.serverUrls[0] = UA_STRING_ALLOC(url.c_str());
#if defined(_WIN32)
        config.tcpReuseAddr = false;  // Windows 上打开它，别的程序就能抢同一个端口
#else
        config.tcpReuseAddr = true;  // 服务重启时，上次的连接还没完全关掉也能监听
#endif
        config.tcpMaxMsgSize = kMaxMessageBytes;
        config.publishingIntervalLimits.min = kTickMs;
        config.samplingIntervalLimits.min = kTickMs;
        config.queueSizeLimits.max = kMaxQueueSize;
        config.maxSubscriptions = 200;
        config.maxMonitoredItems = 20000;
        config.maxRetransmissionQueueSize = 1000;

        UA_ApplicationDescription& app = config.applicationDescription;
        UA_String_clear(&app.applicationUri);
        app.applicationUri = UA_STRING_ALLOC(applicationUri().c_str());
        UA_LocalizedText_clear(&app.applicationName);
        app.applicationName = UA_LOCALIZEDTEXT_ALLOC("", ("OpenInspect " + options.device).c_str());
        UA_BuildInfo_clear(&config.buildInfo);
        config.buildInfo.productUri = UA_STRING_ALLOC("urn:openinspect:oi_station");
        config.buildInfo.manufacturerName = UA_STRING_ALLOC("The OpenInspect Authors");
        config.buildInfo.productName = UA_STRING_ALLOC("OpenInspect oi_station");
        config.buildInfo.softwareVersion = UA_STRING_ALLOC(options.version.c_str());

        // 默认会收任何证书当登录身份，不加密时没法核对它是谁的，所以不许用证书登录。只去掉这一个函数：客户端照样
        // 可以在建会话时带上证书，那里要用另一个，不查空指针。
        config.sessionPKI.verifyCertificate = nullptr;
        // 没打开加密时，密码也是明文（docs/io-opcua.md
        // 的“安全”）。打开以后不加密的连接上也要把密码加密了发。
        config.allowNonePolicyPassword = c.security == OpcUaConfig::Security::kNone;
        if (c.security != OpcUaConfig::Security::kNone) code = addEncryption(&config, problem);
    }
    if (code == UA_STATUSCODE_GOOD) {
        // 库要求至少给一个账号才让用密码登录；有 onLogin 时不会去比它。
        UA_UsernamePasswordLogin unused{UA_STRING_NULL, UA_STRING_NULL};
        code = UA_AccessControl_defaultWithLoginCallback(
            &config, c.anonymous != OpcUaConfig::Anonymous::kNone, nullptr, 1, &unused,
            &Impl::onLogin, this);
        activate = config.accessControl.activateSession;
        config.accessControl.activateSession = &Impl::onActivate;
        config.accessControl.closeSession = &Impl::onClose;
        config.accessControl.getUserAccessLevel = &Impl::userAccess;
    }
    if (code == UA_STATUSCODE_GOOD) {
        server = UA_Server_newWithConfig(&config);
        if (server == nullptr) code = UA_STATUSCODE_BADOUTOFMEMORY;
    } else {
        UA_ServerConfig_clean(&config);
    }
    if (code == UA_STATUSCODE_GOOD) {
        ns = UA_Server_addNamespace(server, kNamespace);
        addFolder("", kRoot, kRoot);
        const UA_String device = view(options.device);
        const UA_String version = view(options.version);
        const std::string state = runStateName(run_state);
        const UA_String state_view = view(state);
        addVariable(kRoot, "Device", "Device", "设备名", scalar(device, UA_TYPES_STRING));
        addVariable(kRoot, "Version", "Version", "OpenInspect 的版本",
                    scalar(version, UA_TYPES_STRING));
        addVariable(kRoot, "RunState", "RunState",
                    "整个运行的状态：stopped、starting、running、stopping",
                    scalar(state_view, UA_TYPES_STRING));
        addFolder(kRoot, "Stations", "Stations");
        for (auto& item : stations) addStation(&item.second);
        syncStations();
        code = UA_Server_addRepeatedCallback(server, &Impl::onTick, this, kTickMs, nullptr);
    }
    if (code == UA_STATUSCODE_GOOD) code = UA_Server_run_startup(server);
    if (code == UA_STATUSCODE_GOOD) return true;
    std::lock_guard<std::mutex> lock(mutex);
    if (!problem->empty()) return false;
    *problem = "cannot start on " + endpoint + ": " + UA_StatusCode_name(code) +
               (last_log.empty() ? "" : " (" + last_log + ")");
    return false;
}

UA_StatusCode OpcUaServer::Impl::addEncryption(UA_ServerConfig* config, std::string* problem) {
#if defined(UA_ENABLE_ENCRYPTION_OPENSSL)
    CertificateAndKey pem;
    const Status st = options.security->serverCertificate(applicationUri(), &pem);
    if (!st.ok()) {
        *problem = "no certificate for encryption: " + st.message();
        return UA_STATUSCODE_BADCERTIFICATEINVALID;
    }
    const std::string der = derFromPem(pem.certificate);
    const UA_ByteString certificate = view(der);
    const UA_ByteString key = view(pem.private_key);
    UA_StatusCode code = UA_STATUSCODE_GOOD;
    for (const auto add : {&UA_ServerConfig_addSecurityPolicyBasic256Sha256,
                           &UA_ServerConfig_addSecurityPolicyAes128Sha256RsaOaep,
                           &UA_ServerConfig_addSecurityPolicyAes256Sha256RsaPss}) {
        if (code == UA_STATUSCODE_GOOD) code = add(config, &certificate, &key);
    }
    for (std::size_t i = 0; i < config->securityPoliciesSize; ++i) {
        const UA_String uri = config->securityPolicies[i].policyUri;
        if (UA_String_equal(&uri, &UA_SECURITY_POLICY_NONE_URI)) continue;
        for (const auto mode :
             {UA_MESSAGESECURITYMODE_SIGN, UA_MESSAGESECURITYMODE_SIGNANDENCRYPT}) {
            if (code == UA_STATUSCODE_GOOD) code = UA_ServerConfig_addEndpoint(config, uri, mode);
        }
    }
    if (code != UA_STATUSCODE_GOOD) return code;
    config->secureChannelPKI.context = this;
    config->secureChannelPKI.verifyCertificate = &Impl::onClientCertificate;
    if (options.config.security == OpcUaConfig::Security::kRequired) {
        // 不加密的只能问有哪些连法，所以连法里也不再写它。
        config->securityPolicyNoneDiscoveryOnly = true;
        UA_EndpointDescription* first = config->endpoints;  // setMinimal 加的那一种
        std::rotate(first, first + 1, first + config->endpointsSize);
        UA_EndpointDescription_clear(&first[--config->endpointsSize]);
    }
    return UA_STATUSCODE_GOOD;
#else
    (void)config;
    *problem = "this build has no encryption";
    return UA_STATUSCODE_BADNOTSUPPORTED;
#endif
}

UA_StatusCode OpcUaServer::Impl::onClientCertificate(const UA_CertificateVerification* pki,
                                                     const UA_ByteString* certificate) {
    const auto* self = static_cast<const Impl*>(pki->context);
    if (self->options.config.trust_any_client ||
        self->options.security->admit(certificate->data, certificate->length))
        return UA_STATUSCODE_GOOD;
    return UA_STATUSCODE_BADCERTIFICATEUNTRUSTED;
}

void OpcUaServer::Impl::close() {
    if (server == nullptr) return;
    UA_Server_run_shutdown(server);
    UA_Server_delete(server);
    server = nullptr;
    sessions = 0;
}

void OpcUaServer::Impl::onLog(void* context, UA_LogLevel level, UA_LogCategory category,
                              const char* format, va_list args) {
    // 某个客户端断线、发错东西也会报，网络扫描能刷满日志，所以只记库自己的错误，留着最后一条给
    // 启动失败时用。
    if (level < UA_LOGLEVEL_WARNING) return;
    const bool from_client = category == UA_LOGCATEGORY_NETWORK ||
                             category == UA_LOGCATEGORY_SECURECHANNEL ||
                             category == UA_LOGCATEGORY_SESSION;
    char buffer[512];
    const int size = std::vsnprintf(buffer, sizeof(buffer), format, args);
    if (size < 0) return;
    if (level >= UA_LOGLEVEL_ERROR && !from_client) logError(std::string("[opcua] ") + buffer);
    auto* self = static_cast<Impl*>(context);
    std::lock_guard<std::mutex> lock(self->mutex);
    self->last_log = buffer;
}

// ---------------------------------------------------------------------------
// 登录和权限
// ---------------------------------------------------------------------------

UA_StatusCode OpcUaServer::Impl::onLogin(const UA_String* user, const UA_ByteString* password,
                                         size_t, const UA_UsernamePasswordLogin*, void** session,
                                         void* context) {
    auto* self = static_cast<Impl*>(context);
    UserAccount account;
    if (!self->options.login(text(*user), text(*password), &account))
        return UA_STATUSCODE_BADUSERACCESSDENIED;
    *session = &(self->logins[{account.name, account.password_hash}] = account);
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode OpcUaServer::Impl::onActivate(UA_Server* server, UA_AccessControl* control,
                                            const UA_EndpointDescription* endpoint,
                                            const UA_ByteString* certificate, const UA_NodeId* id,
                                            const UA_ExtensionObject* identity, void** session) {
    Impl* self = from(server);
    const UA_StatusCode code =
        self->activate(server, control, endpoint, certificate, id, identity, session);
    if (code == UA_STATUSCODE_GOOD && *session != nullptr)
        self->clients[*id] = static_cast<const UserAccount*>(*session);
    return code;
}

void OpcUaServer::Impl::onClose(UA_Server* server, UA_AccessControl*, const UA_NodeId* id, void*) {
    from(server)->clients.erase(*id);
}

// 账号删了、改了密码的会话关掉，它的订阅也就没了。只靠 userAccess 不够：采样间隔为 0 的订阅
// 在写变量时采样，库这时候按服务器自己的权限读，不问 userAccess。
void OpcUaServer::Impl::dropRemovedAccounts() {
    std::vector<UA_NodeId> removed;
    for (const auto& client : clients) {
        if (!options.current_role(*client.second)) removed.push_back(client.first);
    }
    for (const auto& id : removed) UA_Server_closeSession(server, &id);
}

UA_Byte OpcUaServer::Impl::userAccess(UA_Server* server, UA_AccessControl*, const UA_NodeId*,
                                      void* session, const UA_NodeId*, void*) {
    const OpcUaServerOptions& options = from(server)->options;
    bool can_write = options.config.anonymous == OpcUaConfig::Anonymous::kWrite;
    if (session != nullptr) {
        const auto role = options.current_role(*static_cast<const UserAccount*>(session));
        if (!role) return 0;
        can_write = *role != Role::kViewer;
    }
    return can_write ? 0xFF : UA_ACCESSLEVELMASK_READ;
}

// ---------------------------------------------------------------------------
// 节点
// ---------------------------------------------------------------------------

void OpcUaServer::Impl::addFolder(const std::string& parent, const std::string& id,
                                  const std::string& name) {
    UA_ObjectAttributes attributes = UA_ObjectAttributes_default;
    attributes.displayName.text = view(name);
    UA_QualifiedName browse_name;
    browse_name.namespaceIndex = ns;
    browse_name.name = view(name);
    const UA_NodeId above =
        parent.empty() ? UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER) : node(parent);
    const UA_StatusCode code = UA_Server_addObjectNode(
        server, node(id), above, UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES), browse_name,
        UA_NODEID_NUMERIC(0, UA_NS0ID_FOLDERTYPE), attributes, nullptr, nullptr);
    if (code != UA_STATUSCODE_GOOD)
        logError("[opcua] cannot add node " + id + ": " + UA_StatusCode_name(code));
}

void OpcUaServer::Impl::addVariable(const std::string& parent, const std::string& id,
                                    const std::string& name, const char* description,
                                    const UA_Variant& value) {
    UA_VariableAttributes attributes = UA_VariableAttributes_default;
    attributes.displayName.text = view(name);
    attributes.description =
        UA_LOCALIZEDTEXT(const_cast<char*>("zh-CN"), const_cast<char*>(description));
    attributes.value = value;
    attributes.dataType = value.type->typeId;
    attributes.accessLevel = UA_ACCESSLEVELMASK_READ;
    UA_UInt32 length = static_cast<UA_UInt32>(value.arrayLength);
    if (!UA_Variant_isScalar(&value)) {
        attributes.valueRank = UA_VALUERANK_ONE_DIMENSION;
        attributes.arrayDimensions = &length;
        attributes.arrayDimensionsSize = 1;
    } else {
        attributes.valueRank = UA_VALUERANK_SCALAR;
    }
    UA_QualifiedName browse_name;
    browse_name.namespaceIndex = ns;
    browse_name.name = view(name);
    const UA_StatusCode code = UA_Server_addVariableNode(
        server, node(id), node(parent), UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT), browse_name,
        UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATAVARIABLETYPE), attributes, nullptr, nullptr);
    if (code != UA_STATUSCODE_GOOD)
        logError("[opcua] cannot add node " + id + ": " + UA_StatusCode_name(code));
}

void OpcUaServer::Impl::addStation(Station* s) {
    const std::string top = stationNode(s->id);
    const std::string counters = top + "/Counters";
    const std::string result = top + "/Result";
    const UA_String state = view(s->state);
    const UA_Boolean ready = false;
    const UA_UInt32 zero = 0;
    const UA_Int32 no_result = 0;
    addFolder("Stations", top, s->id);
    addVariable(top, top + "/State", "State",
                "工位的状态：stopped、waiting_camera、running、reconnecting",
                scalar(state, UA_TYPES_STRING));
    addVariable(top, top + "/Ready", "Ready",
                "可以触发拍照：正在运行，相机连着；等信号拍照的工位还要上一件做完了",
                scalar(ready, UA_TYPES_BOOLEAN));
    UA_DataSource part_id;
    part_id.read = &Impl::readPartId;
    part_id.write = &Impl::writePartId;
    addWritable(s, "NextPartId", "下一件的工件编号，触发拍照之前写，用过以后变空", UA_TYPES_STRING,
                part_id);
    UA_DataSource trigger;
    trigger.read = &Impl::readTrigger;
    trigger.write = &Impl::writeTrigger;
    addWritable(s, "Trigger", "触发号：写一个不是 0 的数就拍一张，只用于等信号拍照的工位",
                UA_TYPES_UINT32, trigger);
    addVariable(top, top + "/TriggerCaptured", "TriggerCaptured",
                "拍完的触发号：图已经收到，工件可以动了", scalar(zero, UA_TYPES_UINT32));
    addVariable(top, top + "/TriggerDone", "TriggerDone",
                "做完的触发号：等于写进去的触发号时，结果就是这一件的",
                scalar(zero, UA_TYPES_UINT32));
    addVariable(top, top + "/TriggerResult", "TriggerResult",
                "0 没有判定，1 OK，2 NG，3 流程出错，4 没拍，5 没拍（上一件还没做完），6 没收到图",
                scalar(no_result, UA_TYPES_INT32));
    addFolder(top, counters, "Counters");
    const std::pair<const char*, const char*> kCounters[] = {{"Total", "这次运行检测了几件"},
                                                             {"Pass", "合格的件数"},
                                                             {"Fail", "不合格的件数"},
                                                             {"None", "流程里没有判定的件数"},
                                                             {"Error", "流程出错的件数"}};
    for (const auto& item : kCounters)
        addVariable(counters, counters + "/" + item.first, item.first, item.second,
                    scalar(zero, UA_TYPES_UINT32));
    addFolder(top, result, "Result");
    forEachResult(*s, [&](const char* name, const char* description, const UA_Variant& value) {
        addVariable(result, result + "/" + name, name, description, value);
    });
    const auto now = std::chrono::system_clock::now();
    writeStatus(*s, now);
    writeTriggerState(*s, now);
}

void OpcUaServer::Impl::addWritable(Station* s, const char* name, const char* description, int type,
                                    const UA_DataSource& source) {
    const std::string folder = stationNode(s->id);
    const std::string id = folder + "/" + name;
    UA_VariableAttributes attributes = UA_VariableAttributes_default;
    attributes.displayName = UA_LOCALIZEDTEXT(const_cast<char*>(""), const_cast<char*>(name));
    attributes.description =
        UA_LOCALIZEDTEXT(const_cast<char*>("zh-CN"), const_cast<char*>(description));
    attributes.dataType = UA_TYPES[type].typeId;
    attributes.valueRank = UA_VALUERANK_SCALAR;
    // 有的客户端写值时带上状态和时间，不允许的话整个写都会失败。
    attributes.accessLevel = UA_ACCESSLEVELMASK_READ | UA_ACCESSLEVELMASK_WRITE |
                             UA_ACCESSLEVELMASK_STATUSWRITE | UA_ACCESSLEVELMASK_TIMESTAMPWRITE;
    const UA_StatusCode code = UA_Server_addDataSourceVariableNode(
        server, node(id), node(folder), UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT),
        UA_QUALIFIEDNAME(ns, const_cast<char*>(name)),
        UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATAVARIABLETYPE), attributes, source, s, nullptr);
    if (code != UA_STATUSCODE_GOOD)
        logError("[opcua] cannot add node " + id + ": " + UA_StatusCode_name(code));
}

UA_StatusCode OpcUaServer::Impl::readPartId(UA_Server* server, const UA_NodeId*, void*,
                                            const UA_NodeId*, void* node, UA_Boolean include_time,
                                            const UA_NumericRange* range, UA_DataValue* value) {
    if (range != nullptr) {
        value->hasStatus = true;
        value->status = UA_STATUSCODE_BADINDEXRANGEINVALID;
        return UA_STATUSCODE_GOOD;
    }
    const std::string part_id =
        from(server)->options.next_part_id(static_cast<const Station*>(node)->id);
    const UA_String s = view(part_id);
    const UA_StatusCode code =
        UA_Variant_setScalarCopy(&value->value, &s, &UA_TYPES[UA_TYPES_STRING]);
    if (code != UA_STATUSCODE_GOOD) return code;
    value->hasValue = true;
    value->hasSourceTimestamp = include_time;
    value->sourceTimestamp = UA_DateTime_now();
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode OpcUaServer::Impl::writePartId(UA_Server* server, const UA_NodeId*, void*,
                                             const UA_NodeId*, void* node,
                                             const UA_NumericRange* range,
                                             const UA_DataValue* value) {
    if (range != nullptr) return UA_STATUSCODE_BADINDEXRANGEINVALID;
    if (!value->hasValue || !UA_Variant_hasScalarType(&value->value, &UA_TYPES[UA_TYPES_STRING]))
        return UA_STATUSCODE_BADTYPEMISMATCH;
    const std::string part_id = text(*static_cast<const UA_String*>(value->value.data));
    if (!part_id.empty() && !PartIds::isValid(part_id)) return UA_STATUSCODE_BADOUTOFRANGE;
    from(server)->options.set_part_id(static_cast<const Station*>(node)->id, part_id);
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode OpcUaServer::Impl::readTrigger(UA_Server*, const UA_NodeId*, void*, const UA_NodeId*,
                                             void* node, UA_Boolean include_time,
                                             const UA_NumericRange* range, UA_DataValue* value) {
    if (range != nullptr) {
        value->hasStatus = true;
        value->status = UA_STATUSCODE_BADINDEXRANGEINVALID;
        return UA_STATUSCODE_GOOD;
    }
    const UA_StatusCode code = UA_Variant_setScalarCopy(
        &value->value, &static_cast<const Station*>(node)->number, &UA_TYPES[UA_TYPES_UINT32]);
    if (code != UA_STATUSCODE_GOOD) return code;
    value->hasValue = true;
    value->hasSourceTimestamp = include_time;
    value->sourceTimestamp = UA_DateTime_now();
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode OpcUaServer::Impl::writeTrigger(UA_Server* server, const UA_NodeId*, void*,
                                              const UA_NodeId*, void* node,
                                              const UA_NumericRange* range,
                                              const UA_DataValue* value) {
    if (range != nullptr) return UA_STATUSCODE_BADINDEXRANGEINVALID;
    if (!value->hasValue || !UA_Variant_hasScalarType(&value->value, &UA_TYPES[UA_TYPES_UINT32]))
        return UA_STATUSCODE_BADTYPEMISMATCH;
    return from(server)->shoot(static_cast<Station*>(node),
                               *static_cast<const UA_UInt32*>(value->value.data));
}

// 规则同 plc_link.h，只有两样不同：每写一次就是一个信号，不看数变没变；没拍时写请求也返回错误。
UA_StatusCode OpcUaServer::Impl::shoot(Station* s, std::uint32_t number) {
    const auto now = std::chrono::system_clock::now();
    if (number != 0 && number == s->number && s->trigger_id != 0) {
        // 客户端没等到应答又写了一遍：正在做的那一件照常答复，这一次不算。
        return UA_STATUSCODE_BADINVALIDSTATE;
    }
    s->number = number;
    s->trigger_id = 0;
    if (number == 0 || s->done == number) {
        s->captured = 0;
        s->done = 0;
        s->result = PlcResult::kNone;
    }
    UA_StatusCode code = UA_STATUSCODE_GOOD;
    if (number != 0) {
        const cli::TriggerReply reply = options.trigger(s->id, &s->trigger_id);
        if (reply == cli::TriggerReply::kAccepted) {
            s->can_shoot = false;  // 队列里的 kNotReady 过一会儿才处理，先写上
        } else {
            finishTrigger(
                s, reply == cli::TriggerReply::kBusy ? PlcResult::kBusy : PlcResult::kNotShot);
            code = UA_STATUSCODE_BADINVALIDSTATE;
        }
    }
    writeStatus(*s, now);
    writeTriggerState(*s, now);
    return code;
}

void OpcUaServer::Impl::finishTrigger(Station* s, PlcResult result) {
    s->trigger_id = 0;
    s->result = result;
    s->done = s->number;
}

void OpcUaServer::Impl::removeStation(const Station& s) {
    const std::string folder = stationNode(s.id);
    UA_Server_deleteNode(server, node(folder), true);  // 里面的节点一起删掉
}

// 节点和正在运行（或上次运行）的工位一致，留下来的工位节点不动，客户端的订阅不断。
void OpcUaServer::Impl::syncStations() {
    const std::vector<std::string> ids = options.stations();
    for (auto it = stations.begin(); it != stations.end();) {
        if (std::find(ids.begin(), ids.end(), it->first) != ids.end()) {
            ++it;
            continue;
        }
        if (server != nullptr) removeStation(it->second);
        it = stations.erase(it);
    }
    for (const auto& id : ids) station(id);
}

Station& OpcUaServer::Impl::station(const std::string& id) {
    const auto found = stations.find(id);
    if (found != stations.end()) return found->second;
    Station& s = stations[id];  // map 里的地址不会变，节点拿着它
    s.id = id;
    if (server != nullptr) addStation(&s);
    return s;
}

// ---------------------------------------------------------------------------
// 运行中的事写进变量
// ---------------------------------------------------------------------------

void OpcUaServer::Impl::onTick(UA_Server* server, void* data) {
    auto* self = static_cast<Impl*>(data);
    self->dropRemovedAccounts();  // 在写新结果之前
    self->drain();
    self->sessions = UA_Server_getStatistics(server).ss.currentSessionCount;
}

void OpcUaServer::Impl::drain() {
    std::deque<Event> events;
    {
        std::lock_guard<std::mutex> lock(mutex);
        events.swap(queue);
    }
    for (auto& event : events) apply(std::move(event));
}

void OpcUaServer::Impl::apply(Event event) {
    switch (event.kind) {
        case Event::Kind::kRunState: {
            run_state = event.run_state;
            const std::string name = runStateName(run_state);
            const UA_String value = view(name);
            write("RunState", scalar(value, UA_TYPES_STRING), event.time);
            if (run_state == RunState::kRunning) syncStations();
            for (auto& item : stations) {
                if (run_state == RunState::kStarting) {
                    item.second.counters = Counters();
                    item.second.counted = 0;
                    item.second.can_shoot.reset();  // 拍照方式可能改过
                }
                if (run_state == RunState::kStarting || run_state == RunState::kStopped)
                    item.second.state = "stopped";
                writeStatus(item.second, event.time);
            }
            break;
        }
        case Event::Kind::kStationState: {
            Station& s = station(event.station);
            s.state = event.text;
            writeStatus(s, event.time);
            break;
        }
        case Event::Kind::kPiece: {
            Station& s = station(event.piece.cycle.station_id);
            ++s.sequence;
            if (event.piece.cycle.seq > s.counted) s.counters.add(event.piece.cycle.outcome);
            // 别的地方（界面、Modbus TCP）给的信号，不关这几个变量的事。
            if (s.trigger_id != 0 && event.piece.cycle.trigger_id == s.trigger_id)
                finishTrigger(&s, plcResult(event.piece.cycle.outcome));
            s.last = std::move(event.piece);
            s.last_time = event.time;
            writeStatus(s, event.time);
            writeResult(s);
            writeTriggerState(s, event.time);
            break;
        }
        case Event::Kind::kTrigger: {
            const cli::TriggerEvent& t = event.trigger;
            Station& s = station(t.station_id);
            const bool mine = s.trigger_id != 0 && t.trigger_id == s.trigger_id;
            switch (t.kind) {
                case cli::TriggerEventKind::kReady:
                    s.can_shoot = true;
                    break;
                case cli::TriggerEventKind::kNotReady:
                    s.can_shoot = false;
                    break;
                case cli::TriggerEventKind::kCaptured:
                    if (mine) s.captured = s.number;
                    break;
                case cli::TriggerEventKind::kMissed:
                    if (mine) finishTrigger(&s, plcResult(t.miss));
                    break;
            }
            writeStatus(s, event.time);
            writeTriggerState(s, event.time);
            break;
        }
    }
}

void OpcUaServer::Impl::write(const std::string& id, const UA_Variant& value,
                              std::chrono::system_clock::time_point time) {
    if (server == nullptr) return;
    UA_DataValue data;
    UA_DataValue_init(&data);
    data.hasValue = true;
    data.value = value;
    data.hasSourceTimestamp = true;
    data.sourceTimestamp = uaTime(time);
    UA_Server_writeDataValue(server, node(id), data);
}

void OpcUaServer::Impl::writeStatus(const Station& s, std::chrono::system_clock::time_point time) {
    const std::string prefix = stationNode(s.id) + "/";
    const UA_String state = view(s.state);
    const UA_Boolean ready =
        run_state == RunState::kRunning && s.state == "running" && s.can_shoot.value_or(true);
    write(prefix + "State", scalar(state, UA_TYPES_STRING), time);
    write(prefix + "Ready", scalar(ready, UA_TYPES_BOOLEAN), time);
    const std::pair<const char*, const std::uint32_t*> kCounters[] = {{"Total", &s.counters.total},
                                                                      {"Pass", &s.counters.pass},
                                                                      {"Fail", &s.counters.fail},
                                                                      {"None", &s.counters.none},
                                                                      {"Error", &s.counters.error}};
    for (const auto& item : kCounters)
        write(prefix + "Counters/" + item.first, scalar(*item.second, UA_TYPES_UINT32), time);
}

void OpcUaServer::Impl::writeTriggerState(const Station& s,
                                          std::chrono::system_clock::time_point time) {
    const std::string prefix = stationNode(s.id) + "/";
    const auto result = static_cast<UA_Int32>(s.result);
    write(prefix + "TriggerCaptured", scalar(s.captured, UA_TYPES_UINT32), time);
    write(prefix + "TriggerResult", scalar(result, UA_TYPES_INT32), time);
    write(prefix + "TriggerDone", scalar(s.done, UA_TYPES_UINT32), time);
}

void OpcUaServer::Impl::writeResult(const Station& s) {
    const std::string prefix = stationNode(s.id) + "/Result/";
    forEachResult(s, [&](const char* name, const char*, const UA_Variant& value) {
        write(prefix + name, value, s.last_time);
    });
}

void OpcUaServer::Impl::forEachResult(
    const Station& s, const std::function<void(const char*, const char*, const UA_Variant&)>& f) {
    static const Piece kEmpty;
    const Piece& piece = s.last ? *s.last : kEmpty;
    const cli::CycleResult& r = piece.cycle;
    // 数组的长度固定，不够的补 0 和空字符串：PLC 里的数组都是固定长度的。
    const auto slots = static_cast<std::size_t>(options.config.max_measurements);
    static const std::string kNoText;
    std::vector<UA_String> names(slots, view(kNoText));  // 空字符串，不是 null
    std::vector<UA_String> cameras(slots, view(kNoText));
    std::vector<UA_String> units(slots, view(kNoText));
    std::vector<UA_Double> values(slots, 0.0);
    std::vector<UA_Double> lower(slots, 0.0);
    std::vector<UA_Double> upper(slots, 0.0);
    std::vector<UA_Int32> verdicts(slots, 0);
    for (std::size_t i = 0; i < std::min(slots, piece.measurements.size()); ++i) {
        const Measurement& m = piece.measurements[i];
        names[i] = view(m.name);
        if (i < piece.cameras.size() && piece.cameras[i].is_string())
            cameras[i] = view(piece.cameras[i].get_ref<const std::string&>());
        units[i] = view(m.unit);
        values[i] = m.value;
        lower[i] = m.lower;
        upper[i] = m.upper;
        verdicts[i] = verdictNumber(m.verdict);
    }
    const auto count = static_cast<UA_Int32>(piece.measurements.size());
    const auto run_seq = static_cast<UA_UInt32>(r.seq);
    const UA_Int32 outcome = outcomeNumber(r.outcome);
    const UA_DateTime time = s.last ? uaTime(s.last_time) : 0;
    const UA_String part_id = view(r.part_id);
    const UA_String message = view(r.error_message);
    std::string json;
    if (s.last) {
        Json measurements = measurementsJson(piece.measurements);
        for (std::size_t i = 0; i < piece.cameras.size(); ++i)
            measurements[i]["camera"] = piece.cameras[i];
        json = dumpJson(pieceMessage(options.device, nullptr, cycleFields(r, s.last_time),
                                     std::move(measurements), piece.texts));
    }
    const UA_String json_view = view(json);

    f("Sequence", "服务启动以来的第几件，变了就是有新结果，0 表示还没有",
      scalar(s.sequence, UA_TYPES_UINT32));
    f("Time", "检测完成的时间（UTC）", scalar(time, UA_TYPES_DATETIME));
    f("PartId", "工件编号，外面没给、图上也没读到时为空", scalar(part_id, UA_TYPES_STRING));
    f("RunSeq", "这次运行里的第几件", scalar(run_seq, UA_TYPES_UINT32));
    f("Outcome", "总判定：0 没有判定，1 OK，2 NG，3 流程出错", scalar(outcome, UA_TYPES_INT32));
    f("Error", "流程出错的原因", scalar(message, UA_TYPES_STRING));
    f("FlowMs", "流程用了多少毫秒", scalar(r.flow_ms, UA_TYPES_DOUBLE));
    f("MeasurementCount", "测量项数，比数组长时多出来的只在 Json 里",
      scalar(count, UA_TYPES_INT32));
    f("Names", "测量项的名字", array(names, UA_TYPES_STRING));
    f("Cameras", "几台相机的工位：各项是在哪台相机的图上量的，一台相机时是空的",
      array(cameras, UA_TYPES_STRING));
    f("Values", "测量值，没量出来是 NaN", array(values, UA_TYPES_DOUBLE));
    f("Units", "单位", array(units, UA_TYPES_STRING));
    f("Lower", "下限", array(lower, UA_TYPES_DOUBLE));
    f("Upper", "上限", array(upper, UA_TYPES_DOUBLE));
    f("Verdicts", "各项判定：0 没有判定，1 OK，2 NG", array(verdicts, UA_TYPES_INT32));
    f("Json", "这一件的全部内容，同发给 MES 的消息，只是没有 record",
      scalar(json_view, UA_TYPES_STRING));
}

// ---------------------------------------------------------------------------
// 对外的接口
// ---------------------------------------------------------------------------

OpcUaServer::OpcUaServer(OpcUaServerOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

OpcUaServer::~OpcUaServer() { stop(); }

void OpcUaServer::start(const Json& run) {
    if (impl_->thread.joinable() || impl_->stopRequested()) return;
    impl_->restore(run);
    impl_->thread = std::thread([impl = impl_.get()] { impl->loop(); });
}

void OpcUaServer::stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->changed.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

Json OpcUaServer::toJson() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    Json j;
    j["endpoint"] = impl_->endpoint;
    j["sessions"] = impl_->sessions.load();
    j["error"] = impl_->error.empty() ? Json(nullptr) : Json(impl_->error);
    const OpcUaConfig& config = impl_->options.config;
    j["security"] = config.security == OpcUaConfig::Security::kNone       ? "none"
                    : config.security == OpcUaConfig::Security::kOptional ? "optional"
                                                                          : "required";
    j["rejected_clients"] =
        impl_->options.security != nullptr ? impl_->options.security->rejectedCount() : 0;
    return j;
}

void OpcUaServer::onRunState(RunState state, const std::string&, const Status*,
                             std::chrono::system_clock::time_point time) {
    Event e;
    e.kind = Event::Kind::kRunState;
    e.run_state = state;
    e.time = time;
    impl_->push(std::move(e));
}

void OpcUaServer::onCamera(const cli::CameraEvent& event, const std::string& station_state,
                           std::chrono::system_clock::time_point time) {
    Event e;
    e.kind = Event::Kind::kStationState;
    e.station = event.station_id;
    e.text = station_state;
    e.time = time;
    impl_->push(std::move(e));
}

void OpcUaServer::onCycle(const cli::CycleResult& r, std::chrono::system_clock::time_point time) {
    Event e;
    e.kind = Event::Kind::kPiece;
    e.time = time;
    cli::CycleResult& c = e.piece.cycle;
    c.station_id = r.station_id;
    c.seq = r.seq;
    c.frame_id = r.frame_id;
    c.part_id = r.part_id;
    c.trigger_id = r.trigger_id;
    c.outcome = r.outcome;
    c.error_code = r.error_code;
    c.error_message = r.error_message;
    c.flow_ms = r.flow_ms;
    c.latency_ms = r.latency_ms;
    for (const auto& output : r.outputs) {
        if (const auto* list = std::get_if<std::vector<Measurement>>(&output.second)) {
            e.piece.measurements.insert(e.piece.measurements.end(), list->begin(), list->end());
            if (r.output_inputs)
                e.piece.cameras.resize(e.piece.measurements.size(),
                                       outputInput(*r.output_inputs, output.first));
        } else if (const auto* text = std::get_if<std::string>(&output.second))
            e.piece.texts.push_back(textJson(output.first, *text));
    }
    impl_->push(std::move(e));
}

void OpcUaServer::onTrigger(const cli::TriggerEvent& event,
                            std::chrono::system_clock::time_point time) {
    Event e;
    e.kind = Event::Kind::kTrigger;
    e.station = event.station_id;
    e.trigger = event;
    e.time = time;
    impl_->push(std::move(e));
}

}  // namespace station
}  // namespace oi
