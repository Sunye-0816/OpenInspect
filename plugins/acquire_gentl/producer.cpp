// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "producer.h"

#include <glib.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <set>
#include <system_error>
#include <utility>

#include "oi/platform.h"

namespace oi {
namespace acquire_gentl {
namespace {

namespace fs = std::filesystem;

// 更新接口、相机列表时最多等多久。GigE 相机收到广播后最多过 1 秒才回应。
constexpr std::uint64_t kUpdateTimeoutMs = 1000;

struct GFree {
    void operator()(char* text) const { g_free(text); }
};
using GText = std::unique_ptr<char, GFree>;

std::string environment(const char* name) {
    const char* value = g_getenv(name);  // Windows 上也是 UTF-8
    return value != nullptr ? value : "";
}

bool isProducerFile(const fs::path& path) {
    std::error_code ec;
    const std::string extension = path.extension().u8string();
    return g_ascii_strcasecmp(extension.c_str(), ".cti") == 0 && fs::is_regular_file(path, ec);
}

std::string lower(const std::string& text) {
    std::string out = text;
    for (char& c : out) c = g_ascii_tolower(c);
    return out;
}

template <typename Function>
bool resolve(void* library, const char* name, Function* out) {
    *out = reinterpret_cast<Function>(findSymbol(library, name));
    return *out != nullptr;
}

// 返回缺的必需函数，都有时返回空字符串。
std::string resolveApi(void* library, gentl::Api* api) {
#define OI_GENTL_REQUIRED(name) \
    if (!resolve(library, #name, &api->name)) return #name
    OI_GENTL_REQUIRED(GCInitLib);
    OI_GENTL_REQUIRED(GCCloseLib);
    OI_GENTL_REQUIRED(GCGetLastError);
    OI_GENTL_REQUIRED(GCReadPort);
    OI_GENTL_REQUIRED(GCWritePort);
    OI_GENTL_REQUIRED(GCGetPortURL);
    OI_GENTL_REQUIRED(GCRegisterEvent);
    OI_GENTL_REQUIRED(GCUnregisterEvent);
    OI_GENTL_REQUIRED(EventGetData);
    OI_GENTL_REQUIRED(EventGetInfo);
    OI_GENTL_REQUIRED(EventKill);
    OI_GENTL_REQUIRED(TLOpen);
    OI_GENTL_REQUIRED(TLClose);
    OI_GENTL_REQUIRED(TLGetInfo);
    OI_GENTL_REQUIRED(TLUpdateInterfaceList);
    OI_GENTL_REQUIRED(TLGetNumInterfaces);
    OI_GENTL_REQUIRED(TLGetInterfaceID);
    OI_GENTL_REQUIRED(TLGetInterfaceInfo);
    OI_GENTL_REQUIRED(TLOpenInterface);
    OI_GENTL_REQUIRED(IFClose);
    OI_GENTL_REQUIRED(IFUpdateDeviceList);
    OI_GENTL_REQUIRED(IFGetNumDevices);
    OI_GENTL_REQUIRED(IFGetDeviceID);
    OI_GENTL_REQUIRED(IFGetDeviceInfo);
    OI_GENTL_REQUIRED(IFOpenDevice);
    OI_GENTL_REQUIRED(DevClose);
    OI_GENTL_REQUIRED(DevGetPort);
    OI_GENTL_REQUIRED(DevGetInfo);
    OI_GENTL_REQUIRED(DevGetDataStreamID);
    OI_GENTL_REQUIRED(DevOpenDataStream);
    OI_GENTL_REQUIRED(DSClose);
    OI_GENTL_REQUIRED(DSGetInfo);
    OI_GENTL_REQUIRED(DSAnnounceBuffer);
    OI_GENTL_REQUIRED(DSAllocAndAnnounceBuffer);
    OI_GENTL_REQUIRED(DSRevokeBuffer);
    OI_GENTL_REQUIRED(DSQueueBuffer);
    OI_GENTL_REQUIRED(DSFlushQueue);
    OI_GENTL_REQUIRED(DSStartAcquisition);
    OI_GENTL_REQUIRED(DSStopAcquisition);
    OI_GENTL_REQUIRED(DSGetBufferInfo);
#undef OI_GENTL_REQUIRED
    resolve(library, "GCGetNumPortURLs", &api->GCGetNumPortURLs);
    resolve(library, "GCGetPortURLInfo", &api->GCGetPortURLInfo);
    resolve(library, "DSGetNumBufferParts", &api->DSGetNumBufferParts);
    resolve(library, "DSGetBufferPartInfo", &api->DSGetBufferPartInfo);
    return "";
}

const char* errorName(gentl::Error code) {
    switch (code) {
        case gentl::kNotInitialized:
            return "not initialized";
        case gentl::kNotImplemented:
            return "not implemented";
        case gentl::kResourceInUse:
            return "resource in use";
        case gentl::kAccessDenied:
            return "access denied";
        case gentl::kInvalidHandle:
            return "invalid handle";
        case gentl::kInvalidId:
            return "invalid ID";
        case gentl::kNoData:
            return "no data";
        case gentl::kInvalidParameter:
            return "invalid parameter";
        case gentl::kIo:
            return "I/O error";
        case gentl::kTimeout:
            return "timeout";
        case gentl::kAbort:
            return "aborted";
        case gentl::kNotAvailable:
            return "not available";
        case gentl::kInvalidAddress:
            return "invalid address";
        case gentl::kResourceExhausted:
            return "resource exhausted";
        case gentl::kOutOfMemory:
            return "out of memory";
        case gentl::kBusy:
            return "busy";
        default:
            return "error";
    }
}

// 按编号取 ID 一类的字符串，读法和 *GetInfo 一样，只是没有类型。
template <typename Call>
bool readId(Call call, std::string* out) {
    return readText(
        [&call](gentl::DataType* type, void* data, std::size_t* size) {
            *type = gentl::kTypeString;
            return call(static_cast<char*>(data), size);
        },
        out);
}

// 相机的接口类型，换成 CameraDeviceInfo::transport 的写法。
std::string transportName(const std::string& type) {
    static const std::map<std::string, std::string> kNames = {
        {"gev", "gige"}, {"u3v", "usb3"}, {"cxp", "cxp"}, {"cl", "cl"}, {"clhs", "clhs"}};
    const auto it = kNames.find(lower(type));
    return it != kNames.end() ? it->second : "other";
}

// 本进程开着的相机（CameraDeviceInfo::id）。
std::set<std::string>& openIds() {
    static std::set<std::string> ids;
    return ids;
}

// 找到的一台相机，带着它所在的接口，留着就能直接打开。
struct Found {
    CameraDeviceInfo info;
    std::string device_id;  // 驱动给的原文，打开时要用
    std::shared_ptr<InterfaceModule> itf;
    bool open_here = false;
    bool own_vendor = false;  // 驱动和相机是同一家的
};

// 驱动说的“现在能不能打开”换成 problem。
Status accessProblem(std::uint64_t access) {
    switch (access) {
        case gentl::kStatusReadOnly:
        case gentl::kStatusBusy:
        case gentl::kStatusOpenReadWrite:
        case gentl::kStatusOpenReadOnly:
            return {StatusCode::kUnavailable, "the camera is in use by another program"};
        case gentl::kStatusNoAccess:
            return {StatusCode::kFailedPrecondition,
                    "the vendor driver cannot access the camera (for a GigE camera, check that its "
                    "IP address is in the same subnet as the network card)"};
        default:
            return Status::Ok();
    }
}

// 更新一个接口的相机列表，加到 out 后面。
Status scanInterfaceLocked(const std::shared_ptr<InterfaceModule>& itf, std::vector<Found>* out) {
    const gentl::Api& api = itf->api();
    gentl::Bool8 changed = 0;
    gentl::Error code = api.IFUpdateDeviceList(itf->handle(), &changed, kUpdateTimeoutMs);
    // 有的驱动把“这段时间里没有变化”报成超时。
    if (code != gentl::kSuccess && code != gentl::kTimeout) {
        return itf->producer().error(code, "update the camera list");
    }
    std::uint32_t count = 0;
    code = api.IFGetNumDevices(itf->handle(), &count);
    if (code != gentl::kSuccess) return itf->producer().error(code, "count the cameras");

    std::vector<Found> found;
    for (std::uint32_t i = 0; i < count; ++i) {
        Found camera;
        camera.itf = itf;
        if (!readId(
                [&](char* text, std::size_t* size) {
                    return api.IFGetDeviceID(itf->handle(), i, text, size);
                },
                &camera.device_id)) {
            continue;
        }
        const auto info = [&](gentl::InfoCommand what) {
            return InfoCall(
                [&api, &itf, &camera, what](gentl::DataType* type, void* data, std::size_t* size) {
                    return api.IFGetDeviceInfo(itf->handle(), camera.device_id.c_str(), what, type,
                                               data, size);
                });
        };
        const auto text = [&info](gentl::InfoCommand what) {
            std::string value;
            return readText(info(what), &value) ? cleanText(value) : std::string();
        };
        camera.info.vendor = text(gentl::kDeviceVendor);
        camera.info.model = text(gentl::kDeviceModel);
        camera.info.serial = text(gentl::kDeviceSerialNumber);
        const std::string type = text(gentl::kDeviceTlType);
        camera.info.transport = transportName(type.empty() ? itf->type() : type);
        if (!camera.info.model.empty() && !camera.info.serial.empty()) {
            camera.info.id = (camera.info.vendor.empty() ? "" : camera.info.vendor + "-") +
                             camera.info.model + "-" + camera.info.serial;
        } else {
            camera.info.id = cleanText(camera.device_id);
        }
        std::uint64_t access = 0;
        if (readNumber(info(gentl::kDeviceAccessStatus), &access)) {
            camera.info.problem = accessProblem(access);
        }
        const std::string vendor = lower(camera.info.vendor);
        const std::string tl_vendor = lower(itf->tl().vendor());
        camera.own_vendor =
            !vendor.empty() && !tl_vendor.empty() &&
            (tl_vendor.find(vendor) != std::string::npos || vendor.find(tl_vendor) == 0);
        found.push_back(std::move(camera));
    }

    // 序列号都写成一样的几台相机，用驱动给的 ID 区分。
    std::map<std::string, int> same_id;
    for (const Found& camera : found) ++same_id[camera.info.id];
    for (Found& camera : found) {
        if (same_id[camera.info.id] > 1) camera.info.id = cleanText(camera.device_id);
        camera.open_here = openIds().count(camera.info.id) > 0;
        if (camera.open_here) camera.info.problem = Status::Ok();
        out->push_back(std::move(camera));
    }
    return Status::Ok();
}

// 几个驱动、几块网卡找到同一台时留哪个：本进程开着的，能打开的，厂商自己的驱动，都一样时留先找到的。
bool better(const Found& a, const Found& b) {
    if (a.open_here != b.open_here) return a.open_here;
    if (a.info.problem.ok() != b.info.problem.ok()) return a.info.problem.ok();
    return a.own_vendor && !b.own_vendor;
}

struct Problems {
    void add(const std::string& file, const Status& st) {
        if (code == StatusCode::kOk) code = st.code();
        if (!text.empty()) text += "; ";
        text += file + ": " + st.message();
    }
    Status status() const { return code == StatusCode::kOk ? Status::Ok() : Status(code, text); }

    StatusCode code = StatusCode::kOk;
    std::string text;
};

// 用一个驱动找相机。
void scanProducerLocked(const std::string& path, std::vector<Found>* out, Problems* problems) {
    const std::string file = fs::u8path(path).filename().u8string();
    std::shared_ptr<Producer> producer;
    std::shared_ptr<TransportLayer> tl;
    Status st = Producer::loadLocked(path, &producer);
    if (st.ok()) st = TransportLayer::openLocked(producer, &tl);
    if (!st.ok()) {
        problems->add(file, st);
        return;
    }
    const gentl::Api& api = tl->api();
    gentl::Bool8 changed = 0;
    gentl::Error code = api.TLUpdateInterfaceList(tl->handle(), &changed, kUpdateTimeoutMs);
    std::uint32_t count = 0;
    if (code == gentl::kSuccess || code == gentl::kTimeout) {
        code = api.TLGetNumInterfaces(tl->handle(), &count);
    }
    if (code != gentl::kSuccess) {
        problems->add(file, producer->error(code, "list the interfaces"));
        TransportLayer::dropLocked(std::move(tl));
        return;
    }
    // 先把 ID 都读出来：后面打开接口、更新列表时编号可能会变。
    std::vector<std::string> ids;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string id;
        if (readId(
                [&](char* text, std::size_t* size) {
                    return api.TLGetInterfaceID(tl->handle(), i, text, size);
                },
                &id)) {
            ids.push_back(std::move(id));
        }
    }
    for (const std::string& id : ids) {
        std::shared_ptr<InterfaceModule> itf;
        st = InterfaceModule::openLocked(tl, id, &itf);
        if (st.ok()) st = scanInterfaceLocked(itf, out);
        if (!st.ok()) problems->add(file, st);
    }
}

Status scanAllLocked(std::vector<Found>* out) {
    std::vector<Found> all;
    Problems problems;
    for (const std::string& path : findProducerFiles()) {
        scanProducerLocked(path, &all, &problems);
    }
    for (Found& camera : all) {
        const auto same = std::find_if(out->begin(), out->end(), [&camera](const Found& other) {
            return other.info.id == camera.info.id;
        });
        if (same == out->end()) {
            out->push_back(std::move(camera));
        } else if (better(camera, *same)) {
            *same = std::move(camera);
        }
    }
    return problems.status();
}

// 上次在哪里找到这台相机：断线重连时先只看那个接口，不用把每块网卡都等一遍。
struct Location {
    std::string producer;
    std::string itf;
};
std::map<std::string, Location>& lastLocations() {
    static std::map<std::string, Location> locations;
    return locations;
}

const Found* match(const std::vector<Found>& cameras, const std::string& id) {
    for (const Found& camera : cameras) {
        if (camera.info.id == id) return &camera;
    }
    for (const Found& camera : cameras) {
        if (camera.device_id == id || cleanText(camera.device_id) == id) return &camera;
    }
    return nullptr;
}

bool rescanLastLocationLocked(const std::string& id, std::vector<Found>* out) {
    const auto it = lastLocations().find(id);
    if (it == lastLocations().end()) return false;
    std::shared_ptr<Producer> producer;
    std::shared_ptr<TransportLayer> tl;
    std::shared_ptr<InterfaceModule> itf;
    if (!Producer::loadLocked(it->second.producer, &producer).ok() ||
        !TransportLayer::openLocked(producer, &tl).ok()) {
        return false;
    }
    gentl::Bool8 changed = 0;
    tl->api().TLUpdateInterfaceList(tl->handle(), &changed, kUpdateTimeoutMs);
    return InterfaceModule::openLocked(tl, it->second.itf, &itf).ok() &&
           scanInterfaceLocked(itf, out).ok();
}

}  // namespace

std::mutex& gentlMutex() {
    static std::mutex mutex;
    return mutex;
}

std::vector<std::string> findProducerFiles() {
    std::string list = environment("OI_GENTL_PATH");
    if (list.empty()) list = environment("GENICAM_GENTL64_PATH");

    std::vector<std::string> out;
    std::set<fs::path> seen;
    const auto add = [&out, &seen](const fs::path& file) {
        std::error_code ec;
        fs::path real = fs::canonical(file, ec);
        if (ec) real = file;  // Windows 上有的虚拟盘查不出真实路径，照样能加载
        if (seen.insert(real).second) out.push_back(real.u8string());
    };
    std::size_t begin = 0;
    while (begin <= list.size()) {
        const std::size_t end = std::min(list.find(G_SEARCHPATH_SEPARATOR, begin), list.size());
        std::string item = list.substr(begin, end - begin);
        begin = end + 1;
        item.erase(std::remove(item.begin(), item.end(), '"'), item.end());
        const std::string trimmed = cleanText(item);
        if (trimmed.empty()) continue;

        const fs::path path = fs::u8path(trimmed);
        std::error_code ec;
        if (isProducerFile(path)) {
            add(path);
            continue;
        }
        std::vector<fs::path> files;
        fs::directory_iterator it(path, fs::directory_options::skip_permission_denied, ec);
        for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (isProducerFile(it->path())) files.push_back(it->path());
        }
        std::sort(files.begin(), files.end());
        for (const fs::path& file : files) add(file);
    }
    return out;
}

std::string cleanText(const std::string& text) {
    std::string valid = text;
    if (g_utf8_validate(text.c_str(), -1, nullptr) == FALSE) {
        GText converted(g_locale_to_utf8(text.c_str(), -1, nullptr, nullptr, nullptr));
        if (!converted) converted.reset(g_utf8_make_valid(text.c_str(), -1));
        valid = converted.get();
    }
    std::string out;
    for (const char c : valid) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x20 && byte != 0x7F) out.push_back(c);
    }
    const std::size_t first = out.find_first_not_of(' ');
    if (first == std::string::npos) return "";
    return out.substr(first, out.find_last_not_of(' ') - first + 1);
}

