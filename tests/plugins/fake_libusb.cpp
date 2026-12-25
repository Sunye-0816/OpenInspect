// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的 libusb：实现 Aravis 和 acquire.aravis 用到的那些 libusb 函数，后面接的是模拟的 USB3
// Vision 相机，没有 USB 口的机器（CI、开发机）也能把真的 Aravis 和插件从头跑到尾。只给测试用，
// 不安装。
//
// 模拟相机照 USB3 Vision 的规定：
// - 控制口收发 GenCP 读写寄存器命令；寄存器里有启动寄存器（ABRM、SBRM、SIRM）、清单和一份
//   GenICam XML；
// - 数据口每帧依次发帧头、图像数据、帧尾，照 USB 批量传输的规矩分成一包一包给主机；
// - 主机来不及收时相机丢掉整帧，帧号照样往后数。
// 图像第 x 列第 y 行的值是 (x + y + 帧号) & 255。
#include "fake_libusb.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX  // libusb.h 会包含 windows.h
#endif
#endif
#include <libusb.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

// 寄存器地址
constexpr std::uint32_t kAbrmManufacturer = 0x0004;
constexpr std::uint32_t kAbrmModel = 0x0044;
constexpr std::uint32_t kAbrmSerial = 0x0144;
constexpr std::uint32_t kAbrmResponseTime = 0x01CC;
constexpr std::uint32_t kAbrmManifestAddress = 0x01D0;
constexpr std::uint32_t kAbrmSbrmAddress = 0x01D8;
constexpr std::uint32_t kSbrm = 0x1000;
constexpr std::uint32_t kSbrmMaxCommand = kSbrm + 0x14;
constexpr std::uint32_t kSbrmMaxAck = kSbrm + 0x18;
constexpr std::uint32_t kSbrmSirmAddress = kSbrm + 0x20;
constexpr std::uint32_t kSirm = 0x2000;
constexpr std::uint32_t kSirmInfo = kSirm + 0x00;
constexpr std::uint32_t kSirmControl = kSirm + 0x04;
constexpr std::uint32_t kSirmReqPayload = kSirm + 0x08;
constexpr std::uint32_t kSirmReqLeader = kSirm + 0x10;
constexpr std::uint32_t kSirmReqTrailer = kSirm + 0x14;
constexpr std::uint32_t kManifest = 0x3000;
constexpr std::uint32_t kWidth = 0x4000;
constexpr std::uint32_t kHeight = 0x4004;
constexpr std::uint32_t kPixelFormat = 0x4008;
constexpr std::uint32_t kPayloadSize = 0x400C;
constexpr std::uint32_t kAcquisitionStart = 0x4010;
constexpr std::uint32_t kAcquisitionStop = 0x4014;
constexpr std::uint32_t kAcquisitionMode = 0x4018;
constexpr std::uint32_t kFrameRate = 0x401C;  // float
constexpr std::uint32_t kTriggerMode = 0x4020;
constexpr std::uint32_t kTriggerSource = 0x4024;
constexpr std::uint32_t kTriggerSoftware = 0x4028;
constexpr std::uint32_t kExposureTime = 0x402C;  // float
constexpr std::uint32_t kGainRegister = 0x4030;
constexpr std::uint32_t kExposureAuto = 0x4034;
constexpr std::uint32_t kXml = 0x8000;

constexpr std::uint32_t kLeaderSize = 52;
constexpr std::uint32_t kTrailerSize = 28;
constexpr std::uint32_t kMaxTransfer = 1024;
constexpr std::uint32_t kPixelFormatMono8 = 0x01080001;

constexpr unsigned char kControlOut = 0x01;
constexpr unsigned char kControlIn = 0x81;
constexpr unsigned char kDataIn = 0x82;
constexpr std::size_t kPacketSize = 1024;  // USB 3 批量传输一包的大小
constexpr int kControlInterface = 0;
constexpr int kDataInterface = 1;

// 相机自己能存几帧，主机来不及收时多的丢掉。
constexpr int kCameraFrames = 3;

std::string integerNode(const std::string& name, std::uint32_t address, const char* access) {
    return "<IntReg Name=\"" + name + "\" NameSpace=\"Standard\"><Address>" +
           std::to_string(address) + "</Address><Length>4</Length><AccessMode>" + access +
           "</AccessMode><pPort>Device</pPort><Sign>Unsigned</Sign>"
           "<Endianess>LittleEndian</Endianess></IntReg>\n";
}

std::string commandNode(const std::string& name, std::uint32_t address) {
    return "<Command Name=\"" + name + "\" NameSpace=\"Standard\"><pValue>" + name +
           "Reg</pValue><CommandValue>1</CommandValue></Command>\n" +
           integerNode(name + "Reg", address, "WO");
}

