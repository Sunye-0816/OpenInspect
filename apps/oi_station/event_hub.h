// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// WebSocket 推送（docs/api/service-api.md 第 4 节）：把运行状态、相机事件、每件的结果、每秒的统计
// 和预览图推给连上来的界面。
// - 工位线程只把事件放进有上限的队列（最多排 max_pending_cycles 件，满了丢最旧的），转 JSON、
//   缩图都在分发线程里做，每件只做一次，几个连接共用；工位线程从不等客户端。
// - 每个连接一个发送队列（4.4），由处理这个连接的线程自己发送、自己读客户端的消息（读的时候最多等
//   一小会儿），一个连接收得慢不影响别的连接。
// - 新连接经分发线程登记，welcome 一定是第一条，之后的事件一条不漏。
// 不依赖 HTTP 库：连接通过 EventSocket 接口收发，测试里可以换成假的。
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "api_json.h"
#include "auth.h"
#include "live_runner.h"
#include "lock_manager.h"
#include "run_manager.h"

namespace oi {
namespace station {

// 一个连接订阅了什么（4.2）。
struct Subscription {
    bool all_stations = true;           // 没写 stations：全部工位
    std::vector<std::string> stations;  // all_stations 为 false 时
    bool results = true;                // 要不要 cycle、trigger_missed 消息
    bool stats = true;                  // 要不要 stats 消息
    // 预览图的长边最多多少像素（0 表示不要预览图），每个工位每秒最多几张。
    int preview_max_side = 0;
    double preview_max_fps = 10.0;

    // 订阅了这个工位的 cycle、trigger_missed、camera 消息和预览图。
    bool wantsStation(const std::string& station) const;
};

// 解析 hello 的 subscribe 字段或者 subscribe 消息（4.2）：没写的字段用默认值，不认识的字段忽略。
// 格式不对时返回 false，*error 写原因，*out 不变。
bool parseSubscription(const Json& j, Subscription* out, std::string* error);

// 发给一个连接的一条消息。几个连接共用同一份内容。
struct OutgoingMessage {
    enum class Kind {
        kOther,    // 不能丢
        kCycle,    // 也用于 trigger_missed，队列满了可以丢（计入 dropped.cycles）
        kPreview,  // 每个工位最多排一件，队列满了先丢（计入 dropped.previews）
    };
    Kind kind = Kind::kOther;
    bool binary = false;
    std::string station;  // kCycle、kPreview 时是哪个工位
    std::shared_ptr<const std::string> data;
    std::uint64_t seq = 0;
};

// 一个连接的发送队列（4.4）：最多 max_messages 条或者 max_bytes 字节，先到哪个算哪个。
// 所有方法都可以从多个线程同时调用。
class OutgoingQueue {
public:
    OutgoingQueue(std::size_t max_messages, std::size_t max_bytes);

    // 排到队尾：
    // - 预览图每个工位最多排一件：同一工位还没发出去的旧预览图去掉（计入丢掉的预览图），新的排在
    //   队尾，所以总在同一件的 cycle 消息之后。
    // - 放不下时先丢最旧的预览图，再丢最旧的 cycle 消息；剩下的全是不能丢的消息还是放不下时，记下
    //   溢出（连接要用 4429 断开），以后放进来的都不要。只有一条消息时，它超过 max_bytes 也行。
    void push(OutgoingMessage message);
    // 同一件预览图整批入队，连接线程不可能在放入一半时取走。
    void pushBatch(std::vector<OutgoingMessage> messages);

    // 取出最前面的一条；队列空时返回 false。
    bool pop(OutgoingMessage* out);

    // 等到队列里有消息、或者过了 timeout；有消息时返回 true。
    bool waitNonEmpty(std::chrono::milliseconds timeout);

    bool overflowed() const;
    std::size_t size() const;
    std::size_t bytes() const;

    // 在队列外面丢掉的 cycle 消息（分发线程的队列满了），也算这个连接丢的。
    void addDroppedCycles(std::uint64_t count);

    // 上次取到现在丢掉的预览图和 cycle 消息条数，取了清零。
    void takeDropped(std::uint64_t* previews, std::uint64_t* cycles);

private:
    // 丢掉一条 kind 的最旧的消息；没有时返回 false。拿着锁调用。
    bool dropOldestLocked(OutgoingMessage::Kind kind);

