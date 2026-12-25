// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "gentl_device.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

namespace oi {
namespace acquire_gentl {
namespace {

// 描述文件一般几百 KB，厉害的也就几 MB。驱动给的长度不对时不至于去要一大块内存。
constexpr std::uint64_t kMaxXmlSize = 64U * 1024 * 1024;
// 有的驱动一次读不了那么多，就一小块一小块读。地址和长度都是 4 的倍数，GigE 相机要求这样。
constexpr std::size_t kReadChunk = 512;

// ArvDevice 的子类。Aravis 用不着别的，只用得上读写寄存器和取描述文件。
struct GentlArvDevice {
    ArvDevice parent;
    const DeviceModule* device;
    ArvGc* genicam;
};

GentlArvDevice* self(ArvDevice* device) { return reinterpret_cast<GentlArvDevice*>(device); }

// 换成 Aravis 的错误，和 GigE、USB3 相机的写法一致，genicam::mapAravisError 就能分出是哪一类。
gint arvErrorCode(gentl::Error code) {
    switch (code) {
        case gentl::kAccessDenied:
        case gentl::kResourceInUse:
            return ARV_DEVICE_ERROR_PROTOCOL_ERROR_ACCESS_DENIED;
        case gentl::kBusy:
            return ARV_DEVICE_ERROR_PROTOCOL_ERROR_BUSY;
        case gentl::kInvalidAddress:
            return ARV_DEVICE_ERROR_PROTOCOL_ERROR_INVALID_ADDRESS;
        case gentl::kInvalidParameter:
        case gentl::kInvalidValue:
            return ARV_DEVICE_ERROR_PROTOCOL_ERROR_INVALID_PARAMETER;
        case gentl::kNotImplemented:
            return ARV_DEVICE_ERROR_PROTOCOL_ERROR_NOT_IMPLEMENTED;
        case gentl::kTimeout:
            return ARV_DEVICE_ERROR_TIMEOUT;
        case gentl::kIo:
        case gentl::kInvalidHandle:
        case gentl::kNotInitialized:
        case gentl::kNotAvailable:
            return ARV_DEVICE_ERROR_TRANSFER_ERROR;
        default:
            return ARV_DEVICE_ERROR_PROTOCOL_ERROR;  // 说不清的，多半是相机不接受这个值
    }
}

gboolean report(const DeviceModule& device, gentl::Error code, const char* what,
                std::uint64_t address, std::uint32_t size, GError** error) {
    if (code == gentl::kSuccess) return TRUE;
    const Status st = device.producer().error(code, what);
    g_set_error(error, ARV_DEVICE_ERROR, arvErrorCode(code),
                "%s, address 0x%" G_GINT64_MODIFIER "x, %u bytes", st.message().c_str(),
                static_cast<guint64>(address), size);
    return FALSE;
}

gboolean readMemory(ArvDevice* arv, guint64 address, guint32 size, void* buffer, GError** error) {
    const DeviceModule& device = *self(arv)->device;
    std::size_t done = size;
    gentl::Error code = device.api().GCReadPort(device.port(), address, buffer, &done);
    if (code == gentl::kSuccess && done < size) code = gentl::kIo;
    return report(device, code, "read a camera register", address, size, error);
}

// buffer 的类型由 Aravis 的声明定：0.8.36 是 const void*，再早的是 void*。
template <typename Buffer>
gboolean writeMemory(ArvDevice* arv, guint64 address, guint32 size, Buffer* buffer,
                     GError** error) {
    const DeviceModule& device = *self(arv)->device;
    std::size_t done = size;
    const gentl::Error code = device.api().GCWritePort(device.port(), address, buffer, &done);
    return report(device, code, "write a camera register", address, size, error);
}

gboolean readRegister(ArvDevice* arv, guint64 address, guint32* value, GError** error) {
    return readMemory(arv, address, sizeof(*value), value, error);
}

gboolean writeRegister(ArvDevice* arv, guint64 address, guint32 value, GError** error) {
    return writeMemory(arv, address, sizeof(value), &value, error);
}

ArvGc* getGenicam(ArvDevice* arv) { return self(arv)->genicam; }

const char* getGenicamXml(ArvDevice* /*arv*/, std::size_t* size) {
    if (size != nullptr) *size = 0;
    return nullptr;
}

ArvStream* createStream(ArvDevice* /*arv*/, ArvStreamCallback /*callback*/, void* /*user_data*/,
                        GDestroyNotify /*destroy*/, GError** error) {
    g_set_error_literal(error, ARV_DEVICE_ERROR, ARV_DEVICE_ERROR_NO_STREAM_CHANNEL,
                        "images come through GenTL, not through Aravis");
    return nullptr;
}

gpointer g_parent_class = nullptr;

void finalize(GObject* object) {
    g_clear_object(&self(reinterpret_cast<ArvDevice*>(object))->genicam);
    G_OBJECT_CLASS(g_parent_class)->finalize(object);
}

void classInit(gpointer klass, gpointer /*class_data*/) {
    g_parent_class = g_type_class_peek_parent(klass);
    G_OBJECT_CLASS(klass)->finalize = finalize;
    ArvDeviceClass* device_class = ARV_DEVICE_CLASS(klass);
    device_class->create_stream = createStream;
    device_class->get_genicam_xml = getGenicamXml;
    device_class->get_genicam = getGenicam;
    device_class->read_memory = readMemory;
    device_class->write_memory = writeMemory;
    device_class->read_register = readRegister;
    device_class->write_register = writeRegister;
}

GType deviceType() {
    // 类型名在进程里要唯一。带上地址：插件被复制成两份加载时各用各的。
    static const GType type = [] {
        static const char anchor = 0;
        const std::string name =
            "OiGentlDevice" + std::to_string(reinterpret_cast<std::uintptr_t>(&anchor));
        return g_type_register_static_simple(ARV_TYPE_DEVICE, name.c_str(), sizeof(ArvDeviceClass),
                                             classInit, sizeof(GentlArvDevice), nullptr,
                                             static_cast<GTypeFlags>(0));
    }();
    return type;
}

bool parseHex(const std::string& text, std::uint64_t* out) {
    std::size_t begin = 0;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) begin = 2;
    const char* end = text.data() + text.size();
    const auto res = std::from_chars(text.data() + begin, end, *out, 16);
    return res.ec == std::errc{} && res.ptr == end;
}

Status readRegisters(const DeviceModule& device, std::uint64_t address, std::uint64_t size,
                     std::string* out) {
    if (size == 0 || size > kMaxXmlSize) {
        return {StatusCode::kInternal,
                "the camera description has an invalid size: " + std::to_string(size)};
    }
    const gentl::Api& api = device.api();
    out->assign(static_cast<std::size_t>(size), '\0');
    std::size_t done = out->size();
    if (api.GCReadPort(device.port(), address, &(*out)[0], &done) == gentl::kSuccess &&
        done == out->size()) {
        return Status::Ok();
    }
    // 尾巴不满 4 字节时补齐了读。
    std::vector<char> padded((out->size() + 3) / 4 * 4);
    for (std::size_t at = 0; at < padded.size(); at += kReadChunk) {
        const std::size_t want = std::min(kReadChunk, padded.size() - at);
        done = want;
        const gentl::Error code =
            api.GCReadPort(device.port(), address + at, padded.data() + at, &done);
        if (code != gentl::kSuccess || done < want) {
            return device.producer().error(code != gentl::kSuccess ? code : gentl::kIo,
                                           "read the camera description");
        }
    }
    out->assign(padded.data(), out->size());
    return Status::Ok();
}

Status readFile(const std::string& path, std::string* out) {
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
    if (!file) return {StatusCode::kNotFound, "cannot open the camera description '" + path + "'"};
    out->assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    if (out->empty()) {
        return {StatusCode::kInternal, "the camera description '" + path + "' is empty"};
    }
    return Status::Ok();
}

// 描述文件可以是 zip，里面一个 XML。
Status unpack(std::string* data) {
    if (data->size() < 4 || data->compare(0, 4, "PK\x03\x04") != 0) return Status::Ok();
    const std::unique_ptr<ArvZip, decltype(&arv_zip_free)> zip(
        arv_zip_new(data->data(), data->size()), &arv_zip_free);
    const char* name = nullptr;
    for (const GSList* item = arv_zip_get_file_list(zip.get()); item != nullptr;
         item = item->next) {
        const char* candidate = arv_zip_file_get_name(static_cast<ArvZipFile*>(item->data));
        if (candidate == nullptr) continue;
        const std::string text = candidate;
        const bool is_xml =
            text.size() > 4 && g_ascii_strcasecmp(text.c_str() + text.size() - 4, ".xml") == 0;
        if (name == nullptr || is_xml) name = candidate;
        if (is_xml) break;
    }
    std::size_t size = 0;
    const std::unique_ptr<void, decltype(&g_free)> content(
        name != nullptr ? arv_zip_get_file(zip.get(), name, &size) : nullptr, &g_free);
    if (!content || size == 0) {
        return {StatusCode::kInternal, "cannot unpack the camera description"};
    }
    std::string xml(static_cast<const char*>(content.get()), size);
    *data = std::move(xml);
    return Status::Ok();
}

// 驱动给的全部地址，一个相机可以有几份描述文件。
std::vector<std::string> xmlUrls(const DeviceModule& device) {
    const gentl::Api& api = device.api();
    std::vector<std::string> urls;
    std::uint32_t count = 0;
    if (api.GCGetNumPortURLs != nullptr && api.GCGetPortURLInfo != nullptr &&
        api.GCGetNumPortURLs(device.port(), &count) == gentl::kSuccess) {
        for (std::uint32_t i = 0; i < count; ++i) {
            std::string url;
            if (readText(
                    [&](gentl::DataType* type, void* data, std::size_t* size) {
                        return api.GCGetPortURLInfo(device.port(), i, gentl::kUrlUrl, type, data,
                                                    size);
                    },
                    &url)) {
                urls.push_back(url);
            }
        }
    }
    if (urls.empty()) {
        std::string url;
        if (readText(
                [&](gentl::DataType* type, void* data, std::size_t* size) {
                    *type = gentl::kTypeString;
                    return api.GCGetPortURL(device.port(), static_cast<char*>(data), size);
                },
                &url)) {
            urls.push_back(url);
        }
    }
    return urls;
}

Status loadXml(const DeviceModule& device, const std::string& url, std::string* out) {
    XmlLocation location;
    if (!parseXmlUrl(url, &location)) {
        return {StatusCode::kInternal,
                "unsupported location of the camera description: '" + cleanText(url) + "'"};
    }
    Status st = location.kind == XmlLocation::Kind::kFile
                    ? readFile(location.path, out)
                    : readRegisters(device, location.address, location.size, out);
    if (st.ok()) st = unpack(out);
    if (!st.ok()) return st;
    // 按寄存器读的，后面常常补着 0。
    out->resize(out->find_last_not_of('\0') + 1);
    return Status::Ok();
}

}  // namespace

bool parseXmlUrl(const std::string& url, XmlLocation* out) {
    const std::size_t colon = url.find(':');
    if (colon == std::string::npos) return false;
    const std::string scheme = url.substr(0, colon);
    // 问号后面是格式的版本，用不着
    std::string rest = url.substr(colon + 1, url.find('?') - colon - 1);

    if (g_ascii_strcasecmp(scheme.c_str(), "local") == 0) {
        const std::size_t second = rest.rfind(';');
        if (second == std::string::npos || second == 0) return false;
        const std::size_t first = rest.rfind(';', second - 1);
        if (first == std::string::npos) return false;
        out->kind = XmlLocation::Kind::kRegisters;
        return parseHex(rest.substr(first + 1, second - first - 1), &out->address) &&
               parseHex(rest.substr(second + 1), &out->size);
    }
    if (g_ascii_strcasecmp(scheme.c_str(), "file") == 0) {
        const std::unique_ptr<char, decltype(&g_free)> decoded(
            g_uri_unescape_string(rest.c_str(), nullptr), &g_free);
        std::string path = decoded ? decoded.get() : rest;
        if (path.compare(0, 2, "//") == 0) path.erase(0, 2);
        // Windows 的盘符：/C:/dir、/C|/dir 都是 C:/dir
        const std::size_t drive = !path.empty() && path[0] == '/' ? 1 : 0;
        if (path.size() > drive + 1 && g_ascii_isalpha(path[drive]) &&
            (path[drive + 1] == ':' || path[drive + 1] == '|')) {
            path.erase(0, drive);
            path[1] = ':';
        }
        out->kind = XmlLocation::Kind::kFile;
        out->path = path;
        return !path.empty();
    }
    return false;
}

Status createArvDevice(const DeviceModule& device, ArvDevicePtr* out) {
    const std::string where = "camera '" + device.info().id + "': ";
    const std::vector<std::string> urls = xmlUrls(device);
    if (urls.empty()) {
        return {StatusCode::kUnavailable,
                where + "the vendor driver does not say where the camera description is"};
    }
    Status last;
    for (const std::string& url : urls) {
        std::string xml;
        last = loadXml(device, url, &xml);
        if (!last.ok()) continue;

        ArvDevicePtr arv(ARV_DEVICE(g_object_new(deviceType(), nullptr)));
        self(arv.get())->device = &device;
        self(arv.get())->genicam = arv_gc_new(arv.get(), xml.data(), xml.size());
        if (self(arv.get())->genicam == nullptr) {
            last = {StatusCode::kInternal, "the camera description cannot be parsed"};
            continue;
        }
        // 超出范围的值、只读的参数由描述文件拦下来，不发给相机。
        arv_device_set_range_check_policy(arv.get(), ARV_RANGE_CHECK_POLICY_ENABLE);
        arv_device_set_access_check_policy(arv.get(), ARV_ACCESS_CHECK_POLICY_ENABLE);
        *out = std::move(arv);
        return Status::Ok();
    }
    return {last.code() == StatusCode::kInternal ? StatusCode::kUnavailable : last.code(),
            where + last.message()};
}

}  // namespace acquire_gentl
}  // namespace oi
