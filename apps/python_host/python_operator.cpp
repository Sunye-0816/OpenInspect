// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "python_operator.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "shared_block.h"
#include "value_json.h"

namespace oi {
namespace python {
namespace {

using Clock = PythonProcess::Clock;

constexpr std::chrono::seconds kInitTime{60};
constexpr std::chrono::milliseconds kSlowGrace{200};  // 超时了，再等它这么久说停在哪一行
constexpr std::chrono::seconds kTrimInterval{10};
constexpr std::uintmax_t kMaxLogBytes = 4 * 1024 * 1024;
constexpr std::size_t kKeepLogBytes = 1024 * 1024;
constexpr std::size_t kBlockStep = 64 * 1024;  // 共享内存按这么大的倍数建
// 脚本一次最多送回来多少图，再多就是写错了。
constexpr std::size_t kMaxOutputBytes = std::size_t{4} * 1024 * 1024 * 1024 - kBlockStep;

Json paramJson(const ParamValue& value) {
    return std::visit([](const auto& v) { return Json(v); }, value);
}

Json blockJson(const std::unique_ptr<SharedBlock>& block) {
    if (!block) return nullptr;
    return {{"name", block->name()}, {"size", block->size()}};
}

// 不够大就换一块。
Status reserve(std::size_t size, std::unique_ptr<SharedBlock>* block) {
    if (*block && (*block)->size() >= size) return Status::Ok();
    block->reset();
    return SharedBlock::create((size + kBlockStep - 1) / kBlockStep * kBlockStep, block);
}

class PythonOperator final : public IOperator {
public:
    explicit PythonOperator(std::shared_ptr<const Script> script) : script_(std::move(script)) {}

    OperatorInfo info() const override { return script_->info; }

    Status init(const Params& params) override {
        params_ = Json::object();
        for (const ParamDef& def : script_->info.params) {
            const auto it = params.find(def.name);
            const ParamValue& value = it != params.end() ? it->second : def.default_value;
            if (def.name == kTimeoutParam) {
                const auto* ms = std::get_if<std::int64_t>(&value);
                if (ms == nullptr || *ms <= 0) {
                    return Status(StatusCode::kInvalidArgument, "timeout_ms must be positive");
                }
                timeout_ = std::chrono::milliseconds(*ms);
            } else {
                params_[def.name] = paramJson(value);
            }
        }
        startProcess();
        return waitReady(started_ + kInitTime);
    }

    Status run(Context& ctx, const std::vector<std::string>& in,
               const std::vector<std::string>& out) override {
        const OperatorInfo& info = script_->info;
        if (in.size() != info.inputs.size() || out.size() != info.outputs.size()) {
            return Status(StatusCode::kInvalidArgument, "wrong number of inputs or outputs");
        }
        ImageWriter images;
        Json inputs = Json::array();
        const Image* first_image = nullptr;
        for (std::size_t i = 0; i < in.size(); ++i) {
            const Value* value = ctx.find(in[i]);
            if (value == nullptr) return Status(StatusCode::kNotFound, "nothing at " + in[i]);
            if (const auto* image = std::get_if<Image>(value)) {
                if (image->empty()) return Status(StatusCode::kNotFound, "no image at " + in[i]);
                if (first_image == nullptr) first_image = image;
            }
            inputs.push_back(encodeValue(*value, &images));
        }

        // 崩溃以后重起的，等它准备好。
        Status st = waitReady(Clock::now() + timeout_);
        if (!st.ok()) return st;
        trimLogSometimes();
        if (images.size() > 0) {
            if (input_kept_) input_.reset();
            input_kept_ = false;
            st = reserve(images.size(), &input_);
            if (!st.ok()) return st;
            images.write(input_->data());
        }

        const Clock::time_point deadline = Clock::now() + timeout_;
        process_->send({{"type", "run"},
                        {"timeout_ms", timeout_.count()},
                        {"in", images.size() > 0 ? blockJson(input_) : Json(nullptr)},
                        {"out", blockJson(output_)},
                        {"inputs", std::move(inputs)}});
        Json reply;
        st = process_->wait(deadline, &reply);
        if (st.ok() && reply.contains("need")) {
            // 输出的图放不下，给一块够大的。
            const auto size = reply["need"].is_number_unsigned()
                                  ? reply["need"].get<std::uint64_t>()
                                  : std::uint64_t{0};
            if (size == 0 || size > kMaxOutputBytes) {
                restart();
                return Status(StatusCode::kInternal, "the output images are too large");
            }
            st = reserve(static_cast<std::size_t>(size), &output_);
            if (!st.ok()) {
                restart();  // 它还在等
                return st;
            }
            process_->answer({{"type", "output"}, {"out", blockJson(output_)}});
            st = process_->wait(deadline, &reply);
        }
        if (!st.ok()) return failed(st);

        // 写错了也当成留着。
        input_kept_ = reply.value("kept", Json()) != Json(false);
        if (const auto problem = problemOf(reply)) {
            return Status(StatusCode::kInternal, problem->text());
        }
        // 它已经打开了这两块，名字没用了。
        if (input_) input_->dropName();
        if (output_) output_->dropName();
        return setOutputs(reply, first_image, out, &ctx);
    }

private:
    // 起进程，让它开始 init()，不等它做完。
    void startProcess() {
        process_.reset();
        input_.reset();
        output_.reset();
        input_kept_ = false;
        ready_ = false;
        started_ = Clock::now();
        trimLog(script_->log_path);
        start_status_ =
            PythonProcess::start(script_->runtime, script_->work_dir, script_->log_path, &process_);
        if (!start_status_.ok()) return;
        process_->send({{"type", "init"},
                        {"name", script_->name},
                        {"source", script_->source},
                        {"params", params_}});
    }

