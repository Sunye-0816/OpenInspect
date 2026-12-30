// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的厂商 GenTL 驱动：导出 GenTL 标准的函数，后面接的是模拟相机。没有相机、没有厂商软件的机器
// 也能把 acquire.gentl 从头跑到尾。只给测试用，不安装。
//
// 真的驱动碰到不按标准用的程序会崩溃或者卡住，这里都查出来记成 misuse：先关了外层、没收回缓冲区
// 就关流、同时更新两次列表、还回去的缓冲区又用、关掉以后又打开，等等。
//
// 图像第 x 列第 y 行的值是 (x + y + 相机的帧数) & 255，16 位的在高位。
#include "fake_gentl.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "fake_genicam.h"
#include "gentl_api.h"

namespace {

using namespace fake_genicam;
using namespace oi::acquire_gentl::gentl;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kXml = 0x8000;
constexpr std::uint32_t kPixelFormatMono16 = 0x01100007;

struct Camera;

struct Buffer {
    std::vector<std::uint8_t> own;
    std::uint8_t* memory = nullptr;
    std::size_t size = 0;
    enum class Where { kNew, kInput, kOutput, kUser } where = Where::kNew;
    // 装着的那一帧
    std::uint64_t block = 0;
    std::uint64_t timestamp = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t format = 0;
    std::uint64_t filled = 0;
    std::int64_t payload_type = 1;
    bool incomplete = false;
};

struct StreamState {
    Camera* camera = nullptr;
    std::vector<std::unique_ptr<Buffer>> buffers;
    std::deque<Buffer*> input;
    std::deque<Buffer*> output;
    bool event = false;
    bool acquiring = false;
    int kills = 0;
    int polls = 0;
};

struct Camera {
    int index = 0;
    int itf = 0;
    bool present = true;
    std::string vendor;
    std::string model;
    std::string serial;
    std::string id;  // 驱动给的 ID
    std::string xml_file;
    std::map<std::string, std::int64_t> knobs;
    std::map<std::string, std::int64_t> counters;
    std::vector<std::uint8_t> memory;
    std::size_t xml_size = 0;
    bool open = false;
    std::unique_ptr<StreamState> stream;
    bool acquiring = false;
    std::uint64_t next_block = 0;
    Clock::time_point next_frame{};

    std::int64_t knob(const char* key) const {
        const auto it = knobs.find(key);
        return it != knobs.end() ? it->second : 0;
    }
    template <typename T>
    T read(std::uint32_t at) const {
        T value;
        std::memcpy(&value, memory.data() + at, sizeof(value));
        return value;
    }
    template <typename T>
    void write(std::uint32_t at, T value) {
        std::memcpy(memory.data() + at, &value, sizeof(value));
    }
    bool answers() const { return present && knob("silent") == 0; }
};

struct Interface {
    std::string id;
    std::string type;
    bool open = false;
    std::vector<Camera*> list;  // 上次更新时看到的
};

struct State {
    std::mutex mutex;
    std::condition_variable changed;
    std::string tl_vendor;
    std::map<std::string, std::int64_t> knobs;
    std::vector<std::unique_ptr<Camera>> cameras;
    std::vector<std::unique_ptr<Interface>> interfaces;
    bool initialized = false;
    bool closed = false;  // 关过就再也打不开
    bool tl_open = false;
    bool updating = false;
    std::int64_t updates = 0;
    std::int64_t misuse = 0;
    Error last_error = kSuccess;
    std::string last_text;