bool readText(const InfoCall& call, std::string* out) {
    std::vector<char> buffer(512, '\0');
    gentl::DataType type = 0;
    std::size_t size = buffer.size();
    gentl::Error code = call(&type, buffer.data(), &size);
    if (code == gentl::kBufferTooSmall) {
        size = 0;
        if (call(&type, nullptr, &size) != gentl::kSuccess || size == 0) return false;
        buffer.assign(size, '\0');
        code = call(&type, buffer.data(), &size);
    }
    if (code != gentl::kSuccess || type != gentl::kTypeString) return false;
    const std::size_t used = std::min(size, buffer.size());
    out->assign(buffer.data(), used);
    out->resize(std::min(out->find('\0'), out->size()));
    return true;
}

bool readNumber(const InfoCall& call, std::uint64_t* out) {
    // 各家给的宽度不一样（4 字节、8 字节、1 字节的布尔），按实际长度读，低位在前。
    std::array<unsigned char, 16> buffer{};
    gentl::DataType type = 0;
    std::size_t size = sizeof(std::uint64_t);
    if (call(&type, buffer.data(), &size) != gentl::kSuccess || size == 0 ||
        size > sizeof(std::uint64_t) || type == gentl::kTypeString) {
        return false;
    }
    std::uint64_t value = 0;
    std::memcpy(&value, buffer.data(), size);
    *out = value;
    return true;
}