    void restart() {
        if (process_) process_->kill();
        startProcess();
    }

    Status waitReady(Clock::time_point deadline) {
        if (ready_) return Status::Ok();
        // 上次没起来的，每件都再试一次。
        if (!process_) startProcess();
        if (!process_) return start_status_;
        Json reply;
        Status st = process_->wait(deadline, &reply);
        if (st.ok()) {
            const auto problem = problemOf(reply);
            if (!problem) {
                ready_ = true;
                return st;
            }
            process_.reset();
            return Status(StatusCode::kFailedPrecondition, problem->text());
        }
        if (st.code() == StatusCode::kDeadlineExceeded && Clock::now() < started_ + kInitTime) {
            return Status(st.code(), "the Python process is still starting");
        }
        if (st.code() == StatusCode::kDeadlineExceeded) {
            process_->kill();
            st = Status(st.code(), "init() took longer than 60 s");
        }
        process_.reset();
        return Status(st.code(), st.message() + hint());
    }

    // run 没做完：超时，或者进程没了。
    Status failed(const Status& st) {
        std::string message;
        if (st.code() == StatusCode::kDeadlineExceeded) {
            message = "run() took longer than " + std::to_string(timeout_.count()) + " ms";
            if (const auto slow = process_->slow(Clock::now() + kSlowGrace)) {
                if (slow->line > 0) message = "line " + std::to_string(slow->line) + ": " + message;
            }
        } else {
            message = st.message() + hint();
        }
        restart();
        return Status(st.code(), message);
    }

    std::string hint() const { return ", see the log of " + script_->info.name; }

    Status setOutputs(const Json& reply, const Image* first_image,
                      const std::vector<std::string>& out, Context* ctx) const {
        const auto outputs = reply.find("outputs");
        const std::vector<PortDef>& ports = script_->info.outputs;
        if (outputs == reply.end() || !outputs->is_array() || outputs->size() != ports.size()) {
            return Status(StatusCode::kInternal, "bad answer from the Python process");
        }
        std::vector<Value> values(ports.size());
        for (std::size_t i = 0; i < ports.size(); ++i) {
            const Status st =
                decodeValue(ports[i].type, (*outputs)[i], output_ ? output_->data() : nullptr,
                            output_ ? output_->size() : 0, &values[i]);
            if (!st.ok()) {
                return Status(st.code(), "output \"" + ports[i].name + "\": " + st.message());
            }
            // 和输入的图一样大，就是它处理过的样子：标定、拍照时间照样算数。
            auto* image = std::get_if<Image>(&values[i]);
            if (image != nullptr && first_image != nullptr && image->width == first_image->width &&
                image->height == first_image->height) {
                image->timestamp_ns = first_image->timestamp_ns;
                image->camera_id = first_image->camera_id;
                image->calibration_id = first_image->calibration_id;
            }
        }
        // first_image 指着 ctx 里的图，最后才能写。
        for (std::size_t i = 0; i < ports.size(); ++i) ctx->set(out[i], std::move(values[i]));
        return Status::Ok();
    }

    void trimLogSometimes() {
        const Clock::time_point now = Clock::now();
        if (now - trimmed_ < kTrimInterval) return;
        trimmed_ = now;
        trimLog(script_->log_path);
    }

    const std::shared_ptr<const Script> script_;
    Json params_;
    std::chrono::milliseconds timeout_{0};
    std::unique_ptr<PythonProcess> process_;
    Status start_status_;
    Clock::time_point started_{};
    bool ready_ = false;  // init() 做完了
    std::unique_ptr<SharedBlock> input_;
    std::unique_ptr<SharedBlock> output_;
    bool input_kept_ = false;  // 脚本还留着 input_ 里的图，不能再写
    Clock::time_point trimmed_{};
};

}  // namespace

std::unique_ptr<IOperator> createPythonOperator(std::shared_ptr<const Script> script) {
    return std::make_unique<PythonOperator>(std::move(script));
}

void trimLog(const std::string& log_path) {
    try {
        const std::filesystem::path path = std::filesystem::u8path(log_path);
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(path, ec);
        if (ec || size <= kMaxLogBytes) return;
        std::string tail(kKeepLogBytes, '\0');
        {
            std::ifstream file(path, std::ios::binary);
            file.seekg(static_cast<std::streamoff>(size - tail.size()));
            file.read(tail.data(), static_cast<std::streamsize>(tail.size()));
            tail.resize(static_cast<std::size_t>(file.gcount()));
        }
        const std::size_t newline = tail.find('\n');
        // 写它的进程都是追加，清空以后接着从头写。
        std::filesystem::resize_file(path, 0, ec);
        if (ec) return;
        std::ofstream file(path, std::ios::binary | std::ios::app);
        file << tail.substr(newline == std::string::npos ? 0 : newline + 1);
    } catch (const std::exception&) {
        // 日志不是要紧的事。
    }
}

}  // namespace python
}  // namespace oi