    std::int64_t knob(const char* key) const {
        const auto it = knobs.find(key);
        return it != knobs.end() ? it->second : 0;
    }
};

State g_state;

using Lock = std::unique_lock<std::mutex>;

Error fail(Error code, const std::string& text) {
    g_state.last_error = code;
    g_state.last_text = text;
    return code;
}

Error misuse(Error code, const std::string& text) {
    ++g_state.misuse;
    std::cerr << "fake GenTL producer: " << text << "\n";
    return fail(code, text);
}

// 句柄就是对象的地址，不认识的地址不去碰。
Interface* asInterface(Handle handle) {
    for (const auto& itf : g_state.interfaces) {
        if (itf.get() == handle && itf->open) return itf.get();
    }
    misuse(kInvalidHandle, "the interface is not open");
    return nullptr;
}

Camera* asCamera(Handle handle) {
    for (const auto& camera : g_state.cameras) {
        if (camera.get() == handle && camera->open) return camera.get();
    }
    misuse(kInvalidHandle, "the camera is not open");
    return nullptr;
}

StreamState* asStream(Handle handle) {
    for (const auto& camera : g_state.cameras) {
        if (camera->stream && camera->stream.get() == handle) return camera->stream.get();
    }
    misuse(kInvalidHandle, "the stream is not open");
    return nullptr;
}

Buffer* asBuffer(const StreamState& stream, Handle handle) {
    for (const auto& buffer : stream.buffers) {
        if (buffer.get() == handle) return buffer.get();
    }
    misuse(kInvalidHandle, "unknown buffer");
    return nullptr;
}

Error giveText(const std::string& text, char* data, std::size_t* size) {
    const std::size_t need = text.size() + 1;
    if (data == nullptr) {
        *size = need;
        return kSuccess;
    }
    if (*size < need) return fail(kBufferTooSmall, "the buffer is too small");
    std::memcpy(data, text.c_str(), need);
    *size = need;
    return kSuccess;
}

Error giveText(const std::string& text, DataType* type, void* data, std::size_t* size) {
    if (type != nullptr) *type = kTypeString;
    return giveText(text, static_cast<char*>(data), size);
}

template <typename T>
Error giveNumber(DataType kind, T value, DataType* type, void* data, std::size_t* size) {
    if (type != nullptr) *type = kind;
    if (data != nullptr) {
        if (*size < sizeof(value)) return fail(kBufferTooSmall, "the buffer is too small");
        std::memcpy(data, &value, sizeof(value));
    }
    *size = sizeof(value);
    return kSuccess;
}

// 把描述文件包成不压缩的 zip。
std::string zipped(const std::string& xml) {
    const std::string name = "Fake.xml";
    std::string out;
    const auto put = [&out](std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 255U));
    };
    const auto size = static_cast<std::uint32_t>(xml.size());
    const auto name_size = static_cast<std::uint32_t>(name.size());
    put(0x04034B50, 4);
    for (const std::uint32_t half : {20U, 0U, 0U, 0U, 0U}) put(half, 2);
    for (const std::uint32_t word : {0U, size, size}) put(word, 4);
    put(name_size, 2);
    put(0, 2);
    out += name + xml;
    const auto directory = static_cast<std::uint32_t>(out.size());
    put(0x02014B50, 4);
    for (const std::uint32_t half : {20U, 20U, 0U, 0U, 0U, 0U}) put(half, 2);
    for (const std::uint32_t word : {0U, size, size}) put(word, 4);
    for (const std::uint32_t half : {name_size, 0U, 0U, 0U, 0U}) put(half, 2);
    put(0, 4);
    put(0, 4);
    out += name;
    const auto directory_size = static_cast<std::uint32_t>(out.size()) - directory;
    put(0x06054B50, 4);
    for (const std::uint32_t half : {0U, 0U, 1U, 1U}) put(half, 2);
    put(directory_size, 4);
    put(directory, 4);
    put(0, 2);
    return out;
}

std::string cameraXml() {
    return makeXml("FakeGentl",
                   {{"Mono8", kPixelFormatMono8}, {"Mono16", kPixelFormatMono16}, {"YUV", 1}});
}

// 描述文件放进寄存器，长度不是 4 的倍数，驱动一次读不了时要补齐了读。
void storeXml(Camera* camera) {
    std::string content = cameraXml();
    if (camera->knob("xml") == 1) content = zipped(content);
    if (camera->knob("xml") == 4) content = "<not a camera description";
    if (content.size() % 4 == 0) content.push_back('\0');
    camera->xml_size = content.size();
    camera->memory.resize(kXml + (content.size() + 3) / 4 * 4);
    std::memcpy(camera->memory.data() + kXml, content.data(), content.size());
}

std::uint32_t sampleBytes(std::uint32_t format) { return format == kPixelFormatMono16 ? 2 : 1; }

void updatePayload(Camera* camera) {
    camera->write<std::uint32_t>(
        kPayloadSize, camera->read<std::uint32_t>(kWidth) * camera->read<std::uint32_t>(kHeight) *
                          sampleBytes(camera->read<std::uint32_t>(kPixelFormat)));
}

void initRegisters(Camera* camera) {
    camera->memory.assign(kXml, 0);
    const auto text = [camera](std::uint32_t at, const std::string& value) {
        std::memcpy(camera->memory.data() + at, value.data(),
                    std::min<std::size_t>(value.size(), 63));
    };
    text(kVendorName, camera->vendor);
    text(kModelName, camera->model);
    text(kSerialNumber, camera->serial);
    camera->write<std::uint32_t>(0, 0x00020000);
    camera->write<std::uint32_t>(kWidth, 64);
    camera->write<std::uint32_t>(kHeight, 48);
    camera->write<std::uint32_t>(kPixelFormat, kPixelFormatMono8);
    camera->write<float>(kFrameRate, 200.0F);
    camera->write<float>(kExposureTime, 5000.0F);
    camera->write<std::uint32_t>(kGainRegister, 240);
    updatePayload(camera);
    storeXml(camera);
}

bool takeOne(Camera* camera, const char* key) {
    if (camera->knob(key) <= 0) return false;
    --camera->knobs[key];
    return true;
}

// 相机出一帧，放进一个空的缓冲区；没有空的就丢掉，帧号照样往后数。
void addFrame(Camera* camera) {
    const std::uint64_t block = camera->next_block++;
    if (takeOne(camera, "skip_frames") || !camera->stream || !camera->stream->acquiring ||
        camera->stream->input.empty()) {
        return;
    }
    StreamState& stream = *camera->stream;
    Buffer& buffer = *stream.input.front();
    buffer.block = block;
    buffer.timestamp = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
    buffer.width = camera->read<std::uint32_t>(kWidth);
    buffer.height = camera->read<std::uint32_t>(kHeight);
    buffer.format = camera->knob("format") != 0 ? static_cast<std::uint32_t>(camera->knob("format"))
                                                : camera->read<std::uint32_t>(kPixelFormat);
    buffer.payload_type =
        camera->knobs.count("payload_type") > 0 ? camera->knob("payload_type") : 1;
    buffer.incomplete = takeOne(camera, "incomplete_frames");

    const std::size_t sample = sampleBytes(buffer.format);
    const std::size_t row =
        buffer.width * sample + static_cast<std::size_t>(camera->knob("padding"));
    const auto offset = static_cast<std::size_t>(camera->knob("offset"));
    buffer.filled = offset + row * buffer.height;
    if (buffer.filled > buffer.size) return;  // 缓冲区不够大，丢掉
    std::memset(buffer.memory, 0xEE, buffer.size);
    for (std::uint32_t y = 0; y < buffer.height; ++y) {
        for (std::uint32_t x = 0; x < buffer.width; ++x) {
            std::uint8_t* pixel = buffer.memory + offset + y * row + x * sample;
            std::fill_n(pixel, sample - 1, std::uint8_t{0});
            pixel[sample - 1] = static_cast<std::uint8_t>(x + y + block);
        }
    }
    if (takeOne(camera, "short_frames")) buffer.filled -= row;
    stream.input.pop_front();
    buffer.where = Buffer::Where::kOutput;
    stream.output.push_back(&buffer);
}