std::string enumNode(const std::string& name, std::uint32_t address,
                     const std::vector<std::pair<std::string, std::uint32_t>>& entries) {
    std::string out = "<Enumeration Name=\"" + name + "\" NameSpace=\"Standard\">";
    for (const auto& entry : entries) {
        out += "<EnumEntry Name=\"" + entry.first + "\" NameSpace=\"Standard\"><Value>" +
               std::to_string(entry.second) + "</Value></EnumEntry>";
    }
    return out + "<pValue>" + name + "Reg</pValue></Enumeration>\n" +
           integerNode(name + "Reg", address, "RW");
}

std::string stringNode(const std::string& name, std::uint32_t address) {
    return "<StringReg Name=\"" + name + "\" NameSpace=\"Standard\"><Address>" +
           std::to_string(address) +
           "</Address><Length>64</Length><AccessMode>RO</AccessMode>"
           "<pPort>Device</pPort></StringReg>\n";
}

std::string makeXml() {
    std::string xml =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<RegisterDescription ModelName=\"FakeUsb\" VendorName=\"OpenInspect\" "
        "StandardNameSpace=\"None\" SchemaMajorVersion=\"1\" SchemaMinorVersion=\"0\" "
        "SchemaSubMinorVersion=\"1\" MajorVersion=\"1\" MinorVersion=\"0\" SubMinorVersion=\"0\" "
        "ProductGuid=\"0\" VersionGuid=\"0\" "
        "xmlns=\"http://www.genicam.org/GenApi/Version_1_0\">\n"
        "<Category Name=\"Root\" NameSpace=\"Standard\">";
    for (const char* name :
         {"DeviceVendorName", "DeviceModelName", "DeviceSerialNumber", "Width", "Height",
          "PixelFormat", "PayloadSize", "AcquisitionMode", "AcquisitionStart", "AcquisitionStop",
          "AcquisitionFrameRate", "TriggerMode", "TriggerSource", "TriggerSoftware", "ExposureAuto",
          "ExposureTime", "Gain", "GainRaw", "BlackLevel"}) {
        xml += std::string("<pFeature>") + name + "</pFeature>";
    }
    xml += "</Category>\n";
    xml += stringNode("DeviceVendorName", kAbrmManufacturer);
    xml += stringNode("DeviceModelName", kAbrmModel);
    xml += stringNode("DeviceSerialNumber", kAbrmSerial);
    xml += integerNode("Width", kWidth, "RW");
    xml += integerNode("Height", kHeight, "RW");
    xml += enumNode("PixelFormat", kPixelFormat, {{"Mono8", kPixelFormatMono8}});
    xml += integerNode("PayloadSize", kPayloadSize, "RO");
    xml += enumNode("AcquisitionMode", kAcquisitionMode, {{"Continuous", 0}, {"SingleFrame", 1}});
    xml += commandNode("AcquisitionStart", kAcquisitionStart);
    xml += commandNode("AcquisitionStop", kAcquisitionStop);
    xml += "<FloatReg Name=\"AcquisitionFrameRate\" NameSpace=\"Standard\"><Address>" +
           std::to_string(kFrameRate) +
           "</Address><Length>4</Length><AccessMode>RW</AccessMode><pPort>Device</pPort>"
           "<Endianess>LittleEndian</Endianess></FloatReg>\n";
    xml += enumNode("TriggerMode", kTriggerMode, {{"Off", 0}, {"On", 1}});
    xml += enumNode("TriggerSource", kTriggerSource, {{"Line0", 0}, {"Software", 7}});
    xml += commandNode("TriggerSoftware", kTriggerSoftware);
    xml += enumNode("ExposureAuto", kExposureAuto, {{"Off", 0}, {"Once", 1}, {"Continuous", 2}});
    // 曝光自己写着范围、步长和单位。
    xml +=
        "<Float Name=\"ExposureTime\" NameSpace=\"Standard\"><pValue>ExposureTimeReg</pValue>"
        "<Min>20</Min><Max>1000000</Max><Inc>10</Inc><Unit>us</Unit></Float>\n"
        "<FloatReg Name=\"ExposureTimeReg\" NameSpace=\"Custom\"><Address>" +
        std::to_string(kExposureTime) +
        "</Address><Length>4</Length><AccessMode>RW</AccessMode><pPort>Device</pPort>"
        "<Endianess>LittleEndian</Endianess></FloatReg>\n";
    // 增益（dB）由寄存器的整数换算，寄存器越大增益越小：范围要由公式倒过来算，步长没写。
    xml +=
        "<Float Name=\"Gain\" NameSpace=\"Standard\"><pValue>GainConverter</pValue>"
        "<Unit>dB</Unit></Float>\n"
        "<Converter Name=\"GainConverter\" NameSpace=\"Custom\">"
        "<FormulaTo>(24 - FROM) * 10</FormulaTo><FormulaFrom>24 - TO * 0.1</FormulaFrom>"
        "<pValue>GainRaw</pValue></Converter>\n"
        "<Integer Name=\"GainRaw\" NameSpace=\"Standard\"><pValue>GainRegister</pValue>"
        "<Min>0</Min><Max>240</Max><Inc>4</Inc></Integer>\n" +
        integerNode("GainRegister", kGainRegister, "RW");
    // 什么都没写的浮点数。
    xml += "<FloatReg Name=\"BlackLevel\" NameSpace=\"Standard\"><Address>" +
           std::to_string(kExposureTime) +
           "</Address><Length>4</Length><AccessMode>RW</AccessMode><pPort>Device</pPort>"
           "<Endianess>LittleEndian</Endianess></FloatReg>\n";
    xml += "<Port Name=\"Device\" NameSpace=\"Standard\"/>\n</RegisterDescription>\n";
    return xml;
}

