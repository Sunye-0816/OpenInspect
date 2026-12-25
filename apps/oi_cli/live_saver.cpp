// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "live_saver.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace oi {
namespace cli {
namespace {

bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }

bool isAllDigits(const std::string& s, std::size_t pos, std::size_t len) {
    if (pos + len > s.size() || len == 0) return false;
    for (std::size_t i = 0; i < len; ++i) {
        if (!isAsciiDigit(s[pos + i])) return false;
    }
    return true;
}

bool isValidStationId(const std::string& s, std::size_t pos, std::size_t len) {
    if (len == 0 || pos + len > s.size()) return false;
    const char first = s[pos];
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) {
        return false;
    }
    for (std::size_t i = 1; i < len; ++i) {
        const char c = s[pos + i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isAsciiDigit(c) || c == '_')) {
            return false;
        }
    }
    return true;
}

std::tm toLocalTm(std::time_t tt) {
    std::tm out{};
#if defined(_WIN32)
    localtime_s(&out, &tt);
#else
    localtime_r(&tt, &out);
#endif
    return out;
}

std::size_t imageByteSize(const Image& image) {
    if (image.height <= 0 || image.stride == 0) return 0;
    return image.stride * static_cast<std::size_t>(image.height);
}

}  // namespace

const char* outcomeLabel(CycleOutcome outcome) {
    switch (outcome) {
        case CycleOutcome::kPass:
            return "PASS";
        case CycleOutcome::kFail:
            return "FAIL";
        case CycleOutcome::kNone:
            return "NONE";
        case CycleOutcome::kError:
            return "ERROR";
    }
    return "NONE";
}

bool shouldSaveImage(SaveImagesWhen when, CycleOutcome outcome) {
    switch (when) {
        case SaveImagesWhen::kNever:
            return false;
        case SaveImagesWhen::kNg:
            return outcome == CycleOutcome::kFail || outcome == CycleOutcome::kError;
        case SaveImagesWhen::kAll:
            return true;
    }
    return false;
}

std::string formatLiveImageFileName(std::chrono::system_clock::time_point tp,
                                    const std::string& station_id, std::uint64_t seq,
                                    CycleOutcome outcome, const std::string& input) {
    auto sec_tp = std::chrono::time_point_cast<std::chrono::seconds>(tp);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(tp - sec_tp).count();
    if (ms < 0) {
        sec_tp -= std::chrono::seconds(1);
        ms += 1000;
    }
    const std::tm lt = toLocalTm(std::chrono::system_clock::to_time_t(sec_tp));
    char prefix[96];
    std::snprintf(prefix, sizeof(prefix), "%04d%02d%02d_%02d%02d%02d_%03d", lt.tm_year + 1900,
                  lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec,
                  static_cast<int>(ms));
    return std::string(prefix) + "_" + station_id + "_" + std::to_string(seq) + "_" +
           outcomeLabel(outcome) + (input.empty() ? "" : "." + input) + ".png";
}

bool parseLiveSavedImageName(const std::string& filename, std::string* station_id,
                             std::string* input, std::string* prefix) {
    if (station_id != nullptr) station_id->clear();
    if (input) input->clear();
    if (prefix) prefix->clear();
    // 固定前缀：<8位年月日>_<6位时分秒>_<3位毫秒>_（共 20 字节）+ 固定后缀 ".png"
    constexpr std::size_t kPrefixLen = 20;
    constexpr std::size_t kExtLen = 4;
    if (filename.size() <= kPrefixLen + kExtLen) return false;
    if (filename.compare(filename.size() - kExtLen, kExtLen, ".png") != 0) return false;
    if (!isAllDigits(filename, 0, 8) || filename[8] != '_' || !isAllDigits(filename, 9, 6) ||
        filename[15] != '_' || !isAllDigits(filename, 16, 3) || filename[19] != '_') {
        return false;
    }

    const auto end = filename.size() - kExtLen;
    const auto stem_end = filename.find('.');
    if (stem_end < end && !isValidStationId(filename, stem_end + 1, end - stem_end - 1))
        return false;
    const std::size_t last_us = filename.rfind('_', stem_end - 1);
    if (last_us == std::string::npos || last_us < kPrefixLen) return false;

    const std::string verdict = filename.substr(last_us + 1, stem_end - last_us - 1);
    if (verdict != "PASS" && verdict != "FAIL" && verdict != "NONE" && verdict != "ERROR") {
        return false;
    }

    if (last_us == 0) return false;
    const std::size_t seq_us = filename.rfind('_', last_us - 1);
    if (seq_us == std::string::npos || seq_us < kPrefixLen) return false;

    const std::size_t seq_len = last_us - seq_us - 1;
    if (!isAllDigits(filename, seq_us + 1, seq_len)) return false;

    const std::size_t id_len = seq_us - kPrefixLen;
    if (!isValidStationId(filename, kPrefixLen, id_len)) return false;
    if (input && stem_end < end) *input = filename.substr(stem_end + 1, end - stem_end - 1);
    if (prefix) *prefix = filename.substr(0, stem_end);
    if (station_id != nullptr) {
        *station_id = filename.substr(kPrefixLen, id_len);
    }
    return true;
}