// 自由运行时按帧率出图。返回下一帧什么时候到。
Clock::time_point produce(Camera* camera, Clock::time_point now) {
    if (!camera->answers() || !camera->acquiring ||
        camera->read<std::uint32_t>(kTriggerMode) != 0) {
        return Clock::time_point::max();
    }
    const auto period = std::chrono::nanoseconds(
        static_cast<std::int64_t>(1e9 / static_cast<double>(camera->read<float>(kFrameRate))));
    while (camera->next_frame <= now) {
        addFrame(camera);
        camera->next_frame += period;
    }
    return camera->next_frame;
}

Error checkAccess(const Camera& camera, std::uint64_t address, std::size_t size) {
    if (!camera.answers()) return fail(kIo, "the camera does not answer");
    if (address == 0 && camera.knob("no_register_zero") != 0) {
        return fail(kInvalidAddress, "no such register");
    }
    if (address + size > camera.memory.size()) return fail(kInvalidAddress, "no such register");
    if (camera.knob("max_read") != 0 &&
        (size > static_cast<std::size_t>(camera.knob("max_read")) || size % 4 != 0)) {
        return fail(kInvalidParameter, "the access is too large or not aligned");
    }
    return kSuccess;
}

void written(Camera* camera, std::uint64_t address) {
    switch (address) {
        case kWidth:
        case kHeight:
        case kPixelFormat:
            updatePayload(camera);
            break;
        case kAcquisitionStart:
            camera->acquiring = true;
            camera->next_block = 0;
            camera->next_frame = Clock::now();
            break;
        case kAcquisitionStop:
            camera->acquiring = false;
            break;
        case kTriggerSoftware:
            if (camera->acquiring && camera->read<std::uint32_t>(kTriggerMode) == 1) {
                addFrame(camera);
            }
            break;
        default:
            break;
    }
}

std::string percentEncoded(const std::string& path) {
    static const char* const kDigits = "0123456789ABCDEF";
    std::string out;
    for (const char c : path) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte >= 0x7F || c == '%') {
            out += '%';
            out += kDigits[byte >> 4U];
            out += kDigits[byte & 15U];
        } else {
            out += c == '\\' ? '/' : c;
        }
    }
    return out;
}

std::string hexText(std::uint64_t value) {
    static const char* const kDigits = "0123456789abcdef";
    std::string out;
    do {
        out.insert(out.begin(), kDigits[value & 15U]);
        value >>= 4U;
    } while (value != 0);
    return out;
}

std::vector<std::string> xmlUrls(const Camera& camera) {
    const std::string at = ";" + hexText(kXml) + ";" + hexText(camera.xml_size);
    switch (camera.knob("xml")) {
        case 1:
            return {"local:///Fake.zip" + at + "?SchemaVersion=1.1.0"};
        case 2:
            // Windows 上是 file:///C:/…，别的系统上路径自己以 / 开头
            return {(camera.xml_file.compare(0, 1, "/") == 0 ? "file://" : "file:///") +
                    percentEncoded(camera.xml_file) + "?SchemaVersion=1.1.0"};
        case 3:
            return {"http://example.com/Fake.xml", "Local:Fake.xml" + at};
        default:
            return {"Local:Fake.xml" + at};
    }
}

