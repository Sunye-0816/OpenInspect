// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练用的资源（docs/api/service-api.md 3.19~3.24）：训练环境的状态、数据集、标注、权重、训练任务和
// 标注助手。只管内容和检查，请求、权限、审计日志由 station_server.cpp 管。线程安全。
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "annotation_assistant.h"
#include "api_json.h"
#include "dataset_store.h"
#include "label_store.h"
#include "model_library.h"
#include "oi/status.h"
#include "training_jobs.h"
#include "training_setup.h"
#include "training_weights.h"
#include "upload_store.h"

namespace oi {
namespace station {

// 训练环境现在的样子。记在数据目录的 training.json 里：
//   {"format": "openinspect.training", "version": 1, "dir": "D:/OpenInspect-training",
//    "source": "official", "proxy": null,
//    "python": "env/Scripts/python.exe", "packages": "8c1f4be27a90",
//    "versions": {...}, "devices": [...], "gpu_error": null}
// 前一行在开始装的时候写，后面的装好了才有：python 是相对 dir 的路径，packages 是包清单的版本。
struct TrainingEnvironment {
    std::string state;  // 3.19 的 state
    Status error;       // state 为 "broken" 时的原因
    std::string dir;  // 训练目录，没装过时是默认的位置；没有数据目录时为空
    bool has_dir = false;  // training.json 里写了训练目录，数据集、权重和任务记录都在那里
    std::string python;  // Python 的绝对路径
    Json source, proxy, versions, devices, gpu_error;
};

// 每次都现看磁盘。
TrainingEnvironment readTrainingEnvironment(const std::string& data_dir,
                                            const TrainingTools& tools);

// 服务里正占着显卡的事，这时不能开始训练，也不能开标注助手。
enum class StationBusy {
    kNo,
    kRun,       // 检测正在运行，包括正在开始、正在停止
    kGpuCheck,  // 正在做显卡检查（3.25）
};

struct TrainingServiceOptions {
    std::string data_dir;  // UTF-8 路径；空表示没有，训练用不了
    TrainingTools tools;  // 安装程序带的训练工具，没有时只能用已经装好的环境
    std::uint64_t keep_free_bytes = std::uint64_t{512} << 20;  // 放完文件盘上至少还要剩这么多
    // 目录所在的盘还剩多少字节，只有测试会改。空时问系统。
    std::function<std::uint64_t(const std::string& utf8_dir)> free_bytes;
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟

    // 下面几项要开始训练任务才用得到，都要比 TrainingService 活得久。
    ModelLibrary* models = nullptr;  // 训练、转换出的模型放进这里
    UploadStore* uploads = nullptr;  // 传上来的权重、检查点
    // 这台电脑的显卡、下载的网站连不连得上，只有测试会改。
    std::function<std::vector<GpuInfo>(const std::string& work_dir)> find_gpus = findNvidiaGpus;
    std::function<Status(const std::string& source, const std::string& proxy)> check_sites =
        checkDownloadSites;
    // 任务开始、结束、有新进度（见 JobRunnerOptions::on_change，只能放进队列）。
    std::function<void(const Json& job, const Json& epoch_result)> on_job;
    // 模型库里多了一个训练、转换出来的模型。
    std::function<void(const std::string& model, const std::string& by)> on_model_added;
};

class TrainingService {
public:
    explicit TrainingService(TrainingServiceOptions options);

    // 清掉上次服务退出时做到一半的东西。服务启动时调用。
    void cleanUp();

    // GET /api/v1/training 的正文。
    Json environmentJson() const;

    // POST /training/env：装、更新训练环境，*job 是 install 任务；只检查时 *check 是结果，*job
    // 不变。busy 同 startJob。
    Status installEnvironment(const Json& body, const std::string& user, StationBusy busy,
                              Json* job, Json* check, std::string* reason);
    // DELETE /training/env：删掉装好的环境，数据集、权重和任务记录都留着。
    Status removeEnvironment(bool* removed, std::string* reason);

    // 3.20 的五个操作，*out 是返回的正文。出错时 *reason 是接口文档里的 reason，或者为空。
    Status listDatasets(Json* out, std::string* reason);
    Status getDataset(const std::string& name, Json* out, std::string* reason);
    Status createDataset(const std::string& name, const std::string& kind, Json* out,
                         std::string* reason);
    Status putDatasetFile(const std::string& name, const std::string& path,
                          const std::string& bytes, std::string* reason);
    Status deleteDataset(const std::string& name, bool* removed, std::string* reason);
    // 数据集里的一张图原样的字节。
    Status readDatasetImage(const std::string& name, const std::string& path, std::string* bytes,
                            std::string* reason);

