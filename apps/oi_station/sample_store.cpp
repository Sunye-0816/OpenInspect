// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "sample_store.h"

#include <algorithm>
#include <utility>

namespace oi {
namespace station {

std::uint64_t sampleBytes(const Image& image) {
    if (image.empty()) return 0;
    return static_cast<std::uint64_t>(image.width) * static_cast<std::uint64_t>(image.height) *
           static_cast<std::uint64_t>(image.channels) *
           static_cast<std::uint64_t>(Image::bytesPerSample(image.depth));
}

SampleStore::SampleStore(std::size_t max_count, std::uint64_t max_bytes)
    : max_count_(max_count), max_bytes_(max_bytes) {}

Sample SampleStore::add(Sample sample) {
    const std::uint64_t bytes = sampleBytes(sample.image);
    std::lock_guard<std::mutex> lock(mutex_);
    while (!samples_.empty() &&
           (samples_.size() >= max_count_ || total_bytes_ + bytes > max_bytes_)) {
        total_bytes_ -= sampleBytes(samples_.front().image);
        samples_.pop_front();
    }
    sample.id = next_id_++;
    total_bytes_ += bytes;
    samples_.push_back(std::move(sample));
    return samples_.back();
}

bool SampleStore::find(std::uint64_t id, Sample* out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = std::find_if(samples_.begin(), samples_.end(),
                                 [id](const Sample& s) { return s.id == id; });
    if (it == samples_.end()) return false;
    *out = *it;
    return true;
}

std::vector<Sample> SampleStore::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::vector<Sample>(samples_.rbegin(), samples_.rend());
}

void SampleStore::remove(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = std::find_if(samples_.begin(), samples_.end(),
                                 [id](const Sample& s) { return s.id == id; });
    if (it == samples_.end()) return;
    total_bytes_ -= sampleBytes(it->image);
    samples_.erase(it);
}

std::uint64_t SampleStore::totalBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_bytes_;
}

}  // namespace station
}  // namespace oi