Status Producer::loadLocked(const std::string& path, std::shared_ptr<Producer>* out) {
    // 程序退出时不析构：那时候再去调用厂商的驱动，可能卡住或者崩溃。
    static auto& loaded = *new std::map<std::string, std::shared_ptr<Producer>>();
    const auto it = loaded.find(path);
    if (it != loaded.end()) {
        *out = it->second;
        return Status::Ok();
    }
    void* library = nullptr;
    const Status st = loadLibrary(path, &library);
    if (!st.ok()) return st;
    auto producer = std::make_shared<Producer>();
    producer->path_ = path;
    const std::string missing = resolveApi(library, &producer->api_);
    if (!missing.empty()) {
        return {StatusCode::kFailedPrecondition,
                "not a usable GenTL producer: it does not export " + missing};
    }
    loaded[path] = producer;
    *out = std::move(producer);
    return Status::Ok();
}

Status Producer::error(gentl::Error code, const std::string& what) const {
    std::string message = "cannot " + what + ": " + errorName(code) + " (" + std::to_string(code);
    std::array<char, 1024> text{};
    gentl::Error last = 0;
    std::size_t size = text.size() - 1;
    if (api_.GCGetLastError(&last, text.data(), &size) == gentl::kSuccess && last == code) {
        const std::string detail = cleanText(text.data());
        if (!detail.empty()) message += ", " + detail;
    }
    message += ")";

    switch (code) {
        case gentl::kResourceInUse:
        case gentl::kAccessDenied:
        case gentl::kBusy:
        case gentl::kTimeout:
        case gentl::kIo:
        case gentl::kNotAvailable:
            return {StatusCode::kUnavailable, message};
        case gentl::kInvalidId:
            return {StatusCode::kNotFound, message};
        case gentl::kInvalidParameter:
        case gentl::kInvalidValue:
            return {StatusCode::kInvalidArgument, message};
        default:
            return {StatusCode::kInternal, message};
    }
}