Error bufferNumber(const StreamState& stream, const Buffer& buffer, InfoCommand what,
                   DataType* type, void* data, std::size_t* size) {
    const Camera& camera = *stream.camera;
    const auto sized = [&](std::uint64_t value) {
        return giveNumber(kTypeSize, static_cast<std::size_t>(value), type, data, size);
    };
    const auto big = [&](std::uint64_t value) {
        return giveNumber(kTypeUint64, value, type, data, size);
    };
    const auto flag = [&](bool value) {
        return giveNumber(kTypeBool8, static_cast<Bool8>(value ? 1 : 0), type, data, size);
    };
    const bool bare = camera.knob("bare") != 0;
    switch (what) {
        case kBufferBase:
            return giveNumber(kTypePtr, static_cast<void*>(buffer.memory), type, data, size);
        case kBufferSize:
            return sized(buffer.size);
        case kBufferSizeFilled:
            return sized(buffer.filled);
        case kBufferIsIncomplete:
            return flag(buffer.incomplete);
        case kBufferTimestampNs:
            if (camera.itf != 1) break;  // 网口的只给计数，要按频率换算
            return big(buffer.timestamp);
        case kBufferTimestamp:
            return big(buffer.timestamp / 8);  // 125 MHz
        case kBufferFrameId:
            if (camera.knob("no_frame_id") != 0) break;
            if (camera.knob("same_frame_id") != 0) return big(0);
            return big(buffer.block + static_cast<std::uint64_t>(camera.knob("first_id")));
        case kBufferWidth:
            if (!bare) return sized(buffer.width);
            break;
        case kBufferHeight:
            if (!bare) return sized(buffer.height);
            break;
        case kBufferXPadding:
            return sized(static_cast<std::uint64_t>(camera.knob("padding")));
        case kBufferImageOffset:
            return sized(static_cast<std::uint64_t>(camera.knob("offset")));
        case kBufferImagePresent:
            return flag(true);
        case kBufferPayloadType:
            if (!bare) return sized(static_cast<std::uint64_t>(buffer.payload_type));
            break;
        case kBufferPixelFormat:
            if (!bare) return big(buffer.format);
            break;
        case kBufferPixelFormatNamespace:
            if (!bare) return big(kPixelFormatPfnc32);
            break;
        default:
            break;
    }
    return fail(kNotAvailable, "the information is not available");
}

}  // namespace

// ---- GenTL 的函数。类型在文件末尾和 gentl_api.h 对一遍。