bool isLiveSavedImageName(const std::string& filename) {
    return parseLiveSavedImageName(filename, nullptr);
}

LiveImageSaver::~LiveImageSaver() { stop(); }

Status LiveImageSaver::init(const StationFile& station_file, WriteFn writer, ErrorFn on_error,
                            std::size_t max_queue_size, std::size_t max_queue_bytes) {
    if (writer_thread_.joinable()) {
        return {StatusCode::kFailedPrecondition, "LiveImageSaver is already initialized"};
    }
    if (max_queue_size == 0) {
        return {StatusCode::kInvalidArgument, "max_queue_size must be positive"};
    }
    if (max_queue_bytes == 0) {
        return {StatusCode::kInvalidArgument, "max_queue_bytes must be positive"};
    }

    namespace fs = std::filesystem;
    std::vector<StationSaveState> built;
    built.reserve(station_file.stations.size());
    bool any_saving = false;

    for (const auto& cfg : station_file.stations) {
        StationSaveState st;
        st.station_id = cfg.id;
        st.when = cfg.save_when;
        st.dir_utf8 = cfg.save_dir;
        st.max_files = cfg.save_max_files;
        st.ok_every = cfg.save_ok_every;

        if (st.when != SaveImagesWhen::kNever) {
            any_saving = true;
            if (!writer) {
                return {StatusCode::kInvalidArgument,
                        "station '" + cfg.id + "': image writer is required for saving"};
            }
            if (st.dir_utf8.empty()) {
                return {StatusCode::kInvalidArgument,
                        "station '" + cfg.id + "': save_images.dir is empty"};
            }
            const fs::path dir_path = fs::u8path(st.dir_utf8);
            std::error_code ec;
            if (fs::exists(dir_path, ec) && !ec && !fs::is_directory(dir_path, ec)) {
                return {
                    StatusCode::kInvalidArgument,
                    "station '" + cfg.id + "': save_images.dir is not a directory: " + st.dir_utf8};
            }
            fs::create_directories(dir_path, ec);
            if (ec) {
                return {StatusCode::kUnavailable, "station '" + cfg.id +
                                                      "': cannot create save_images.dir '" +
                                                      st.dir_utf8 + "': " + ec.message()};
            }

            if (st.max_files > 0) {
                std::vector<std::string> existing;
                for (fs::directory_iterator it(dir_path, ec), end; !ec && it != end;
                     it.increment(ec)) {
                    std::error_code file_ec;
                    if (!it->is_regular_file(file_ec) || file_ec) continue;
                    const std::string name = it->path().filename().u8string();
                    std::string parsed_station_id;
                    if (parseLiveSavedImageName(name, &parsed_station_id) &&
                        parsed_station_id == cfg.id) {
                        existing.push_back(name);
                    }
                }
                std::sort(existing.begin(), existing.end());
                std::string previous;
                for (const auto& name : existing) {
                    std::string input, prefix;
                    parseLiveSavedImageName(name, nullptr, &input, &prefix);
                    if (prefix != previous) st.tracked_files.emplace_back();
                    st.tracked_files.back().push_back(
                        {input, (dir_path / fs::u8path(name)).u8string(), 0});
                    ++st.tracked_count;
                    previous = prefix;
                }
            }
        }
        built.push_back(std::move(st));
    }

    writer_ = std::move(writer);
    on_error_ = std::move(on_error);
    max_queue_size_ = max_queue_size;
    max_queue_bytes_ = max_queue_bytes;
    stations_ = std::move(built);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        queued_bytes_ = 0;
        in_flight_ = queued_count_ = 0;
        stopping_ = false;
        interval_counts_.assign(stations_.size(), SaveCounts{});
        total_counts_.assign(stations_.size(), SaveCounts{});
    }

    if (any_saving) {
        writer_thread_ = std::thread([this]() { writerLoop(); });
    }
    return Status::Ok();
}