Status TransportLayer::openLocked(const std::shared_ptr<Producer>& producer,
                                  std::shared_ptr<TransportLayer>* out) {
    *out = producer->opened_;
    if (*out) return Status::Ok();

    const gentl::Api& api = producer->api();
    gentl::Error code = api.GCInitLib();
    if (code != gentl::kSuccess) return producer->error(code, "initialize the driver");
    std::shared_ptr<TransportLayer> tl(new TransportLayer(producer));
    code = api.TLOpen(&tl->handle_);
    if (code != gentl::kSuccess || tl->handle_ == nullptr) {
        tl->handle_ = nullptr;
        return producer->error(code, "open the transport layer");
    }
    std::string vendor;
    if (readText(
            [&](gentl::DataType* type, void* data, std::size_t* size) {
                return api.TLGetInfo(tl->handle_, gentl::kTlVendor, type, data, size);
            },
            &vendor)) {
        tl->vendor_ = cleanText(vendor);
    }
    producer->opened_ = tl;
    *out = std::move(tl);
    return Status::Ok();
}

void TransportLayer::dropLocked(std::shared_ptr<TransportLayer> tl) {
    std::shared_ptr<TransportLayer>& kept = tl->producer_->opened_;
    if (kept == tl && tl.use_count() == 2) kept.reset();
}

