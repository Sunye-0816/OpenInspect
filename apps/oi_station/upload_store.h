// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 上传的大文件（docs/api/service-api.md 3.17）：边收边写进
// <数据目录>/uploads/，按编号取用。没人用的
// 过一天删掉；服务重启后编号都作废，剩下的文件也删掉。线程安全。
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "file_write.h"
#include "oi/status.h"

namespace oi {
namespace station {

struct Upload {
    std::string id;           // 16 个小写十六进制字符
    std::string name;         // 给人看的名字，没给时为空
    std::string uploaded_by;  // 传的人
    std::uint64_t size_bytes = 0;
    std::chrono::system_clock::time_point time;  // 传完的时间
    std::string path;                            // 文件的完整路径（UTF-8）
};

struct UploadStoreOptions {
    std::string dir;                           // UTF-8 路径，第一次用时建好
    std::size_t max_active = 4;                // 同时最多收几个
    std::chrono::seconds lifetime{24 * 3600};  // 传完以后留多久
    std::uint64_t keep_free_bytes = std::uint64_t{512} << 20;  // 收完以后盘上至少还要剩这么多
    std::function<std::chrono::system_clock::time_point()> clock;  // 空时用系统时钟
    // dir 所在的盘还剩多少字节，只有测试会改。空时问系统。
    std::function<std::uint64_t()> free_bytes;
};

class UploadStore {
public:
    // 正在收的一个文件。没有 finish 就析构时（连接断了、写盘出错）删掉收了一半的文件。
    class Receiver {
    public:
        ~Receiver();
        Receiver(const Receiver&) = delete;
        Receiver& operator=(const Receiver&) = delete;

        Status write(const char* data, std::size_t size);
        // 收完了：写到磁盘上，登记，给出编号。
        Status finish(Upload* out);

    private:
        friend class UploadStore;
        Receiver(UploadStore& store, Upload upload, std::uint64_t expected);

        UploadStore& store_;
        Upload upload_;
        const std::uint64_t expected_;
        FileWriter file_;
        bool finished_ = false;
    };

    explicit UploadStore(UploadStoreOptions options);

    // 删掉上次运行留下的文件。服务启动时调用。
    void clear();

    // 开始收一个 size 字节的文件。出错时 *reason 是 "too_many_uploads"（kUnavailable）、"disk_full"
    // （kFailedPrecondition）或空（建不了文件，kInternal）。
    Status begin(const std::string& name, const std::string& user, std::uint64_t size,
                 std::unique_ptr<Receiver>* out, std::string* reason);

    // 按编号找，不在时返回 false。
    bool find(const std::string& id, Upload* out) const;

    // 用掉了（文件已经挪走）或者不要了：去掉登记，文件还在就删掉。本来就不在时什么都不做。
    void remove(const std::string& id);

    // 删掉放了太久的。
    void sweep();

private:
    std::chrono::system_clock::time_point now() const;
    std::uint64_t freeBytes() const;

    const UploadStoreOptions options_;
    mutable std::mutex mutex_;
    std::map<std::string, Upload> uploads_;
    std::size_t active_ = 0;
    std::uint64_t active_bytes_ = 0;  // 正在收的几个加起来多大
};

// 目录所在的盘还剩多少字节给本程序用；目录还没建时看上一级。问不到时返回 0。
std::uint64_t freeDiskBytes(const std::string& utf8_dir);

}  // namespace station
}  // namespace oi