extern "C" {

Error GCInitLib() {
    const Lock lock(g_state.mutex);
    if (g_state.knob("init_error") != 0) {
        return fail(static_cast<Error>(g_state.knob("init_error")), "no license for this driver");
    }
    if (g_state.initialized) return misuse(kResourceInUse, "GCInitLib called twice");
    if (g_state.closed) return misuse(kError, "this driver cannot be opened again");
    g_state.initialized = true;
    return kSuccess;
}

Error GCCloseLib() {
    const Lock lock(g_state.mutex);
    if (!g_state.initialized) return misuse(kNotInitialized, "GCCloseLib without GCInitLib");
    if (g_state.tl_open) return misuse(kResourceInUse, "GCCloseLib while the TL is open");
    g_state.initialized = false;
    g_state.closed = g_state.knob("can_reopen") == 0;
    return kSuccess;
}

Error GCGetLastError(Error* code, char* text, std::size_t* size) {
    const Lock lock(g_state.mutex);
    *code = g_state.last_error;
    return giveText(g_state.last_text, text, size);
}

Error TLOpen(Handle* tl) {
    const Lock lock(g_state.mutex);
    if (!g_state.initialized) return misuse(kNotInitialized, "TLOpen without GCInitLib");
    if (g_state.tl_open) return misuse(kResourceInUse, "TLOpen called twice");
    g_state.tl_open = true;
    *tl = &g_state;
    return kSuccess;
}

Error TLClose(Handle /*tl*/) {
    const Lock lock(g_state.mutex);
    for (const auto& itf : g_state.interfaces) {
        if (itf->open) return misuse(kResourceInUse, "TLClose while an interface is open");
    }
    g_state.tl_open = false;
    return kSuccess;
}

Error TLGetInfo(Handle /*tl*/, InfoCommand what, DataType* type, void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    if (what != kTlVendor) return fail(kNotImplemented, "unknown information");
    return giveText(g_state.tl_vendor, type, data, size);
}

Error TLUpdateInterfaceList(Handle /*tl*/, Bool8* changed, std::uint64_t /*timeout_ms*/) {
    const Lock lock(g_state.mutex);
    if (g_state.knob("list_error") != 0) {
        return fail(static_cast<Error>(g_state.knob("list_error")), "the driver is broken");
    }
    if (g_state.interfaces.empty()) {
        for (const auto& [id, type] : std::vector<std::pair<std::string, std::string>>{
                 {"eth0", "GEV"}, {"usb", "U3V"}, {"eth1", "GEV"}, {"grabber", "Custom"}}) {
            g_state.interfaces.push_back(std::make_unique<Interface>());
            g_state.interfaces.back()->id = id;
            g_state.interfaces.back()->type = type;
        }
    }
    if (changed != nullptr) *changed = 0;
    return kSuccess;
}

Error TLGetNumInterfaces(Handle /*tl*/, std::uint32_t* count) {
    const Lock lock(g_state.mutex);
    *count = static_cast<std::uint32_t>(g_state.interfaces.size());
    return kSuccess;
}

Error TLGetInterfaceID(Handle /*tl*/, std::uint32_t index, char* id, std::size_t* size) {
    const Lock lock(g_state.mutex);
    if (index >= g_state.interfaces.size()) return fail(kInvalidIndex, "no such interface");
    return giveText(g_state.interfaces[index]->id, id, size);
}

Error TLGetInterfaceInfo(Handle /*tl*/, const char* id, InfoCommand what, DataType* type,
                         void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    for (const auto& itf : g_state.interfaces) {
        if (itf->id == id && what == kInterfaceTlType) {
            return giveText(itf->type, type, data, size);
        }
    }
    return fail(kInvalidId, "no such interface");
}

Error TLOpenInterface(Handle /*tl*/, const char* id, Handle* itf) {
    const Lock lock(g_state.mutex);
    for (const auto& known : g_state.interfaces) {
        if (known->id != id) continue;
        if (known->open) return misuse(kResourceInUse, "the interface is already open");
        if (known->type == "U3V" && g_state.knob("interface_error") != 0) {
            return fail(static_cast<Error>(g_state.knob("interface_error")), "no USB driver");
        }
        known->open = true;
        *itf = known.get();
        return kSuccess;
    }
    return fail(kInvalidId, "no such interface");
}

Error IFClose(Handle handle) {
    const Lock lock(g_state.mutex);
    Interface* itf = asInterface(handle);
    if (itf == nullptr) return kInvalidHandle;
    for (const auto& camera : g_state.cameras) {
        const bool here =
            std::find(itf->list.begin(), itf->list.end(), camera.get()) != itf->list.end();
        if (camera->open && here &&
            camera->counters["opened_on"] == static_cast<std::int64_t>(itf->id == "eth1")) {
            return misuse(kResourceInUse, "IFClose while a camera is open");
        }
    }
    itf->open = false;
    itf->list.clear();
    return kSuccess;
}

Error IFUpdateDeviceList(Handle handle, Bool8* changed, std::uint64_t /*timeout_ms*/) {
    Lock lock(g_state.mutex);
    Interface* itf = asInterface(handle);
    if (itf == nullptr) return kInvalidHandle;
    if (g_state.updating) return misuse(kResourceInUse, "two updates at the same time");
    g_state.updating = true;
    ++g_state.updates;
    lock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    lock.lock();
    g_state.updating = false;
    itf->list.clear();
    for (const auto& camera : g_state.cameras) {
        if (!camera->present) continue;
        const bool visible =
            (camera->itf == 0 && itf->id == "eth0") || (camera->itf == 1 && itf->id == "usb") ||
            (camera->itf == 2 && itf->type == "GEV") || (camera->itf == 3 && itf->id == "grabber");
        if (visible) itf->list.push_back(camera.get());
    }
    if (changed != nullptr) *changed = 1;
    return kSuccess;
}

Error IFGetNumDevices(Handle handle, std::uint32_t* count) {
    const Lock lock(g_state.mutex);
    const Interface* itf = asInterface(handle);
    if (itf == nullptr) return kInvalidHandle;
    *count = static_cast<std::uint32_t>(itf->list.size());
    return kSuccess;
}

Error IFGetDeviceID(Handle handle, std::uint32_t index, char* id, std::size_t* size) {
    const Lock lock(g_state.mutex);
    const Interface* itf = asInterface(handle);
    if (itf == nullptr) return kInvalidHandle;
    if (index >= itf->list.size()) return fail(kInvalidIndex, "no such camera");
    return giveText(itf->list[index]->id, id, size);
}

Error IFGetDeviceInfo(Handle handle, const char* id, InfoCommand what, DataType* type, void* data,
                      std::size_t* size) {
    const Lock lock(g_state.mutex);
    const Interface* itf = asInterface(handle);
    if (itf == nullptr) return kInvalidHandle;
    for (const Camera* camera : itf->list) {
        if (camera->id != id) continue;
        switch (what) {
            case kDeviceVendor:
                return giveText(camera->vendor, type, data, size);
            case kDeviceModel:
                return giveText(camera->model, type, data, size);
            case kDeviceSerialNumber:
                if (camera->serial.empty()) return fail(kNotImplemented, "no serial number");
                return giveText(camera->serial, type, data, size);
            case kDeviceTlType:
                return giveText(itf->type, type, data, size);
            case kDeviceAccessStatus: {
                std::int64_t access = camera->knob("access");
                if (access == 0) access = camera->open ? 5 : 1;
                return giveNumber(static_cast<DataType>(5), static_cast<std::int32_t>(access), type,
                                  data, size);
            }
            default:
                return fail(kNotImplemented, "unknown information");
        }
    }
    return fail(kInvalidId, "no such camera");
}

Error IFOpenDevice(Handle handle, const char* id, std::int32_t access, Handle* device) {
    const Lock lock(g_state.mutex);
    const Interface* itf = asInterface(handle);
    if (itf == nullptr) return kInvalidHandle;
    for (Camera* camera : itf->list) {
        if (camera->id != id) continue;
        if (!camera->present) return fail(kNotAvailable, "the camera is gone");
        if (camera->knob("open_error") != 0) {
            return fail(static_cast<Error>(camera->knob("open_error")), "cannot open the camera");
        }
        if (access == kAccessExclusive && camera->knob("no_exclusive") != 0) {
            return fail(kNotImplemented, "exclusive access is not supported");
        }
        if (camera->open) return misuse(kResourceInUse, "the camera is already open");
        camera->open = true;
        camera->counters["opened_on"] = itf->id == "eth1" ? 1 : 0;
        camera->counters["exclusive"] = access == kAccessExclusive ? 1 : 0;
        ++camera->counters["opens"];
        *device = camera;
        return kSuccess;
    }
    return fail(kInvalidId, "no such camera");
}

Error DevClose(Handle handle) {
    const Lock lock(g_state.mutex);
    Camera* camera = asCamera(handle);
    if (camera == nullptr) return kInvalidHandle;
    if (camera->stream) return misuse(kResourceInUse, "DevClose while the stream is open");
    camera->open = false;
    return kSuccess;
}

Error DevGetPort(Handle handle, Handle* port) {
    const Lock lock(g_state.mutex);
    Camera* camera = asCamera(handle);
    if (camera == nullptr) return kInvalidHandle;
    *port = camera;
    return kSuccess;
}

Error DevGetInfo(Handle handle, InfoCommand what, DataType* type, void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    if (asCamera(handle) == nullptr) return kInvalidHandle;
    if (what != kDeviceTimestampFrequency) return fail(kNotImplemented, "unknown information");
    return giveNumber(kTypeUint64, std::uint64_t{125'000'000}, type, data, size);
}

Error DevGetDataStreamID(Handle handle, std::uint32_t index, char* id, std::size_t* size) {
    const Lock lock(g_state.mutex);
    if (asCamera(handle) == nullptr) return kInvalidHandle;
    if (index != 0) return fail(kInvalidIndex, "no such stream");
    return giveText("Stream0", id, size);
}

Error DevOpenDataStream(Handle handle, const char* id, Handle* stream) {
    const Lock lock(g_state.mutex);
    Camera* camera = asCamera(handle);
    if (camera == nullptr) return kInvalidHandle;
    if (std::string(id) != "Stream0") return fail(kInvalidId, "no such stream");
    if (camera->stream) return misuse(kResourceInUse, "the stream is already open");
    camera->stream = std::make_unique<StreamState>();
    camera->stream->camera = camera;
    *stream = camera->stream.get();
    return kSuccess;
}

Error GCReadPort(Handle port, std::uint64_t address, void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    const Camera* camera = asCamera(port);
    if (camera == nullptr) return kInvalidHandle;
    const Error code = checkAccess(*camera, address, *size);
    if (code == kSuccess) std::memcpy(data, camera->memory.data() + address, *size);
    return code;
}

Error GCWritePort(Handle port, std::uint64_t address, const void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    Camera* camera = asCamera(port);
    if (camera == nullptr) return kInvalidHandle;
    const Error code = checkAccess(*camera, address, *size);
    if (code != kSuccess) return code;
    std::memcpy(camera->memory.data() + address, data, *size);
    written(camera, address);
    g_state.changed.notify_all();
    return kSuccess;
}

Error GCGetNumPortURLs(Handle port, std::uint32_t* count) {
    const Lock lock(g_state.mutex);
    const Camera* camera = asCamera(port);
    if (camera == nullptr) return kInvalidHandle;
    if (g_state.knob("vendor_only") != 0) return fail(kNotImplemented, "not implemented");
    *count = static_cast<std::uint32_t>(xmlUrls(*camera).size());
    return kSuccess;
}

Error GCGetPortURLInfo(Handle port, std::uint32_t index, InfoCommand what, DataType* type,
                       void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    const Camera* camera = asCamera(port);
    if (camera == nullptr) return kInvalidHandle;
    const std::vector<std::string> urls = xmlUrls(*camera);
    if (what != kUrlUrl || index >= urls.size()) return fail(kInvalidIndex, "no such URL");
    return giveText(urls[index], type, data, size);
}

Error GCGetPortURL(Handle port, char* url, std::size_t* size) {
    const Lock lock(g_state.mutex);
    const Camera* camera = asCamera(port);
    if (camera == nullptr) return kInvalidHandle;
    return giveText(xmlUrls(*camera).front(), url, size);
}

Error DSGetInfo(Handle handle, InfoCommand what, DataType* type, void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    if (asStream(handle) == nullptr) return kInvalidHandle;
    const auto payload = static_cast<std::size_t>(g_state.knob("stream_payload"));
    switch (what) {
        case kStreamDefinesPayloadSize:
            return giveNumber(kTypeBool8, static_cast<Bool8>(payload != 0 ? 1 : 0), type, data,
                              size);
        case kStreamPayloadSize:
            return giveNumber(kTypeSize, payload, type, data, size);
        case kStreamMinBuffers:
            return giveNumber(kTypeSize, static_cast<std::size_t>(g_state.knob("min_buffers")),
                              type, data, size);
        case kStreamBufferAlignment:
            return giveNumber(kTypeSize, std::size_t{256}, type, data, size);
        default:
            return fail(kNotImplemented, "unknown information");
    }
}

Error DSAnnounceBuffer(Handle handle, void* memory, std::size_t size, void* /*user*/,
                       Handle* buffer) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    if (reinterpret_cast<std::uintptr_t>(memory) % 256 != 0) {
        return misuse(kInvalidParameter, "the buffer is not aligned");
    }
    stream->buffers.push_back(std::make_unique<Buffer>());
    stream->buffers.back()->memory = static_cast<std::uint8_t*>(memory);
    stream->buffers.back()->size = size;
    *buffer = stream->buffers.back().get();
    return kSuccess;
}