    // 3.23：标注。任务跑着的时候也能标，存过以后数据集回到没检查。
    Status labels(std::shared_ptr<LabelStore>* out, std::string* reason);

    // 3.21：列出权重、删掉下好的。
    Status listWeights(Json* out, std::string* reason);
    Status deleteWeights(const std::string& id, std::string* reason);

    // 3.22 的
    // POST：检查请求，开始任务。busy 不是 kNo 时只能检查数据集和下载；调用者要保证返回以前这一点
    // 不变。
    Status startJob(const Json& body, const std::string& user, StationBusy busy, Json* job,
                    std::string* reason);
    // 正在跑的任务要占着 CPU 和显卡（训练、转换），不能开始运行。
    bool blocksRun() const;
    // 列出、看日志、提前结束、取消。没装训练环境时是空的。
    JobRunner& jobs();

    // 3.24：标注助手。能不能开和 startJob 里的训练一样查。
    Json assistantJson() const { return Json{{"assistant", assistant_.json()}}; }
    Status startAssistant(const Json& body, const std::string& user, StationBusy busy,
                          std::string* reason);
    // 开始运行、开始显卡检查以前也要关掉它，让出显卡。
    void stopAssistant() { assistant_.stop(); }
    // method 是 "segment"、"find" 或 "prepare"，等它算完才返回。
    Status askAssistant(const std::string& method, const Json& body, Json* out,
                        std::string* reason);

    // 推出太密没推的进度，关掉没人用的助手。隔一会儿调用一次。
    void flush() {
        jobs_.flush();
        assistant_.flush();
    }
    // 服务退出：取消正在跑的任务，关掉助手。
    void shutdown() {
        jobs_.shutdown();
        assistant_.shutdown();
    }

private:
    // 数据集所在的地方，也给出训练环境。这台电脑没装训练环境时 *reason 是 "training_unavailable"。
    Status datasets(std::shared_ptr<DatasetStore>* out, std::string* reason,
                    TrainingEnvironment* env = nullptr);
    std::uint64_t freeBytes(const std::string& dir) const;
    // 正在跑的任务用着这个数据集（检查、训练、验证）时返回 kFailedPrecondition。
    Status checkUnused(const std::string& dataset, std::string* reason) const;

    // 装环境以前能查的都查一遍。
    Status checkSetup(const Json& body, const TrainingEnvironment& env, Json* check,
                      std::string* reason) const;
    Status saveEnvironment(const Json& fields) const;
    // 用训练环境的 Python 运行 oi_tools 里一个模块的 main()，后面还要加上任务文件。
    std::vector<std::string> moduleArgs(const std::string& module) const;

    // 查一种任务的数据集、权重、模型，填好 *start；*need_bytes 是大约要用多少磁盘。
    Status prepareCheck(DatasetStore& store, JobStart* start, std::string* reason);
    Status prepareLabel(const TrainingEnvironment& env, JobStart* start, std::string* reason);
    Status prepareWeights(const TrainingEnvironment& env, JobStart* start,
                          std::uint64_t* need_bytes, std::string* reason);
    Status prepareConvert(const TrainingEnvironment& env, JobStart* start, std::string* reason);
    Status prepareTrain(const TrainingEnvironment& env, DatasetStore& store, JobStart* start,
                        std::uint64_t* need_bytes, std::string* reason);
    // 训练用的数据集：检查过、对得上任务，*worker 是给训练程序的。
    Status trainingDataset(DatasetStore& store, const std::string& name, const std::string& task,
                           Json* worker, std::uint64_t* size_bytes, std::string* reason);
    // 要新建的模型还没有。
    Status checkNewModel(const std::string& name, std::string* reason) const;
    Status publishModel(const std::string& out_dir, const std::string& name,
                        const std::string& user, Json* result);

    const TrainingServiceOptions options_;
    std::mutex mutex_;
    std::string dir_;                         // datasets_ 是哪个训练目录的
    std::shared_ptr<DatasetStore> datasets_;  // 换了训练目录就换一个，正在用旧的请求照样做完
    std::shared_ptr<LabelStore> labels_;  // datasets_ 里的标注
    // 放文件、删数据集、删权重的时候不能开始任务，几个文件能一起放。
    std::shared_mutex activity_;
    JobRunner jobs_;
    AnnotationAssistant assistant_;
};

}  // namespace station
}  // namespace oi