// 一台插着的设备。
struct Device {
    int bus = 1;
    int address = 0;
    bool is_camera = true;
    bool present = true;
    bool notify_removal = true;
    std::string strings[3];  // 厂商、型号、序列号
    std::map<std::string, std::int64_t> knobs;
    std::map<std::string, std::int64_t> counters;
    libusb_device_handle* owner[2] = {nullptr, nullptr};  // 哪个句柄占着控制、数据接口

    std::vector<std::uint8_t> memory;
    bool streaming = false;
    bool acquiring = false;
    std::uint64_t next_block = 0;
    Clock::time_point next_frame{};
    std::deque<std::vector<std::uint8_t>> outgoing;  // 等主机来取的帧头、数据、帧尾
    std::size_t sent = 0;                            // 第一段已经取走多少

    std::int64_t knob(const char* key, std::int64_t fallback) const {
        const auto it = knobs.find(key);
        return it != knobs.end() ? it->second : fallback;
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
    void writeText(std::uint32_t at, const std::string& text) {
        std::memcpy(memory.data() + at, text.data(), std::min<std::size_t>(text.size(), 63));
    }

    void initRegisters() {
        const std::string xml = makeXml();
        memory.assign(kXml + xml.size(), 0);
        std::memcpy(memory.data() + kXml, xml.data(), xml.size());
        write<std::uint32_t>(0x0000, 0x00010000);
        writeText(kAbrmManufacturer, strings[0]);
        writeText(kAbrmModel, strings[1]);
        writeText(kAbrmSerial, strings[2]);
        write<std::uint32_t>(kAbrmResponseTime, 20);
        write<std::uint64_t>(kAbrmManifestAddress, kManifest);
        write<std::uint64_t>(kAbrmSbrmAddress, kSbrm);
        write<std::uint32_t>(kSbrmMaxCommand, kMaxTransfer);
        write<std::uint32_t>(kSbrmMaxAck, kMaxTransfer);
        write<std::uint64_t>(kSbrmSirmAddress, kSirm);
        write<std::uint32_t>(kSirmInfo, 0);
        write<std::uint32_t>(kSirmReqLeader, kLeaderSize);
        write<std::uint32_t>(kSirmReqTrailer, kTrailerSize);
        write<std::uint64_t>(kManifest, 1);            // 清单里有一项
        write<std::uint64_t>(kManifest + 0x10, kXml);  // 这一项从 +8 开始，+8 是 XML 的地址
        write<std::uint64_t>(kManifest + 0x18, xml.size());
        write<std::uint32_t>(kWidth, 64);
        write<std::uint32_t>(kHeight, 48);
        write<std::uint32_t>(kPixelFormat, kPixelFormatMono8);
        write<float>(kFrameRate, 200.0F);
        write<float>(kExposureTime, 5000.0F);
        write<std::uint32_t>(kGainRegister, 240);
        updatePayload();
    }

    void updatePayload() {
        const std::uint32_t bytes = read<std::uint32_t>(kWidth) * read<std::uint32_t>(kHeight);
        write<std::uint32_t>(kPayloadSize, bytes);
        const std::int64_t forced = knob("req_payload", -1);
        write<std::uint64_t>(kSirmReqPayload,
                             forced >= 0 ? static_cast<std::uint64_t>(forced) : bytes);
    }

    void flush() {
        outgoing.clear();
        sent = 0;
    }

    void addFrame() {
        const std::uint64_t block = next_block++;
        if (knobs["skip_frames"] > 0) {
            --knobs["skip_frames"];
            return;
        }
        if (outgoing.size() >= static_cast<std::size_t>(3 * kCameraFrames)) return;

        const std::uint32_t width = read<std::uint32_t>(kWidth);
        const std::uint32_t height = read<std::uint32_t>(kHeight);
        const std::uint64_t now = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
                .count());

        std::vector<std::uint8_t> leader(kLeaderSize, 0);
        const auto put = [&leader](std::size_t at, auto value) {
            std::memcpy(leader.data() + at, &value, sizeof(value));
        };
        std::memcpy(leader.data(), "U3VL", 4);
        put(6, static_cast<std::uint16_t>(kLeaderSize));
        put(8, block);
        put(18, static_cast<std::uint16_t>(1));  // 图像
        put(20, now);
        put(28, kPixelFormatMono8);
        put(32, width);
        put(36, height);

        std::vector<std::uint8_t> payload(static_cast<std::size_t>(width) * height);
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < width; ++x) {
                payload[static_cast<std::size_t>(y) * width + x] =
                    static_cast<std::uint8_t>(x + y + block);
            }
        }
        if (knobs["short_frames"] > 0) {
            --knobs["short_frames"];
            const auto cut = static_cast<std::size_t>(knob("short_bytes", 0));
            payload.resize(payload.size() - std::min(cut, payload.size() - 1));
        }

        std::vector<std::uint8_t> trailer(kTrailerSize, 0);
        std::memcpy(trailer.data(), "U3VT", 4);
        std::memcpy(trailer.data() + 8, &block, sizeof(block));

        outgoing.push_back(std::move(leader));
        outgoing.push_back(std::move(payload));
        outgoing.push_back(std::move(trailer));
    }

    // 自由运行时按帧率出图。
    void produce(Clock::time_point now) {
        if (!present || !streaming || !acquiring || knob("silent", 0) != 0 ||
            read<std::uint32_t>(kTriggerMode) != 0) {
            return;
        }
        const auto period = std::chrono::nanoseconds(
            static_cast<std::int64_t>(1e9 / static_cast<double>(read<float>(kFrameRate))));
        while (next_frame <= now) {
            addFrame();
            next_frame += period;
        }
    }

    bool writeMemory(std::uint64_t at, const std::uint8_t* data, std::size_t size) {
        if (at + size > memory.size()) return false;
        std::memcpy(memory.data() + at, data, size);
        switch (at) {
            case kWidth:
            case kHeight:
                updatePayload();
                break;
            case kSirmControl:
                streaming = (read<std::uint32_t>(kSirmControl) & 1U) != 0;
                if (streaming) ++counters["stream_starts"];
                flush();
                break;
            case kAcquisitionStart:
                acquiring = true;
                next_block = 0;
                next_frame = Clock::now();
                break;
            case kAcquisitionStop:
                acquiring = false;
                break;
            case kTriggerSoftware:
                if (streaming && acquiring && read<std::uint32_t>(kTriggerMode) == 1) addFrame();
                break;
            default:
                break;
        }
        return true;
    }

    // 执行一条 GenCP 命令，返回答复。
    std::vector<std::uint8_t> execute(const std::uint8_t* command, std::size_t size) {
        std::uint16_t code = 0;
        std::uint16_t id = 0;
        std::uint64_t at = 0;
        if (size < 20 || std::memcmp(command, "U3VC", 4) != 0) return {};
        std::memcpy(&code, command + 6, 2);
        std::memcpy(&id, command + 10, 2);
        std::memcpy(&at, command + 12, 8);

        std::uint16_t status = 0;
        std::vector<std::uint8_t> data;
        if (code == 0x0800 && size >= 24) {  // 读
            std::uint16_t length = 0;
            std::memcpy(&length, command + 22, 2);
            if (at + length <= memory.size()) {
                data.assign(memory.begin() + static_cast<std::ptrdiff_t>(at),
                            memory.begin() + static_cast<std::ptrdiff_t>(at + length));
            } else {
                status = 0x8003;  // 地址不对
            }
        } else if (code == 0x0802) {  // 写
            if (writeMemory(at, command + 20, size - 20)) {
                const auto written = static_cast<std::uint16_t>(size - 20);
                data.assign(4, 0);
                std::memcpy(data.data() + 2, &written, 2);
            } else {
                status = 0x8003;
            }
        } else {
            status = 0x8001;  // 不认识
        }

        std::vector<std::uint8_t> ack(12);
        const auto ack_code = static_cast<std::uint16_t>(code + 1);
        const auto ack_size = static_cast<std::uint16_t>(data.size());
        std::memcpy(ack.data(), "U3VC", 4);
        std::memcpy(ack.data() + 4, &status, 2);
        std::memcpy(ack.data() + 6, &ack_code, 2);
        std::memcpy(ack.data() + 8, &ack_size, 2);
        std::memcpy(ack.data() + 10, &id, 2);
        ack.insert(ack.end(), data.begin(), data.end());
        return ack;
    }
};