Error DSAllocAndAnnounceBuffer(Handle handle, std::size_t size, void* /*user*/, Handle* buffer) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    if (g_state.knob("no_alloc") != 0) return fail(kNotImplemented, "not implemented");
    stream->buffers.push_back(std::make_unique<Buffer>());
    Buffer& added = *stream->buffers.back();
    added.own.resize(size);
    added.memory = added.own.data();
    added.size = size;
    *buffer = &added;
    return kSuccess;
}

Error DSRevokeBuffer(Handle handle, Handle buffer, void** /*memory*/, void** /*user*/) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    const Buffer* known = asBuffer(*stream, buffer);
    if (known == nullptr) return kInvalidHandle;
    if (stream->acquiring) return misuse(kBusy, "DSRevokeBuffer while acquiring");
    if (known->where == Buffer::Where::kInput || known->where == Buffer::Where::kOutput) {
        return misuse(kBusy, "DSRevokeBuffer of a queued buffer");
    }
    stream->buffers.erase(std::find_if(stream->buffers.begin(), stream->buffers.end(),
                                       [known](const auto& item) { return item.get() == known; }));
    return kSuccess;
}

Error DSQueueBuffer(Handle handle, Handle buffer) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    Buffer* known = asBuffer(*stream, buffer);
    if (known == nullptr) return kInvalidHandle;
    if (known->where == Buffer::Where::kInput || known->where == Buffer::Where::kOutput) {
        return misuse(kInvalidBuffer, "DSQueueBuffer of a queued buffer");
    }
    known->where = Buffer::Where::kInput;
    stream->input.push_back(known);
    return kSuccess;
}