    const std::size_t max_messages_;
    const std::size_t max_bytes_;
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::deque<OutgoingMessage> items_;
    std::deque<OutgoingMessage> sending_;  // 已取出的这件预览，发完它再取下一条
    std::size_t bytes_ = 0;
    bool overflowed_ = false;
    std::uint64_t dropped_previews_ = 0;
    std::uint64_t dropped_cycles_ = 0;
};

// 一个 WebSocket 连接的收发，由 HTTP 库那边实现。只在处理这个连接的线程里调用。
class EventSocket {
public:
    enum class ReadResult { kText, kBinary, kTimeout, kClosed };

    virtual ~EventSocket() = default;
    // 读一条消息，最多等一小会儿（几毫秒到几十毫秒），没有消息时返回 kTimeout。连接断了返回
    // kClosed。
    virtual ReadResult read(std::string* message) = 0;
    // 发送失败（连接断了、对方长时间不收）时返回 false。
    virtual bool sendText(const std::string& text) = 0;
    virtual bool sendBinary(const std::string& data) = 0;
    // 用关闭码 code 关闭连接（第 4 节的表）。
    virtual void close(int code, const std::string& reason) = 0;
};

// 第 4 节的关闭码。
constexpr int kCloseGoingAway = 1001;      // 服务退出
constexpr int kCloseTryAgainLater = 1013;  // 连接太多（握手前的检查没挡住时）
constexpr int kCloseBadHello = 4400;
constexpr int kCloseUnauthenticated = 4401;
constexpr int kCloseTooSlow = 4429;

struct EventHubOptions {
    std::size_t max_connections = 8;
    std::size_t queue_max_messages = 64;
    std::size_t queue_max_bytes = std::size_t{32} * 1024 * 1024;
    // 分发线程最多排几件还没转成消息的结果，满了丢最旧的。
    std::size_t max_pending_cycles = 16;
    std::chrono::milliseconds hello_timeout{5000};
    std::chrono::milliseconds stats_interval{1000};
    // 登录的连接每隔多久查一次令牌（过期、退出登录、作废了就用 4401 断开）。
    std::chrono::milliseconds token_check_interval{1000};
    // dropped 消息最多多久一条。
    std::chrono::milliseconds dropped_interval{1000};

    // 现在的运行状态，同 GET /api/v1/run（welcome 的 run）。
    std::function<Json()> run_status;
    // 现在的锁，同 GET /api/v1/locks 的 locks（welcome 的 locks）。空时给空数组。
    std::function<Json()> locks_status;
    // 每秒的统计（RunManager::takeStats）：stations 为空时只清零区间统计。不在运行时返回 false。
    std::function<bool(Json* stations)> take_stats;
    // 查令牌（Authenticator::check）。空时带令牌的连接都按令牌不对处理。
    std::function<TokenCheck(const std::string& token, TokenIdentity* identity)> check_token;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
};

// 连上来的是谁。
struct EventClient {
    std::string address;
    bool local = false;  // 从本机来的：不带令牌时按 viewer
};

class EventHub : public RunListener, public LockListener {
public:
    explicit EventHub(EventHubOptions options);
    ~EventHub() override;  // 会先 stop()

    EventHub(const EventHub&) = delete;
    EventHub& operator=(const EventHub&) = delete;

    // 启动分发线程。
    void start();
    // 停止分发线程；还连着的连接用 1001 断开。可以重复调用。
    void stop();

    // 现在连着的（包括还没发 hello 的）连接数。
    std::size_t connectionCount() const;
    // 连接数到了上限：握手前就返回 503。
    bool full() const;

    // 处理一个连接，直到它断开，在 HTTP 库处理这个连接的线程里调用：等 hello、查令牌、登记，然后
    // 一边发送队列里的消息，一边读客户端的消息。
    void serve(EventSocket& socket, const EventClient& client);

