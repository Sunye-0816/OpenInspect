// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练用的资源（docs/api/service-api.md 3.19、3.20）：训练环境的状态和数据集。只管内容和检查，请求、
// 权限、审计日志由 station_server.cpp 管。线程安全。
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "api_json.h"
#include "dataset_store.h"
#include "oi/status.h"

namespace oi {
namespace station {

// 训练环境现在的样子。装的时候写进数据目录的 training.json：
//   {"format": "openinspect.training", "version": 1, "dir": "D:/OpenInspect-training",
//    "python": "env/Scripts/python.exe", "software_version": "0.1.0", "source": "official",
//    "proxy": null, "versions": {...}, "devices": [...]}
// python 是相对 dir 的路径。
struct TrainingEnvironment {
    std::string state;   // 3.19 的 "unavailable"、"ready"、"outdated"、"broken"
    Status error;        // state 为 "broken" 时的原因
    std::string dir;     // 训练目录，没装时是默认的位置；没有数据目录时为空
    std::string python;  // Python 的绝对路径
    Json source, versions, devices;
};

// 每次都现看磁盘。software_version 是现在这个软件的版本。
TrainingEnvironment readTrainingEnvironment(const std::string& data_dir,
                                            const std::string& software_version);

struct TrainingServiceOptions {
    std::string data_dir;  // UTF-8 路径；空表示没有，训练用不了
    std::string software_version;
    std::uint64_t keep_free_bytes = std::uint64_t{512} << 20;  // 放完文件盘上至少还要剩这么多
    // 目录所在的盘还剩多少字节，只有测试会改。空时问系统。
    std::function<std::uint64_t(const std::string& utf8_dir)> free_bytes;
};

class TrainingService {
public:
    explicit TrainingService(TrainingServiceOptions options);

    // 清掉上次服务退出时做到一半的东西。服务启动时调用。
    void cleanUp();

    // GET /api/v1/training 的正文。
    Json environmentJson() const;

    // 3.20 的五个操作，*out 是返回的正文。出错时 *reason 是接口文档里的 reason，或者为空。
    Status listDatasets(Json* out, std::string* reason);
    Status getDataset(const std::string& name, Json* out, std::string* reason);
    Status createDataset(const std::string& name, const std::string& kind, Json* out,
                         std::string* reason);
    Status putDatasetFile(const std::string& name, const std::string& path,
                          const std::string& bytes, std::string* reason);
    Status deleteDataset(const std::string& name, bool* removed, std::string* reason);

private:
    // 数据集所在的地方。这台电脑没装训练环境时 *reason 是 "training_unavailable"。
    Status datasets(std::shared_ptr<DatasetStore>* out, std::string* reason);
    std::uint64_t freeBytes(const std::string& dir) const;

    const TrainingServiceOptions options_;
    std::mutex mutex_;
    std::string dir_;                         // datasets_ 是哪个训练目录的
    std::shared_ptr<DatasetStore> datasets_;  // 换了训练目录就换一个，正在用旧的请求照样做完
};

}  // namespace station
}  // namespace oi