Error DSFlushQueue(Handle handle, std::int32_t operation) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    if (operation != kQueueAllDiscard) return fail(kNotImplemented, "not implemented");
    stream->input.clear();
    stream->output.clear();
    for (const auto& buffer : stream->buffers) buffer->where = Buffer::Where::kNew;
    return kSuccess;
}

Error DSStartAcquisition(Handle handle, std::int32_t /*flags*/, std::uint64_t count) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    if (count != kInfinite) return misuse(kInvalidParameter, "a limited acquisition");
    if (stream->input.empty()) return misuse(kInvalidBuffer, "no buffer is queued");
    stream->acquiring = true;
    return kSuccess;
}

Error DSStopAcquisition(Handle handle, std::int32_t /*flags*/) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    stream->acquiring = false;
    return kSuccess;
}

Error DSClose(Handle handle) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    if (!stream->buffers.empty()) misuse(kBusy, "DSClose with buffers that were not revoked");
    if (stream->event) misuse(kBusy, "DSClose while an event is registered");
    stream->camera->stream.reset();
    return kSuccess;
}

Error DSGetBufferInfo(Handle handle, Handle buffer, InfoCommand what, DataType* type, void* data,
                      std::size_t* size) {
    const Lock lock(g_state.mutex);
    const StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    const Buffer* known = asBuffer(*stream, buffer);
    if (known == nullptr) return kInvalidHandle;
    if (known->where != Buffer::Where::kUser) {
        return misuse(kInvalidBuffer, "DSGetBufferInfo of a buffer that was given back");
    }
    return bufferNumber(*stream, *known, what, type, data, size);
}

// 分成几块的图：第 0 块不是图，第 1 块是。
Error DSGetNumBufferParts(Handle handle, Handle /*buffer*/, std::uint32_t* count) {
    const Lock lock(g_state.mutex);
    if (asStream(handle) == nullptr) return kInvalidHandle;
    *count = 2;
    return kSuccess;
}

Error DSGetBufferPartInfo(Handle handle, Handle buffer, std::uint32_t index, InfoCommand what,
                          DataType* type, void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    const StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    const Buffer* known = asBuffer(*stream, buffer);
    if (known == nullptr) return kInvalidHandle;
    if (what == kPartDataType) {
        return giveNumber(kTypeSize, std::size_t{index == 1 ? 1U : 4U}, type, data, size);
    }
    const auto offset = static_cast<std::size_t>(stream->camera->knob("offset"));
    switch (what) {
        case kPartBase:
            return giveNumber(kTypePtr, static_cast<void*>(known->memory + offset), type, data,
                              size);
        case kPartDataSize:
            return giveNumber(kTypeSize, static_cast<std::size_t>(known->filled - offset), type,
                              data, size);
        case kPartDataFormat:
            return bufferNumber(*stream, *known, kBufferPixelFormat, type, data, size);
        case kPartDataFormatNamespace:
            return bufferNumber(*stream, *known, kBufferPixelFormatNamespace, type, data, size);
        case kPartWidth:
            return bufferNumber(*stream, *known, kBufferWidth, type, data, size);
        case kPartHeight:
            return bufferNumber(*stream, *known, kBufferHeight, type, data, size);
        case kPartXPadding:
            return bufferNumber(*stream, *known, kBufferXPadding, type, data, size);
        default:
            return fail(kNotAvailable, "the information is not available");
    }
}

Error GCRegisterEvent(Handle handle, std::int32_t event_id, Handle* event) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    if (event_id != kEventNewBuffer) return fail(kNotImplemented, "unknown event");
    if (stream->event) return misuse(kResourceInUse, "the event is already registered");
    stream->event = true;
    *event = stream;
    return kSuccess;
}

Error GCUnregisterEvent(Handle handle, std::int32_t /*event_id*/) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    stream->event = false;
    return kSuccess;
}

Error EventGetInfo(Handle handle, InfoCommand what, DataType* type, void* data, std::size_t* size) {
    const Lock lock(g_state.mutex);
    if (asStream(handle) == nullptr) return kInvalidHandle;
    if (what != kEventSizeMax) return fail(kNotImplemented, "unknown information");
    return giveNumber(kTypeSize, sizeof(NewBufferEvent), type, data, size);
}

Error EventKill(Handle handle) {
    const Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    ++stream->kills;
    g_state.changed.notify_all();
    return kSuccess;
}