struct Hotplug {
    int events = 0;
    libusb_hotplug_callback_fn callback = nullptr;
    void* user_data = nullptr;
};

}  // namespace

// libusb.h 只声明了这几个类型。同一台设备在每个 context 里各有一个 libusb_device，和真的一样。
struct libusb_device {
    libusb_context* context = nullptr;
    Device* device = nullptr;
    bool removal_reported = false;
};

struct libusb_context {
    std::map<Device*, std::unique_ptr<libusb_device>> devices;
    std::map<int, Hotplug> hotplug;
    std::vector<libusb_device_handle*> handles;
};

struct libusb_device_handle {
    libusb_device* device = nullptr;
    std::vector<std::uint8_t> ack;
    struct Pending {
        libusb_transfer* transfer = nullptr;
        bool cancelled = false;
    };
    std::deque<Pending> pending;  // 数据口上排队的传输
};

namespace {

struct World {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::unique_ptr<Device>> devices;  // 拔掉的也留着，编号和指针一直有效
    int next_address = 1;
    int next_hotplug = 1;
};

World& world() {
    static World instance;
    return instance;
}

using Lock = std::unique_lock<std::mutex>;

// 一次能完成的传输都完成掉，放进 done。
void pump(libusb_device_handle& handle, std::vector<libusb_transfer*>* done) {
    Device& device = *handle.device->device;
    device.produce(Clock::now());
    const auto finish = [&](std::size_t index, libusb_transfer_status status, int length) {
        libusb_transfer* transfer = handle.pending[index].transfer;
        transfer->status = status;
        transfer->actual_length = length;
        handle.pending.erase(handle.pending.begin() + static_cast<std::ptrdiff_t>(index));
        done->push_back(transfer);
    };
    for (std::size_t i = 0; i < handle.pending.size();) {
        if (!device.present) {
            finish(i, LIBUSB_TRANSFER_NO_DEVICE, 0);
        } else if (handle.pending[i].cancelled) {
            finish(i, LIBUSB_TRANSFER_CANCELLED, 0);
        } else {
            ++i;
        }
    }
    // 按 USB 的包给数据：一个传输收满，或者收到不满一包的（短包）就完成。一段数据正好是整数包时
    // 没有短包，传输没收满就会接着收下一段；剩下的地方放不下一包时报溢出，这一包丢掉。
    while (!handle.pending.empty() && !device.outgoing.empty()) {
        const std::vector<std::uint8_t>& segment = device.outgoing.front();
        libusb_transfer* transfer = handle.pending.front().transfer;
        const std::size_t received = static_cast<std::size_t>(transfer->actual_length);
        const std::size_t room = static_cast<std::size_t>(transfer->length) - received;
        // 整包一次拷完，不一包一包来
        std::size_t length = segment.size() - device.sent;
        if (length > room) length = room / kPacketSize * kPacketSize;
        const bool overflow = length == 0 && room > 0;
        if (overflow) length = std::min(kPacketSize, segment.size() - device.sent);
        if (!overflow) {
            std::memcpy(transfer->buffer + received, segment.data() + device.sent, length);
        }
        device.sent += length;
        const bool segment_done = device.sent == segment.size();
        const bool short_packet = segment_done && segment.size() % kPacketSize != 0;
        if (segment_done) {
            device.outgoing.pop_front();
            device.sent = 0;
        }
        const std::size_t total = received + (overflow ? 0 : length);
        transfer->actual_length = static_cast<int>(total);
        if (overflow) {
            finish(0, LIBUSB_TRANSFER_OVERFLOW, static_cast<int>(total));
        } else if (short_packet || total == static_cast<std::size_t>(transfer->length)) {
            finish(0, LIBUSB_TRANSFER_COMPLETED, static_cast<int>(total));
        }
    }
}

int addDevice(std::unique_ptr<Device> device) {
    World& w = world();
    const Lock lock(w.mutex);
    device->address = w.next_address++;
    w.devices.push_back(std::move(device));
    return static_cast<int>(w.devices.size()) - 1;
}

Device* find(int index) {
    auto& devices = world().devices;
    return index >= 0 && static_cast<std::size_t>(index) < devices.size()
               ? devices[static_cast<std::size_t>(index)].get()
               : nullptr;
}

void fakeUnplug(int index, bool notify) {
    World& w = world();
    const Lock lock(w.mutex);
    if (Device* device = find(index)) {
        device->present = false;
        device->notify_removal = notify;
        w.changed.notify_all();
    }
}

void fakeReset() {
    std::size_t count = 0;
    {
        const Lock lock(world().mutex);
        count = world().devices.size();
    }
    for (std::size_t i = 0; i < count; ++i) fakeUnplug(static_cast<int>(i), true);
}

int fakePlugCamera(const char* vendor, const char* product, const char* serial) {
    auto device = std::make_unique<Device>();
    device->strings[0] = vendor;
    device->strings[1] = product;
    device->strings[2] = serial;
    device->initRegisters();
    return addDevice(std::move(device));
}

int fakePlugWebcam() {
    auto device = std::make_unique<Device>();
    device->is_camera = false;
    device->strings[0] = "Webcam Maker";
    device->strings[1] = "HD Webcam";
    device->strings[2] = "0001";
    return addDevice(std::move(device));
}

void fakeSet(int index, const char* key, std::int64_t value) {
    World& w = world();
    const Lock lock(w.mutex);
    if (Device* device = find(index)) {
        device->knobs[key] = value;
        if (device->is_camera) device->updatePayload();
        w.changed.notify_all();
    }
}

std::int64_t fakeGet(int index, const char* key) {
    const Lock lock(world().mutex);
    Device* device = find(index);
    if (device == nullptr) return -1;
    if (std::strcmp(key, "streaming") == 0) return device->streaming ? 1 : 0;
    return device->counters[key];
}

const char* const kErrorNames[] = {"LIBUSB_SUCCESS",
                                   "LIBUSB_ERROR_IO",
                                   "LIBUSB_ERROR_INVALID_PARAM",
                                   "LIBUSB_ERROR_ACCESS",
                                   "LIBUSB_ERROR_NO_DEVICE",
                                   "LIBUSB_ERROR_NOT_FOUND",
                                   "LIBUSB_ERROR_BUSY",
                                   "LIBUSB_ERROR_TIMEOUT",
                                   "LIBUSB_ERROR_OVERFLOW",
                                   "LIBUSB_ERROR_PIPE",
                                   "LIBUSB_ERROR_INTERRUPTED",
                                   "LIBUSB_ERROR_NO_MEM",
                                   "LIBUSB_ERROR_NOT_SUPPORTED"};

}  // namespace

