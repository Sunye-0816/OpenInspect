// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "gentl_stream.h"

#include <arv.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

namespace oi {
namespace acquire_gentl {
namespace {

using camera_pixels::PixelFormat;

// 等事件时每隔这么久回来看一眼要不要停：有的驱动 EventKill 不管用。
constexpr std::uint64_t kEventTimeoutMs = 200;
// 事件的数据最多这么大，驱动说要更大时听它的。
constexpr std::size_t kMinEventSize = 256;

// PFNC 的编码换成像素格式。名字一样的，别处用 parsePixelFormat。
bool formatFromCode(std::uint64_t code, PixelFormat* out) {
    static const std::pair<std::uint64_t, PixelFormat> kFormats[] = {
        {ARV_PIXEL_FORMAT_MONO_8, PixelFormat::kMono8},
        {ARV_PIXEL_FORMAT_MONO_10, PixelFormat::kMono10},
        {ARV_PIXEL_FORMAT_MONO_12, PixelFormat::kMono12},
        {ARV_PIXEL_FORMAT_MONO_14, PixelFormat::kMono14},
        {ARV_PIXEL_FORMAT_MONO_16, PixelFormat::kMono16},
        {0x010A0046, PixelFormat::kMono10p},
        {0x010C0047, PixelFormat::kMono12p},
        {ARV_PIXEL_FORMAT_MONO_10_PACKED, PixelFormat::kMono10Packed},
        {ARV_PIXEL_FORMAT_MONO_12_PACKED, PixelFormat::kMono12Packed},
        {ARV_PIXEL_FORMAT_BAYER_RG_8, PixelFormat::kBayerRG8},
        {ARV_PIXEL_FORMAT_BAYER_GR_8, PixelFormat::kBayerGR8},
        {ARV_PIXEL_FORMAT_BAYER_GB_8, PixelFormat::kBayerGB8},
        {ARV_PIXEL_FORMAT_BAYER_BG_8, PixelFormat::kBayerBG8},
        {ARV_PIXEL_FORMAT_RGB_8_PACKED, PixelFormat::kRgb8},
        {ARV_PIXEL_FORMAT_BGR_8_PACKED, PixelFormat::kBgr8},
    };
    for (const auto& known : kFormats) {
        if (known.first == code) {
            *out = known.second;
            return true;
        }
    }
    return false;
}

std::string hex(std::uint64_t value) {
    static const char* const kDigits = "0123456789ABCDEF";
    std::string out;
    do {
        out.insert(out.begin(), kDigits[value & 15U]);
        value >>= 4U;
    } while (value != 0);
    return "0x" + out;
}

std::int64_t steadyNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 驱动给的宽、高，不像话的当成没给。
int dimension(std::uint64_t value) {
    return value <= static_cast<std::uint64_t>(std::numeric_limits<int>::max())
               ? static_cast<int>(value)
               : 0;
}

// 时钟读数换成纳秒，分两段算，免得乘的时候溢出。
std::uint64_t ticksToNs(std::uint64_t ticks, std::uint64_t frequency) {
    constexpr std::uint64_t kNs = 1'000'000'000;
    if (frequency == 0 || frequency > kNs * 16) return 0;
    return ticks / frequency * kNs + ticks % frequency * kNs / frequency;
}

}  // namespace

Stream::Stream(const DeviceModule& device) : device_(device), api_(device.api()) {}

Stream::~Stream() { stop(); }

InfoCall Stream::streamInfo(gentl::InfoCommand what) const {
    return [this, what](gentl::DataType* type, void* data, std::size_t* size) {
        return api_.DSGetInfo(stream_, what, type, data, size);
    };
}

InfoCall Stream::bufferInfo(gentl::Handle buffer, gentl::InfoCommand what) const {
    return [this, buffer, what](gentl::DataType* type, void* data, std::size_t* size) {
        return api_.DSGetBufferInfo(stream_, buffer, what, type, data, size);
    };
}

Status Stream::start(const StreamSettings& settings) {
    settings_ = settings;
    const Producer& producer = device_.producer();
    struct Undo {
        Stream* self;
        ~Undo() {
            if (self != nullptr) self->stop();
        }
    } undo{this};

    std::string id;
    if (!readText(
            [this](gentl::DataType* type, void* data, std::size_t* size) {
                *type = gentl::kTypeString;
                return api_.DevGetDataStreamID(device_.handle(), 0, static_cast<char*>(data), size);
            },
            &id)) {
        return {StatusCode::kUnavailable, "the vendor driver offers no image stream"};
    }
    gentl::Error code = api_.DevOpenDataStream(device_.handle(), id.c_str(), &stream_);
    if (code != gentl::kSuccess || stream_ == nullptr) {
        stream_ = nullptr;
        return producer.error(code, "open the image stream");
    }

    // 每张多大：驱动自己定的话听它的，否则用相机说的。
    std::uint64_t payload = settings.payload;
    std::uint64_t defined = 0;
    if (readNumber(streamInfo(gentl::kStreamDefinesPayloadSize), &defined) && defined != 0) {
        std::uint64_t size = 0;
        if (readNumber(streamInfo(gentl::kStreamPayloadSize), &size) && size != 0) payload = size;
    }
    if (payload == 0 || payload > std::numeric_limits<std::size_t>::max() / 2) {
        return {StatusCode::kInvalidArgument,
                "the camera reports an invalid payload size: " + std::to_string(payload)};
    }
    std::uint64_t min_buffers = 0;
    readNumber(streamInfo(gentl::kStreamMinBuffers), &min_buffers);
    const int count = std::max(settings.buffer_count, dimension(min_buffers));
    timestamp_frequency_ = 0;
    readNumber(
        [this](gentl::DataType* type, void* data, std::size_t* size) {
            return api_.DevGetInfo(device_.handle(), gentl::kDeviceTimestampFrequency, type, data,
                                   size);
        },
        &timestamp_frequency_);

    const Status st = announceBuffers(static_cast<std::size_t>(payload), count);
    if (!st.ok()) return st;

    code = api_.GCRegisterEvent(stream_, gentl::kEventNewBuffer, &event_);
    if (code != gentl::kSuccess || event_ == nullptr) {
        event_ = nullptr;
        return producer.error(code, "register for new images");
    }
    std::uint64_t event_size = 0;
    readNumber(
        [this](gentl::DataType* type, void* data, std::size_t* size) {
            return api_.EventGetInfo(event_, gentl::kEventSizeMax, type, data, size);
        },
        &event_size);
    event_size_ = std::max(
        kMinEventSize, static_cast<std::size_t>(std::min<std::uint64_t>(event_size, 1U << 20U)));

    code = api_.DSStartAcquisition(stream_, gentl::kStartDefault, gentl::kInfinite);
    if (code != gentl::kSuccess) return producer.error(code, "start receiving images");
    acquiring_ = true;

    stopping_ = false;
    failure_ = Status::Ok();
    thread_ = std::thread([this] { receive(); });
    undo.self = nullptr;
    return Status::Ok();
}

Status Stream::announceBuffers(std::size_t payload, int count) {
    const Producer& producer = device_.producer();
    std::uint64_t alignment = 0;
    readNumber(streamInfo(gentl::kStreamBufferAlignment), &alignment);
    if (alignment == 0 || alignment > 65536) alignment = 64;

    bool own_memory = false;
    for (int i = 0; i < count; ++i) {
        gentl::Handle buffer = nullptr;
        gentl::Error code = gentl::kNotImplemented;
        if (!own_memory) {
            code = api_.DSAllocAndAnnounceBuffer(stream_, payload, nullptr, &buffer);
            own_memory = code == gentl::kNotImplemented && i == 0;
        }
        if (own_memory) {
            const auto align = static_cast<std::size_t>(alignment);
            memory_.emplace_back(payload + align);
            std::uint8_t* memory = memory_.back().data();
            const std::size_t extra = reinterpret_cast<std::uintptr_t>(memory) % align;
            if (extra != 0) memory += align - extra;
            code = api_.DSAnnounceBuffer(stream_, memory, payload, nullptr, &buffer);
        }
        if (code != gentl::kSuccess || buffer == nullptr) {
            return producer.error(
                code, "allocate image buffers of " + std::to_string(payload) + " bytes");
        }
        buffers_.push_back(buffer);
        code = api_.DSQueueBuffer(stream_, buffer);
        if (code != gentl::kSuccess) return producer.error(code, "queue an image buffer");
    }
    return Status::Ok();
}

void Stream::stop() {
    if (thread_.joinable()) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        api_.EventKill(event_);
        thread_.join();
    }
    filled_.clear();
    if (stream_ == nullptr) return;