void LiveImageSaver::enqueue(std::size_t station_index, const CycleResult& result,
                             std::chrono::system_clock::time_point tp) {
    if (station_index >= stations_.size()) return;
    auto& st = stations_[station_index];
    if (!shouldSaveImage(st.when, result.outcome)) {
        if (st.when != SaveImagesWhen::kNg || !st.ok_every) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (st.ok_count++ % st.ok_every != 0) return;
    }
    if (result.image.empty()) return;

    SaveJob job;
    job.station_index = station_index;
    job.seq = result.seq;
    const bool single = result.images.empty();
    auto append = [&](const std::string& input, const Image& image) {
        auto name = formatLiveImageFileName(tp, st.station_id, result.seq, result.outcome, input);
        job.files.push_back(
            {input,
             (std::filesystem::u8path(st.dir_utf8) / std::filesystem::u8path(name)).u8string(), 0});
        job.images.push_back(image);
        job.bytes += imageByteSize(image);
    };
    if (single)
        append("", result.image);
    else
        for (const auto& item : result.images) append(item.input, item.image);
    const auto count = job.files.size();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool oversized = count > max_queue_size_ || queued_count_ > max_queue_size_ - count ||
                               job.bytes > max_queue_bytes_ ||
                               queued_bytes_ > max_queue_bytes_ - job.bytes;
        if (stopping_ || (oversized && !queue_.empty())) {
            interval_counts_[station_index].dropped += count;
            total_counts_[station_index].dropped += count;
            return;
        }
        queued_count_ += count;
        queued_bytes_ += job.bytes;
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
}

std::size_t LiveImageSaver::pendingCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queued_count_ + in_flight_;
}

void LiveImageSaver::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }
}

std::vector<SaveCounts> LiveImageSaver::takeIntervalCounts() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<SaveCounts> out = interval_counts_;
    interval_counts_.assign(stations_.size(), SaveCounts{});
    return out;
}

std::vector<SaveCounts> LiveImageSaver::totalCounts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_counts_;
}

void LiveImageSaver::writerLoop() {
    namespace fs = std::filesystem;
    for (;;) {
        SaveJob job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            in_flight_ = 0;
            cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                if (stopping_) break;
                continue;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
            queued_bytes_ -= job.bytes;
            in_flight_ = job.files.size();
            queued_count_ -= in_flight_;
        }

        StationSaveState& st = stations_[job.station_index];

        const auto count = job.files.size();
        Status status;
        bool measured = true;
        std::size_t attempted = 0;
        for (auto& file : job.files) {
            std::error_code ec;
            const auto path = fs::u8path(file.path);
            // 同名文件不能在回滚时误删。
            if (count > 1 && (fs::exists(path, ec) || ec)) {
                status = {StatusCode::kAlreadyExists, "cannot create " + file.path};
                break;
            }
            status = writer_(file.path, job.images[attempted++]);
            if (!status.ok()) break;
            if (on_file) {
                file.bytes = fs::file_size(path, ec);
                if (ec) {
                    measured = false;
                    if (count > 1) {
                        status = {StatusCode::kUnavailable, ec.message()};
                        break;
                    }
                }
            }
        }
        if (!status.ok() && count > 1) {
            for (std::size_t i = 0; i < attempted; ++i) {
                std::error_code ec;
                auto path = fs::u8path(job.files[i].path);
                if (fs::is_regular_file(path, ec)) fs::remove(path, ec);
                if (ec && on_error_) on_error_(st.station_id, ec.message());
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto* stats :
                 {&interval_counts_[job.station_index], &total_counts_[job.station_index]}) {
                if (status.ok())
                    stats->saved += count;
                else
                    stats->dropped += count;
            }
        }
        if (!status.ok()) {
            if (on_error_) on_error_(st.station_id, status.message());
            continue;
        }
        if (on_file && measured) on_file(job.station_index, job.seq, job.files);
        if (st.max_files <= 0) continue;
        st.tracked_count += count;
        st.tracked_files.push_back(std::move(job.files));
        while (st.tracked_files.size() > 1 &&
               st.tracked_count > static_cast<std::size_t>(st.max_files)) {
            auto& oldest = st.tracked_files.front();
            bool removed = true;
            for (auto& file : oldest) {
                std::error_code ec;
                bool erased = fs::remove(fs::u8path(file.path), ec);
                if (ec || (!erased && oldest.size() == 1)) removed = false;
                if (ec && on_error_) on_error_(st.station_id, ec.message());
                file.bytes = 0;
            }
            if (removed && on_file) on_file(job.station_index, 0, oldest);
            st.tracked_count -= oldest.size();
            st.tracked_files.pop_front();
        }
    }
}

}  // namespace cli
}  // namespace oi