    // RunListener：工位线程、开始停止运行的线程调用，只放进队列。
    void onRunState(RunState state, const std::string& by, const Status* error,
                    std::chrono::system_clock::time_point time) override;
    void onCycle(const cli::CycleResult& result,
                 std::chrono::system_clock::time_point time) override;
    void onCamera(const cli::CameraEvent& event, const std::string& station_state,
                  std::chrono::system_clock::time_point time) override;
    // 只推没拍成的（trigger_missed）。
    void onTrigger(const cli::TriggerEvent& event,
                   std::chrono::system_clock::time_point time) override;

    void onReplay(const Json& replay);
    // 显卡检查有进度。
    void accelerationCheck(const Json& check, std::chrono::system_clock::time_point time);
    // 显卡加速的状态变了。by 为空表示服务自己发现的（显卡不见了、又好了）。
    void accelerationChanged(const Json& acceleration, const std::string& by,
                             std::chrono::system_clock::time_point time);
    // 工位文件、流程或加密设置改了（4.3 的 config_changed），推给所有连接。what 为 "station_file"、
    // "flow" 或 "https"；stations 是用这个流程文件的工位，不是流程时为空；revision 为空时推 null。
    // by 是改的人；applied 不为空时带上 applied 字段（what 为 "flow" 时用），为空时不写。
    void configChanged(const std::string& what, const std::vector<std::string>& stations,
                       const std::string& revision, const std::string& by,
                       std::chrono::system_clock::time_point time, const Json* applied = nullptr);

    // 模型库里多了、少了一个模型（4.3 的 models_changed），推给所有连接。change 为 "added" 或
    // "deleted"。
    void modelsChanged(const std::string& model, const std::string& change, const std::string& by,
                       std::chrono::system_clock::time_point time);

    // 字模库里存了、删了一个字模文件（4.3 的 fonts_changed），推给所有连接。change 为 "saved" 或
    // "deleted"。
    void fontsChanged(const std::string& font, const std::string& change, const std::string& by,
                      std::chrono::system_clock::time_point time);

    // Python 算子变了（4.3 的 python_changed），推给所有连接。change 为 "saved"、"deleted"，或者
    // "packages"（这时 name 为空）。
    void pythonChanged(const std::string& name, const std::string& change, const std::string& by,
                       std::chrono::system_clock::time_point time);

    // 训练任务的进度（4.3 的 training_job），推给所有连接。epoch_result 是新加的一轮，平时为 null。
    void trainingJob(const Json& job, const Json& epoch_result,
                     std::chrono::system_clock::time_point time);

    // LockListener：锁的变化推给所有连接（lock 消息不用订阅）。
    void onLock(LockTarget target, const std::string& path,
                const std::vector<std::string>& stations, const LockInfo* lock,
                std::chrono::system_clock::time_point time) override;

private:
    struct Connection;
    struct Event;

    std::chrono::system_clock::time_point now() const;
    // 放进分发线程的队列；分发线程没在运行时丢掉，返回 false。
    bool push(Event event);
    void dispatchLoop();
    void dispatch(Event& event, std::vector<std::shared_ptr<Connection>>& connections);
    void dispatchCycle(const Event& event,
                       const std::vector<std::shared_ptr<Connection>>& connections);
    void sendStats(const std::vector<std::shared_ptr<Connection>>& connections);
    bool reserveConnection();
    // 处理客户端在 welcome 以后发来的一条文本消息；看不懂时回 error 消息。返回 false 表示发送失败。
    bool handleClientMessage(EventSocket& socket, Connection& connection, const std::string& text);
    void setSubscription(Connection& connection, Subscription subscription);

    const EventHubOptions options_;

    std::atomic<std::size_t> connection_count_{0};
    // 要预览图的连接数：没有时分发线程的队列里不留图像，不占着相机的缓冲区。
    std::atomic<std::size_t> preview_connections_{0};
    std::atomic<bool> stopping_{false};

    std::mutex mutex_;  // 保护下面的队列
    std::condition_variable wake_;
    std::vector<Event> events_;  // 先进先出
    std::size_t pending_cycles_ = 0;
    std::map<std::string, std::uint64_t> dropped_cycles_;  // 队列满了丢掉的结果，按工位
    bool started_ = false;
    std::thread dispatcher_;
};

}  // namespace station
}  // namespace oi