TransportLayer::~TransportLayer() {
    if (handle_ != nullptr) api().TLClose(handle_);
    api().GCCloseLib();
}

Status InterfaceModule::openLocked(const std::shared_ptr<TransportLayer>& tl, const std::string& id,
                                   std::shared_ptr<InterfaceModule>* out) {
    *out = tl->interfaces_[id].lock();
    if (*out) return Status::Ok();

    const gentl::Api& api = tl->api();
    std::shared_ptr<InterfaceModule> itf(new InterfaceModule(tl, id));
    const gentl::Error code = api.TLOpenInterface(tl->handle(), id.c_str(), &itf->handle_);
    if (code != gentl::kSuccess || itf->handle_ == nullptr) {
        itf->handle_ = nullptr;
        return tl->producer().error(code, "open interface '" + cleanText(id) + "'");
    }
    std::string type;
    if (readText(
            [&](gentl::DataType* data_type, void* data, std::size_t* size) {
                return api.TLGetInterfaceInfo(tl->handle(), id.c_str(), gentl::kInterfaceTlType,
                                              data_type, data, size);
            },
            &type)) {
        itf->type_ = cleanText(type);
    }
    tl->interfaces_[id] = itf;
    *out = std::move(itf);
    return Status::Ok();
}

InterfaceModule::~InterfaceModule() {
    if (handle_ != nullptr) api().IFClose(handle_);
}