    if (acquiring_ && api_.DSStopAcquisition(stream_, gentl::kStopDefault) != gentl::kSuccess) {
        api_.DSStopAcquisition(stream_, gentl::kStopKill);
    }
    acquiring_ = false;
    if (event_ != nullptr) api_.GCUnregisterEvent(stream_, gentl::kEventNewBuffer);
    event_ = nullptr;
    api_.DSFlushQueue(stream_, gentl::kQueueAllDiscard);
    for (gentl::Handle buffer : buffers_) {
        void* memory = nullptr;
        void* user = nullptr;
        api_.DSRevokeBuffer(stream_, buffer, &memory, &user);
    }
    buffers_.clear();
    api_.DSClose(stream_);
    stream_ = nullptr;
    memory_.clear();  // 驱动关掉以后才能放
}

void Stream::receive() {
    Status failure;
    try {
        std::vector<unsigned char> data(event_size_);
        for (;;) {
            const std::int64_t begin = steadyNow();
            std::size_t size = data.size();
            const gentl::Error code =
                api_.EventGetData(event_, data.data(), &size, kEventTimeoutMs);
            const std::int64_t now = steadyNow();
            if (code != gentl::kSuccess && code != gentl::kTimeout && code != gentl::kAbort &&
                code != gentl::kNoData) {
                failure = {StatusCode::kUnavailable,
                           device_.producer().error(code, "receive images").message()};
            }
            gentl::NewBufferEvent event;
            if (code == gentl::kSuccess && size >= sizeof(event)) {
                std::memcpy(&event, data.data(), sizeof(event));
            }
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                if (stopping_) return;
                if (event.buffer != nullptr) filled_.push_back({event.buffer, now});
                if (!failure.ok()) failure_ = failure;
            }
            if (event.buffer != nullptr || !failure.ok()) arrived_.notify_one();
            if (!failure.ok()) return;
            // 没人要停却马上返回，说明驱动不肯等：歇一下，别把处理器占满。
            if (code != gentl::kSuccess && now - begin < 1'000'000) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    } catch (const std::exception& e) {
        const std::lock_guard<std::mutex> lock(mutex_);
        failure_ = {StatusCode::kInternal, e.what()};
        arrived_.notify_one();
    }
}

Status Stream::wait(std::chrono::steady_clock::time_point deadline, FilledBuffer* out) {
    std::unique_lock<std::mutex> lock(mutex_);
    arrived_.wait_until(lock, deadline, [this] { return !filled_.empty() || !failure_.ok(); });
    if (!filled_.empty()) {
        *out = filled_.front();
        filled_.pop_front();
        return Status::Ok();
    }
    if (!failure_.ok()) return failure_;
    return {StatusCode::kDeadlineExceeded, "timed out waiting for camera frame"};
}

void Stream::giveBack(const FilledBuffer& filled) { api_.DSQueueBuffer(stream_, filled.buffer); }

Status Stream::setFormat(std::uint64_t code, std::uint64_t name_space, ImageView* out) const {
    out->format = settings_.format;
    if (code == 0 ||
        (name_space != gentl::kPixelFormatGev && name_space != gentl::kPixelFormatPfnc32)) {
        return Status::Ok();
    }
    if (formatFromCode(code, &out->format)) return Status::Ok();
    return {StatusCode::kInvalidArgument,
            "the camera sends images in an unsupported pixel format (" + hex(code) + ")"};
}

Status Stream::viewPart(gentl::Handle buffer, ImageView* out) const {
    std::uint32_t count = 0;
    if (api_.DSGetNumBufferParts == nullptr || api_.DSGetBufferPartInfo == nullptr ||
        api_.DSGetNumBufferParts(stream_, buffer, &count) != gentl::kSuccess) {
        return {StatusCode::kInvalidArgument,
                "the camera sends multi-part images, but the vendor driver cannot split them"};
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto number = [&](gentl::InfoCommand what) {
            std::uint64_t value = 0;
            readNumber(
                [&](gentl::DataType* type, void* data, std::size_t* size) {
                    return api_.DSGetBufferPartInfo(stream_, buffer, i, what, type, data, size);
                },
                &value);
            return value;
        };
        if (number(gentl::kPartDataType) != gentl::kPart2dImage) continue;
        out->data = reinterpret_cast<const std::uint8_t*>(
            static_cast<std::uintptr_t>(number(gentl::kPartBase)));
        out->size = static_cast<std::size_t>(number(gentl::kPartDataSize));
        out->width = dimension(number(gentl::kPartWidth));
        out->height = dimension(number(gentl::kPartHeight));
        const int delivered = dimension(number(gentl::kPartDeliveredHeight));
        if (delivered > 0) out->height = std::min(out->height, delivered);
        out->stride = static_cast<std::size_t>(number(gentl::kPartXPadding));  // 先放着，view 再加
        return setFormat(number(gentl::kPartDataFormat), number(gentl::kPartDataFormatNamespace),
                         out);
    }
    return Status::Ok();
}

Status Stream::view(const FilledBuffer& filled, ImageView* out) const {
    *out = ImageView{};
    const gentl::Handle buffer = filled.buffer;
    const auto read = [&](gentl::InfoCommand what, std::uint64_t* value) {
        return readNumber(bufferInfo(buffer, what), value);
    };
    const auto number = [&](gentl::InfoCommand what, std::uint64_t fallback) {
        std::uint64_t value = fallback;
        return read(what, &value) ? value : fallback;
    };

    out->has_frame_id = read(gentl::kBufferFrameId, &out->frame_id);
    if (number(gentl::kBufferIsIncomplete, 0) != 0) return Status::Ok();
    const std::uint64_t payload_type = number(gentl::kBufferPayloadType, gentl::kPayloadUnknown);
    if (payload_type == gentl::kPayloadChunkOnly) return Status::Ok();

    ImageView image = *out;
    if (payload_type == gentl::kPayloadMultiPart) {
        const Status st = viewPart(buffer, &image);
        if (!st.ok()) return st;
        if (image.data == nullptr) return Status::Ok();
    } else if (payload_type == gentl::kPayloadUnknown || payload_type == gentl::kPayloadImage ||
               payload_type == gentl::kPayloadChunkData) {
        if (number(gentl::kBufferImagePresent, 1) == 0) return Status::Ok();
        std::uint64_t base = 0;
        std::uint64_t capacity = 0;
        if (!read(gentl::kBufferBase, &base) || !read(gentl::kBufferSize, &capacity)) {
            return {StatusCode::kInternal, "the vendor driver does not say where the image is"};
        }
        std::uint64_t filled_size = number(gentl::kBufferSizeFilled, 0);
        if (filled_size == 0 || filled_size > capacity) filled_size = capacity;
        const std::uint64_t offset = number(gentl::kBufferImageOffset, 0);
        if (base == 0 || offset >= filled_size) return Status::Ok();
        image.data =
            reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(base + offset));
        image.size = static_cast<std::size_t>(filled_size - offset);
        image.width = dimension(number(gentl::kBufferWidth, 0));
        image.height = dimension(number(gentl::kBufferHeight, 0));
        const int delivered = dimension(number(gentl::kBufferDeliveredHeight, 0));
        if (delivered > 0) image.height = std::min(image.height, delivered);
        image.stride = static_cast<std::size_t>(number(gentl::kBufferXPadding, 0));
        const Status st = setFormat(number(gentl::kBufferPixelFormat, 0),
                                    number(gentl::kBufferPixelFormatNamespace, 0), &image);
        if (!st.ok()) return st;
    } else {
        return {StatusCode::kInvalidArgument,
                "the camera sends data that is not a plain image (GenTL payload type " +
                    std::to_string(payload_type) + "); turn off image compression in the camera"};
    }
    if (image.width == 0) image.width = settings_.width;
    if (image.height == 0) image.height = settings_.height;

    std::size_t row_bytes = 0;
    const Status st =
        camera_pixels::validateDimensions(image.format, image.width, image.height, &row_bytes);
    if (!st.ok()) return st;
    if (image.stride > std::numeric_limits<std::size_t>::max() / 2 - row_bytes) return Status::Ok();
    image.stride += row_bytes;
    const auto rows = static_cast<std::size_t>(image.height);
    if (image.size < row_bytes || (image.size - row_bytes) / image.stride < rows - 1) {
        return Status::Ok();  // 数据不够一张图
    }

    std::uint64_t timestamp = number(gentl::kBufferTimestampNs, 0);
    if (timestamp == 0) {
        timestamp = ticksToNs(number(gentl::kBufferTimestamp, 0), timestamp_frequency_);
    }
    image.device_timestamp = timestamp;
    *out = image;
    return Status::Ok();
}

}  // namespace acquire_gentl
}  // namespace oi