Error EventGetData(Handle handle, void* data, std::size_t* size, std::uint64_t timeout_ms) {
    Lock lock(g_state.mutex);
    StreamState* stream = asStream(handle);
    if (stream == nullptr) return kInvalidHandle;
    if (g_state.knob("event_noise") != 0 && ++stream->polls % 5 == 0) {
        return fail(g_state.knob("event_noise") == 1 ? kAbort : kTimeout, "nothing yet");
    }
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (g_state.knob("event_error") != 0) {
            return fail(static_cast<Error>(g_state.knob("event_error")), "the driver failed");
        }
        if (stream->kills > 0) {
            --stream->kills;
            return fail(kAbort, "killed");
        }
        const auto next = produce(stream->camera, Clock::now());
        if (!stream->output.empty()) break;
        if (Clock::now() >= deadline) return fail(kTimeout, "no image yet");
        g_state.changed.wait_until(lock, std::min(deadline, next));
    }
    Buffer* buffer = stream->output.front();
    stream->output.pop_front();
    buffer->where = Buffer::Where::kUser;
    NewBufferEvent event;
    event.buffer = buffer;
    if (*size < sizeof(event)) return misuse(kBufferTooSmall, "the event buffer is too small");
    std::memcpy(data, &event, sizeof(event));
    *size = sizeof(event);
    // 只记第一帧，后续事件不能覆盖测试尚未读到的时刻。
    if (buffer->block == 0) {
        stream->camera->counters["first_event_ns"] =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
                .count();
    }
    return kSuccess;
}

}  // extern "C"

// ---- 给测试用的控制接口

namespace {

#define OI_SAME_TYPE(name) \
    static_assert(std::is_same<decltype(&::name), decltype(Api::name)>::value, #name)
OI_SAME_TYPE(GCReadPort);
OI_SAME_TYPE(GCGetPortURLInfo);
OI_SAME_TYPE(EventGetData);
OI_SAME_TYPE(IFOpenDevice);
OI_SAME_TYPE(IFGetDeviceInfo);
OI_SAME_TYPE(DSAnnounceBuffer);
OI_SAME_TYPE(DSGetBufferInfo);
OI_SAME_TYPE(DSGetBufferPartInfo);
OI_SAME_TYPE(DSRevokeBuffer);
#undef OI_SAME_TYPE

Camera* find(int camera) {
    return camera >= 0 && static_cast<std::size_t>(camera) < g_state.cameras.size()
               ? g_state.cameras[static_cast<std::size_t>(camera)].get()
               : nullptr;
}

void reset() {
    const Lock lock(g_state.mutex);
    g_state.cameras.clear();
    g_state.interfaces.clear();
    g_state.knobs.clear();
    g_state.tl_vendor = "Acme Vision GmbH";
    g_state.updates = 0;
    g_state.misuse = 0;
}

int plugCamera(int itf, const char* vendor, const char* model, const char* serial) {
    const Lock lock(g_state.mutex);
    auto camera = std::make_unique<Camera>();
    camera->index = static_cast<int>(g_state.cameras.size());
    camera->itf = itf;
    camera->vendor = vendor;
    camera->model = model;
    camera->serial = serial;
    camera->id = "FAKE::" + std::to_string(camera->index);
    if (itf != 1) camera->knobs["first_id"] = 1;  // 网口相机的帧号从 1 数，USB3 的从 0
    initRegisters(camera.get());
    g_state.cameras.push_back(std::move(camera));
    return g_state.cameras.back()->index;
}

void unplug(int camera) {
    const Lock lock(g_state.mutex);
    if (Camera* known = find(camera)) known->present = false;
    g_state.changed.notify_all();
}

void set(int camera, const char* key, std::int64_t value) {
    const Lock lock(g_state.mutex);
    if (Camera* known = find(camera)) {
        known->knobs[key] = value;
        if (std::string(key) == "xml") storeXml(known);
    } else {
        g_state.knobs[key] = value;
    }
    g_state.changed.notify_all();
}

void setText(int camera, const char* key, const char* value) {
    const Lock lock(g_state.mutex);
    const std::string name = key;
    if (Camera* known = find(camera)) {
        if (name == "xml_file") known->xml_file = value;
    } else if (name == "tl_vendor") {
        g_state.tl_vendor = value;
    }
}

std::int64_t get(int camera, const char* key) {
    const Lock lock(g_state.mutex);
    const std::string name = key;
    if (Camera* known = find(camera)) {
        if (name == "buffers") {
            return known->stream ? static_cast<std::int64_t>(known->stream->buffers.size()) : 0;
        }
        if (name == "streaming") return known->stream && known->stream->acquiring ? 1 : 0;
        return known->counters[name];
    }
    if (name == "misuse") return g_state.misuse;
    if (name == "loaded") return g_state.tl_open ? 1 : 0;
    if (name == "updates") return g_state.updates;
    if (name == "opened") {
        std::int64_t count = 0;
        for (const auto& itf : g_state.interfaces) count += itf->open ? 1 : 0;
        for (const auto& known : g_state.cameras) {
            count += (known->open ? 1 : 0) + (known->stream ? 1 : 0);
        }
        return count;
    }
    return -1;
}

}  // namespace

extern "C" const FakeGentl* oi_fake_gentl() {
    static const FakeGentl kApi = {reset, plugCamera, unplug, set, setText, get};
    return &kApi;
}