extern "C" {

const FakeUsb* oi_fake_usb() {
    static const FakeUsb api = {fakeReset,  fakePlugCamera, fakePlugWebcam,
                                fakeUnplug, fakeSet,        fakeGet};
    return &api;
}

int LIBUSB_CALL libusb_init(libusb_context** ctx) {
    *ctx = new libusb_context;
    return LIBUSB_SUCCESS;
}

void LIBUSB_CALL libusb_exit(libusb_context* ctx) { delete ctx; }

const char* LIBUSB_CALL libusb_error_name(int error_code) {
    const int index = -error_code;
    return index >= 0 && index < static_cast<int>(std::size(kErrorNames)) ? kErrorNames[index]
                                                                          : "**UNKNOWN**";
}

ssize_t LIBUSB_CALL libusb_get_device_list(libusb_context* ctx, libusb_device*** list) {
    World& w = world();
    const Lock lock(w.mutex);
    std::vector<libusb_device*> found;
    for (const auto& device : w.devices) {
        if (!device->present) continue;
        auto& entry = ctx->devices[device.get()];
        if (!entry) {
            entry = std::make_unique<libusb_device>();
            entry->context = ctx;
            entry->device = device.get();
        }
        found.push_back(entry.get());
    }
    *list = new libusb_device*[found.size() + 1]();
    std::copy(found.begin(), found.end(), *list);
    return static_cast<ssize_t>(found.size());
}

void LIBUSB_CALL libusb_free_device_list(libusb_device** list, int /*unref_devices*/) {
    delete[] list;
}

int LIBUSB_CALL libusb_get_device_descriptor(libusb_device* dev, libusb_device_descriptor* desc) {
    *desc = libusb_device_descriptor{};
    desc->bLength = LIBUSB_DT_DEVICE_SIZE;
    desc->bDescriptorType = LIBUSB_DT_DEVICE;
    desc->bcdUSB = 0x0300;
    desc->bDeviceClass = 0xEF;
    desc->bDeviceSubClass = 0x02;
    desc->bDeviceProtocol = 0x01;
    desc->idVendor = 0x1234;
    desc->idProduct = 0x5678;
    desc->iManufacturer = 1;
    desc->iProduct = 2;
    desc->iSerialNumber = dev->device->strings[2].empty() ? 0 : 3;
    desc->bNumConfigurations = 1;
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_get_config_descriptor(libusb_device* dev, std::uint8_t /*config_index*/,
                                             libusb_config_descriptor** config) {
    {
        const Lock lock(world().mutex);
        // 和真的一样：出错时不碰 *config，不检查返回值的调用方会拿着野指针。
        const std::int64_t error = dev->device->knob("config_error", 0);
        if (error != 0) return static_cast<int>(error);
    }
    static libusb_endpoint_descriptor endpoints[3] = {};
    endpoints[0].bEndpointAddress = kControlOut;
    endpoints[1].bEndpointAddress = kControlIn;
    endpoints[2].bEndpointAddress = kDataIn;
    static libusb_interface_descriptor camera_alts[2] = {};
    camera_alts[0].bInterfaceNumber = kControlInterface;
    camera_alts[0].bNumEndpoints = 2;
    camera_alts[0].bInterfaceClass = 0xEF;
    camera_alts[0].bInterfaceSubClass = 0x05;
    camera_alts[0].endpoint = &endpoints[0];
    camera_alts[1] = camera_alts[0];
    camera_alts[1].bInterfaceNumber = kDataInterface;
    camera_alts[1].bNumEndpoints = 1;
    camera_alts[1].bInterfaceProtocol = 0x02;
    camera_alts[1].endpoint = &endpoints[2];
    static const libusb_interface camera_interfaces[2] = {{&camera_alts[0], 1},
                                                          {&camera_alts[1], 1}};
    static libusb_interface_descriptor webcam_alt = {};
    webcam_alt.bInterfaceClass = LIBUSB_CLASS_VIDEO;
    webcam_alt.bInterfaceSubClass = 0x01;
    static const libusb_interface webcam_interfaces[1] = {{&webcam_alt, 1}};

    auto* out = new libusb_config_descriptor{};
    out->bNumInterfaces = dev->device->is_camera ? 2 : 1;
    out->interface = dev->device->is_camera ? camera_interfaces : webcam_interfaces;
    *config = out;
    return LIBUSB_SUCCESS;
}

void LIBUSB_CALL libusb_free_config_descriptor(libusb_config_descriptor* config) { delete config; }

std::uint8_t LIBUSB_CALL libusb_get_bus_number(libusb_device* dev) {
    return static_cast<std::uint8_t>(dev->device->bus);
}

std::uint8_t LIBUSB_CALL libusb_get_device_address(libusb_device* dev) {
    return static_cast<std::uint8_t>(dev->device->address);
}

int LIBUSB_CALL libusb_open(libusb_device* dev, libusb_device_handle** dev_handle) {
    const Lock lock(world().mutex);
    Device& device = *dev->device;
    if (!device.present) return LIBUSB_ERROR_NO_DEVICE;
    const std::int64_t error = device.knob("open_error", 0);
    if (error != 0) return static_cast<int>(error);
    // Windows 的 WinUSB 同时只让打开一次。别的系统上没有这个限制，这里一律按严的来。
    if (device.counters["handles"] > 0) return LIBUSB_ERROR_ACCESS;
    auto* handle = new libusb_device_handle;
    handle->device = dev;
    dev->context->handles.push_back(handle);
    ++device.counters["opens"];
    ++device.counters["handles"];
    *dev_handle = handle;
    return LIBUSB_SUCCESS;
}

void LIBUSB_CALL libusb_close(libusb_device_handle* handle) {
    const Lock lock(world().mutex);
    Device& device = *handle->device->device;
    --device.counters["handles"];
    for (auto& owner : device.owner) {
        if (owner == handle) owner = nullptr;
    }
    auto& handles = handle->device->context->handles;
    handles.erase(std::remove(handles.begin(), handles.end(), handle), handles.end());
    delete handle;
}

libusb_device* LIBUSB_CALL libusb_get_device(libusb_device_handle* handle) {
    return handle->device;
}

int LIBUSB_CALL libusb_set_auto_detach_kernel_driver(libusb_device_handle* /*handle*/,
                                                     int /*enable*/) {
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_claim_interface(libusb_device_handle* handle, int interface_number) {
    const Lock lock(world().mutex);
    Device& device = *handle->device->device;
    if (!device.present) return LIBUSB_ERROR_NO_DEVICE;
    if (interface_number < 0 || interface_number > 1) return LIBUSB_ERROR_NOT_FOUND;
    const std::int64_t error = device.knob("claim_error", 0);
    if (error != 0) return static_cast<int>(error);
    libusb_device_handle*& owner = device.owner[interface_number];
    if (owner != nullptr && owner != handle) return LIBUSB_ERROR_BUSY;
    owner = handle;
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_release_interface(libusb_device_handle* handle, int interface_number) {
    const Lock lock(world().mutex);
    if (interface_number < 0 || interface_number > 1) return LIBUSB_ERROR_NOT_FOUND;
    libusb_device_handle*& owner = handle->device->device->owner[interface_number];
    if (owner != handle) return LIBUSB_ERROR_NOT_FOUND;
    owner = nullptr;
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_get_string_descriptor_ascii(libusb_device_handle* handle,
                                                   std::uint8_t desc_index, unsigned char* data,
                                                   int length) {
    const Lock lock(world().mutex);
    if (!handle->device->device->present) return LIBUSB_ERROR_NO_DEVICE;
    if (desc_index < 1 || desc_index > 3 || length < 1) return LIBUSB_ERROR_INVALID_PARAM;
    const std::string& text = handle->device->device->strings[desc_index - 1];
    const std::size_t size = std::min(text.size(), static_cast<std::size_t>(length) - 1);
    std::memcpy(data, text.data(), size);
    data[size] = 0;
    return static_cast<int>(size);
}

#if defined(LIBUSB_API_VERSION) && LIBUSB_API_VERSION >= 0x0100010C
int LIBUSB_CALL libusb_get_device_string(libusb_device* dev, libusb_device_string_type string_type,
                                         char* data, int length) {
    const Lock lock(world().mutex);
    const auto index = static_cast<std::size_t>(string_type);
    if (index > 2 || length < 1) return LIBUSB_ERROR_INVALID_PARAM;
    const std::string& text = dev->device->strings[index];
    const std::size_t size = std::min(text.size(), static_cast<std::size_t>(length) - 1);
    std::memcpy(data, text.data(), size);
    data[size] = 0;
    return static_cast<int>(size);
}
#endif

int LIBUSB_CALL libusb_control_transfer(libusb_device_handle* handle, std::uint8_t /*type*/,
                                        std::uint8_t /*request*/, std::uint16_t /*value*/,
                                        std::uint16_t /*index*/, unsigned char* /*data*/,
                                        std::uint16_t /*length*/, unsigned int /*timeout*/) {
    const Lock lock(world().mutex);
    return handle->device->device->present ? 0 : LIBUSB_ERROR_NO_DEVICE;
}

int LIBUSB_CALL libusb_clear_halt(libusb_device_handle* handle, unsigned char endpoint) {
    const Lock lock(world().mutex);
    Device& device = *handle->device->device;
    if (!device.present) return LIBUSB_ERROR_NO_DEVICE;
    if (endpoint == kDataIn) device.flush();
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_bulk_transfer(libusb_device_handle* handle, unsigned char endpoint,
                                     unsigned char* data, int length, int* actual_length,
                                     unsigned int timeout) {
    World& w = world();
    Lock lock(w.mutex);
    Device& device = *handle->device->device;
    if (actual_length != nullptr) *actual_length = 0;
    if (!device.present) return LIBUSB_ERROR_NO_DEVICE;
    const auto timedOut = [&] {
        w.changed.wait_for(lock, std::chrono::milliseconds(timeout),
                           [&] { return !device.present; });
        return device.present ? LIBUSB_ERROR_TIMEOUT : LIBUSB_ERROR_NO_DEVICE;
    };
    if (device.knob("silent", 0) != 0) return timedOut();
    if (endpoint == kControlOut) {
        if (device.owner[kControlInterface] != handle) return LIBUSB_ERROR_IO;
        handle->ack = device.execute(data, static_cast<std::size_t>(length));
        if (actual_length != nullptr) *actual_length = length;
        w.changed.notify_all();
        return LIBUSB_SUCCESS;
    }
    if (endpoint == kControlIn) {
        if (handle->ack.empty()) return timedOut();
        const std::size_t size = std::min(handle->ack.size(), static_cast<std::size_t>(length));
        std::memcpy(data, handle->ack.data(), size);
        handle->ack.clear();
        if (actual_length != nullptr) *actual_length = static_cast<int>(size);
        return LIBUSB_SUCCESS;
    }
    return LIBUSB_ERROR_NOT_SUPPORTED;  // 数据口只支持异步传输，Aravis 默认就用异步
}

libusb_transfer* LIBUSB_CALL libusb_alloc_transfer(int /*iso_packets*/) {
    return static_cast<libusb_transfer*>(std::calloc(1, sizeof(libusb_transfer)));
}

void LIBUSB_CALL libusb_free_transfer(libusb_transfer* transfer) { std::free(transfer); }

int LIBUSB_CALL libusb_submit_transfer(libusb_transfer* transfer) {
    World& w = world();
    const Lock lock(w.mutex);
    libusb_device_handle* handle = transfer->dev_handle;
    Device& device = *handle->device->device;
    if (!device.present) return LIBUSB_ERROR_NO_DEVICE;
    if (transfer->endpoint != kDataIn || device.owner[kDataInterface] != handle) {
        return LIBUSB_ERROR_NOT_FOUND;
    }
    transfer->actual_length = 0;
    handle->pending.push_back({transfer, false});
    w.changed.notify_all();
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_cancel_transfer(libusb_transfer* transfer) {
    World& w = world();
    const Lock lock(w.mutex);
    for (auto& pending : transfer->dev_handle->pending) {
        if (pending.transfer != transfer) continue;
        pending.cancelled = true;
        w.changed.notify_all();
        return LIBUSB_SUCCESS;
    }
    return LIBUSB_ERROR_NOT_FOUND;
}

int LIBUSB_CALL libusb_handle_events_timeout(libusb_context* ctx, timeval* tv) {
    World& w = world();
    const auto deadline =
        Clock::now() + std::chrono::seconds(tv->tv_sec) + std::chrono::microseconds(tv->tv_usec);
    std::vector<libusb_transfer*> done;
    std::vector<std::pair<libusb_device*, Hotplug>> removed;
    {
        Lock lock(w.mutex);
        for (;;) {
            for (const auto& entry : ctx->devices) {
                libusb_device* dev = entry.second.get();
                if (dev->removal_reported || dev->device->present) continue;
                dev->removal_reported = true;
                if (!dev->device->notify_removal) continue;
                for (const auto& hook : ctx->hotplug) removed.emplace_back(dev, hook.second);
            }
            auto wake = deadline;
            for (libusb_device_handle* handle : ctx->handles) {
                pump(*handle, &done);
                const Device& device = *handle->device->device;
                if (device.streaming && device.acquiring && device.next_frame > Clock::now()) {
                    wake = std::min(wake, device.next_frame);
                }
            }
            if (!done.empty() || !removed.empty() || Clock::now() >= deadline) break;
            w.changed.wait_until(lock, wake);
        }
    }
    for (const auto& event : removed) {
        event.second.callback(ctx, event.first, LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT,
                              event.second.user_data);
    }
    for (libusb_transfer* transfer : done) transfer->callback(transfer);
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_hotplug_register_callback(libusb_context* ctx, int events, int /*flags*/,
                                                 int /*vendor_id*/, int /*product_id*/,
                                                 int /*dev_class*/, libusb_hotplug_callback_fn cb,
                                                 void* user_data,
                                                 libusb_hotplug_callback_handle* handle) {
    World& w = world();
    const Lock lock(w.mutex);
    const int id = w.next_hotplug++;
    ctx->hotplug[id] = {events, cb, user_data};
    if (handle != nullptr) *handle = id;
    return LIBUSB_SUCCESS;
}

void LIBUSB_CALL libusb_hotplug_deregister_callback(libusb_context* ctx,
                                                    libusb_hotplug_callback_handle handle) {
    const Lock lock(world().mutex);
    ctx->hotplug.erase(handle);
}

}  // extern "C"