DeviceModule::~DeviceModule() {
    if (handle_ != nullptr) {
        api().DevClose(handle_);
        openIds().erase(info_.id);
    }
}

Status listDevicesLocked(std::vector<CameraDeviceInfo>* out) {
    out->clear();
    std::vector<Found> cameras;
    const Status st = scanAllLocked(&cameras);
    for (Found& camera : cameras) {
        lastLocations()[camera.info.id] = {camera.itf->producer().path(), camera.itf->id()};
        out->push_back(std::move(camera.info));
    }
    return st;
}

Status openDeviceLocked(const std::string& id, std::unique_ptr<DeviceModule>* out) {
    std::vector<Found> cameras;
    const Found* camera = nullptr;
    if (rescanLastLocationLocked(id, &cameras)) camera = match(cameras, id);
    if (camera == nullptr || !camera->info.problem.ok()) {
        camera = nullptr;
        cameras.clear();
        const Status st = scanAllLocked(&cameras);
        camera = match(cameras, id);
        if (camera == nullptr) {
            const std::string text = "camera '" + id + "' was not found by the vendor drivers";
            return {StatusCode::kNotFound, st.ok() ? text : text + " (" + st.message() + ")"};
        }
    }
    if (camera->open_here) {
        return {StatusCode::kUnavailable, "camera '" + id + "' is already open"};
    }
    if (!camera->info.problem.ok()) {
        return {camera->info.problem.code(),
                "camera '" + id + "': " + camera->info.problem.message()};
    }

    const std::shared_ptr<InterfaceModule>& itf = camera->itf;
    const gentl::Api& api = itf->api();
    std::unique_ptr<DeviceModule> device(new DeviceModule(itf, camera->info));
    // 先要独占：各家的驱动用得最多、测得最全的就是它。只支持“控制”的再退一步。
    gentl::Error code = gentl::kError;
    for (const std::int32_t access : {gentl::kAccessExclusive, gentl::kAccessControl}) {
        code = api.IFOpenDevice(itf->handle(), camera->device_id.c_str(), access, &device->handle_);
        if (code != gentl::kNotImplemented && code != gentl::kInvalidParameter &&
            code != gentl::kInvalidValue) {
            break;
        }
    }
    if (code != gentl::kSuccess || device->handle_ == nullptr) {
        device->handle_ = nullptr;
        const Status st = itf->producer().error(code, "open camera '" + id + "'");
        const bool in_use =
            code == gentl::kResourceInUse || code == gentl::kAccessDenied || code == gentl::kBusy;
        return {
            st.code() == StatusCode::kInternal ? StatusCode::kUnavailable : st.code(),
            in_use ? st.message() + ", it is probably in use by another program" : st.message()};
    }
    openIds().insert(device->info_.id);
    code = api.DevGetPort(device->handle_, &device->port_);
    if (code != gentl::kSuccess || device->port_ == nullptr) {
        return itf->producer().error(code, "access the registers of camera '" + id + "'");
    }
    lastLocations()[device->info_.id] = {itf->producer().path(), itf->id()};
    if (id != device->info_.id) lastLocations()[id] = lastLocations()[device->info_.id];
    *out = std::move(device);
    return Status::Ok();
}

}  // namespace acquire_gentl
}  // namespace oi
