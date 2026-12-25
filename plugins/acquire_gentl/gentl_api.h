// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 相机厂商的 GenTL 驱动（.cti 文件，其实是动态库）导出的 C 接口。照 EMVA 公开的《GenICam GenTL
// Standard》1.6 自己写的，只有本插件用到的部分；不要换成 GenICam 官方的 GenTL.h（它的许可证不在
// 白名单）。https://www.emva.org/standards-technology/genicam/genicam-downloads/
//
// 标准规定 Windows 上用 __stdcall，x64 上只有一种调用约定，写不写都一样，所以没有写。
#pragma once

#include <cstddef>
#include <cstdint>

namespace oi {
namespace acquire_gentl {
namespace gentl {

using Handle = void*;
using Error = std::int32_t;
using Bool8 = std::uint8_t;  // 标准里的 bool8_t，1 个字节

// 返回值
constexpr Error kSuccess = 0;
constexpr Error kError = -1001;
constexpr Error kNotInitialized = -1002;
constexpr Error kNotImplemented = -1003;
constexpr Error kResourceInUse = -1004;
constexpr Error kAccessDenied = -1005;
constexpr Error kInvalidHandle = -1006;
constexpr Error kInvalidId = -1007;
constexpr Error kNoData = -1008;
constexpr Error kInvalidParameter = -1009;
constexpr Error kIo = -1010;
constexpr Error kTimeout = -1011;
constexpr Error kAbort = -1012;
constexpr Error kInvalidBuffer = -1013;
constexpr Error kNotAvailable = -1014;
constexpr Error kInvalidAddress = -1015;
constexpr Error kBufferTooSmall = -1016;
constexpr Error kInvalidIndex = -1017;
constexpr Error kInvalidValue = -1019;
constexpr Error kResourceExhausted = -1020;
constexpr Error kOutOfMemory = -1021;
constexpr Error kBusy = -1022;

constexpr std::uint64_t kInfinite = 0xFFFFFFFFFFFFFFFFULL;

// *GetInfo 返回的数据类型（INFO_DATATYPE）。只用来认出字符串，数值按长度读。
using DataType = std::int32_t;
constexpr DataType kTypeString = 1;
constexpr DataType kTypeUint32 = 6;
constexpr DataType kTypeUint64 = 8;
constexpr DataType kTypePtr = 10;
constexpr DataType kTypeBool8 = 11;
constexpr DataType kTypeSize = 12;

// 查什么（TL_INFO_CMD、INTERFACE_INFO_CMD、DEVICE_INFO_CMD 等）
using InfoCommand = std::int32_t;
constexpr InfoCommand kTlVendor = 1;
constexpr InfoCommand kInterfaceTlType = 2;
constexpr InfoCommand kDeviceVendor = 1;
constexpr InfoCommand kDeviceModel = 2;
constexpr InfoCommand kDeviceTlType = 3;
constexpr InfoCommand kDeviceAccessStatus = 5;
constexpr InfoCommand kDeviceSerialNumber = 7;
constexpr InfoCommand kDeviceTimestampFrequency = 9;
constexpr InfoCommand kUrlUrl = 0;
constexpr InfoCommand kStreamPayloadSize = 7;
constexpr InfoCommand kStreamDefinesPayloadSize = 9;
constexpr InfoCommand kStreamMinBuffers = 12;
constexpr InfoCommand kStreamBufferAlignment = 13;
constexpr InfoCommand kEventSizeMax = 3;

constexpr InfoCommand kBufferBase = 0;
constexpr InfoCommand kBufferSize = 1;
constexpr InfoCommand kBufferTimestamp = 3;
constexpr InfoCommand kBufferIsIncomplete = 7;
constexpr InfoCommand kBufferSizeFilled = 9;
constexpr InfoCommand kBufferWidth = 10;
constexpr InfoCommand kBufferHeight = 11;
constexpr InfoCommand kBufferXPadding = 14;
constexpr InfoCommand kBufferFrameId = 16;
constexpr InfoCommand kBufferImagePresent = 17;
constexpr InfoCommand kBufferImageOffset = 18;
constexpr InfoCommand kBufferPayloadType = 19;
constexpr InfoCommand kBufferPixelFormat = 20;
constexpr InfoCommand kBufferPixelFormatNamespace = 21;
constexpr InfoCommand kBufferDeliveredHeight = 22;
constexpr InfoCommand kBufferTimestampNs = 28;

constexpr InfoCommand kPartBase = 0;
constexpr InfoCommand kPartDataSize = 1;
constexpr InfoCommand kPartDataType = 2;
constexpr InfoCommand kPartDataFormat = 3;
constexpr InfoCommand kPartDataFormatNamespace = 4;
constexpr InfoCommand kPartWidth = 5;
constexpr InfoCommand kPartHeight = 6;
constexpr InfoCommand kPartXPadding = 9;
constexpr InfoCommand kPartDeliveredHeight = 11;

// kDeviceAccessStatus 的值
constexpr std::uint64_t kStatusReadOnly = 2;
constexpr std::uint64_t kStatusNoAccess = 3;
constexpr std::uint64_t kStatusBusy = 4;
constexpr std::uint64_t kStatusOpenReadWrite = 5;
constexpr std::uint64_t kStatusOpenReadOnly = 6;

// IFOpenDevice 的打开方式
constexpr std::int32_t kAccessControl = 3;
constexpr std::int32_t kAccessExclusive = 4;

// kBufferPayloadType 的值
constexpr std::uint64_t kPayloadUnknown = 0;
constexpr std::uint64_t kPayloadImage = 1;
constexpr std::uint64_t kPayloadChunkData = 4;
constexpr std::uint64_t kPayloadChunkOnly = 8;
constexpr std::uint64_t kPayloadMultiPart = 10;

// kPartDataType 的值
constexpr std::uint64_t kPart2dImage = 1;

// 像素格式编码属于哪一套。这两套用的都是 PFNC 的 32 位编码。
constexpr std::uint64_t kPixelFormatGev = 1;
constexpr std::uint64_t kPixelFormatPfnc32 = 4;

constexpr std::int32_t kEventNewBuffer = 1;
constexpr std::int32_t kQueueAllDiscard = 4;
constexpr std::int32_t kStartDefault = 0;
constexpr std::int32_t kStopDefault = 0;
constexpr std::int32_t kStopKill = 1;

// 新图事件的数据。标准里按 1 字节对齐，两个指针本来就紧挨着，不用另外写。
struct NewBufferEvent {
    Handle buffer = nullptr;
    void* user = nullptr;
};
static_assert(sizeof(NewBufferEvent) == 2 * sizeof(void*), "GenTL event layout");

// 导出的函数，成员名就是导出名。名字里的 what 是查什么；size 进去是缓冲区大小，出来是实际大小。
struct Api {
    Error (*GCInitLib)() = nullptr;
    Error (*GCCloseLib)() = nullptr;
    Error (*GCGetLastError)(Error* code, char* text, std::size_t* size) = nullptr;
    Error (*GCReadPort)(Handle port, std::uint64_t address, void* data,
                        std::size_t* size) = nullptr;
    Error (*GCWritePort)(Handle port, std::uint64_t address, const void* data,
                         std::size_t* size) = nullptr;
    Error (*GCGetPortURL)(Handle port, char* url, std::size_t* size) = nullptr;
    Error (*GCRegisterEvent)(Handle source, std::int32_t event_id, Handle* event) = nullptr;
    Error (*GCUnregisterEvent)(Handle source, std::int32_t event_id) = nullptr;
    Error (*EventGetData)(Handle event, void* data, std::size_t* size,
                          std::uint64_t timeout_ms) = nullptr;
    Error (*EventGetInfo)(Handle event, InfoCommand what, DataType* type, void* data,
                          std::size_t* size) = nullptr;
    Error (*EventKill)(Handle event) = nullptr;
    Error (*TLOpen)(Handle* tl) = nullptr;
    Error (*TLClose)(Handle tl) = nullptr;
    Error (*TLGetInfo)(Handle tl, InfoCommand what, DataType* type, void* data,
                       std::size_t* size) = nullptr;
    Error (*TLUpdateInterfaceList)(Handle tl, Bool8* changed, std::uint64_t timeout_ms) = nullptr;
    Error (*TLGetNumInterfaces)(Handle tl, std::uint32_t* count) = nullptr;
    Error (*TLGetInterfaceID)(Handle tl, std::uint32_t index, char* id,
                              std::size_t* size) = nullptr;
    Error (*TLGetInterfaceInfo)(Handle tl, const char* id, InfoCommand what, DataType* type,
                                void* data, std::size_t* size) = nullptr;
    Error (*TLOpenInterface)(Handle tl, const char* id, Handle* itf) = nullptr;
    Error (*IFClose)(Handle itf) = nullptr;
    Error (*IFUpdateDeviceList)(Handle itf, Bool8* changed, std::uint64_t timeout_ms) = nullptr;
    Error (*IFGetNumDevices)(Handle itf, std::uint32_t* count) = nullptr;
    Error (*IFGetDeviceID)(Handle itf, std::uint32_t index, char* id, std::size_t* size) = nullptr;
    Error (*IFGetDeviceInfo)(Handle itf, const char* id, InfoCommand what, DataType* type,
                             void* data, std::size_t* size) = nullptr;
    Error (*IFOpenDevice)(Handle itf, const char* id, std::int32_t access,
                          Handle* device) = nullptr;
    Error (*DevClose)(Handle device) = nullptr;
    Error (*DevGetPort)(Handle device, Handle* port) = nullptr;
    Error (*DevGetInfo)(Handle device, InfoCommand what, DataType* type, void* data,
                        std::size_t* size) = nullptr;
    Error (*DevGetDataStreamID)(Handle device, std::uint32_t index, char* id,
                                std::size_t* size) = nullptr;
    Error (*DevOpenDataStream)(Handle device, const char* id, Handle* stream) = nullptr;
    Error (*DSClose)(Handle stream) = nullptr;
    Error (*DSGetInfo)(Handle stream, InfoCommand what, DataType* type, void* data,
                       std::size_t* size) = nullptr;
    Error (*DSAnnounceBuffer)(Handle stream, void* memory, std::size_t size, void* user,
                              Handle* buffer) = nullptr;
    Error (*DSAllocAndAnnounceBuffer)(Handle stream, std::size_t size, void* user,
                                      Handle* buffer) = nullptr;
    Error (*DSRevokeBuffer)(Handle stream, Handle buffer, void** memory, void** user) = nullptr;
    Error (*DSQueueBuffer)(Handle stream, Handle buffer) = nullptr;
    Error (*DSFlushQueue)(Handle stream, std::int32_t operation) = nullptr;
    Error (*DSStartAcquisition)(Handle stream, std::int32_t flags, std::uint64_t count) = nullptr;
    Error (*DSStopAcquisition)(Handle stream, std::int32_t flags) = nullptr;
    Error (*DSGetBufferInfo)(Handle stream, Handle buffer, InfoCommand what, DataType* type,
                             void* data, std::size_t* size) = nullptr;
    // 下面几个是 1.1、1.4 版标准加的，老的驱动没有，用之前要看是不是空指针。
    Error (*GCGetNumPortURLs)(Handle port, std::uint32_t* count) = nullptr;
    Error (*GCGetPortURLInfo)(Handle port, std::uint32_t index, InfoCommand what, DataType* type,
                              void* data, std::size_t* size) = nullptr;
    Error (*DSGetNumBufferParts)(Handle stream, Handle buffer, std::uint32_t* count) = nullptr;
    Error (*DSGetBufferPartInfo)(Handle stream, Handle buffer, std::uint32_t index,
                                 InfoCommand what, DataType* type, void* data,
                                 std::size_t* size) = nullptr;
};

}  // namespace gentl
}  // namespace acquire_gentl
}  // namespace oi
