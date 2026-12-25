// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模拟相机（fake_libusb.cpp、fake_gentl.cpp）共用的寄存器地址和描述它们的 GenICam XML。只给测试用。
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace fake_genicam {

// 厂商、型号、序列号，照 USB3 Vision 的启动寄存器放
constexpr std::uint32_t kVendorName = 0x0004;
constexpr std::uint32_t kModelName = 0x0044;
constexpr std::uint32_t kSerialNumber = 0x0144;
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

constexpr std::uint32_t kPixelFormatMono8 = 0x01080001;

inline std::string integerNode(const std::string& name, std::uint32_t address, const char* access) {
    return "<IntReg Name=\"" + name + "\" NameSpace=\"Standard\"><Address>" +
           std::to_string(address) + "</Address><Length>4</Length><AccessMode>" + access +
           "</AccessMode><pPort>Device</pPort><Sign>Unsigned</Sign>"
           "<Endianess>LittleEndian</Endianess></IntReg>\n";
}

inline std::string commandNode(const std::string& name, std::uint32_t address) {
    return "<Command Name=\"" + name + "\" NameSpace=\"Standard\"><pValue>" + name +
           "Reg</pValue><CommandValue>1</CommandValue></Command>\n" +
           integerNode(name + "Reg", address, "WO");
}

inline std::string enumNode(const std::string& name, std::uint32_t address,
                            const std::vector<std::pair<std::string, std::uint32_t>>& entries) {
    std::string out = "<Enumeration Name=\"" + name + "\" NameSpace=\"Standard\">";
    for (const auto& entry : entries) {
        out += "<EnumEntry Name=\"" + entry.first + "\" NameSpace=\"Standard\"><Value>" +
               std::to_string(entry.second) + "</Value></EnumEntry>";
    }
    return out + "<pValue>" + name + "Reg</pValue></Enumeration>\n" +
           integerNode(name + "Reg", address, "RW");
}

inline std::string stringNode(const std::string& name, std::uint32_t address) {
    return "<StringReg Name=\"" + name + "\" NameSpace=\"Standard\"><Address>" +
           std::to_string(address) +
           "</Address><Length>64</Length><AccessMode>RO</AccessMode>"
           "<pPort>Device</pPort></StringReg>\n";
}

// name 是相机的型号名，formats 是它支持的像素格式和编码。
inline std::string makeXml(const std::string& name,
                           const std::vector<std::pair<std::string, std::uint32_t>>& formats) {
    std::string xml =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<RegisterDescription ModelName=\"" +
        name +
        "\" VendorName=\"OpenInspect\" "
        "StandardNameSpace=\"None\" SchemaMajorVersion=\"1\" SchemaMinorVersion=\"0\" "
        "SchemaSubMinorVersion=\"1\" MajorVersion=\"1\" MinorVersion=\"0\" SubMinorVersion=\"0\" "
        "ProductGuid=\"0\" VersionGuid=\"0\" "
        "xmlns=\"http://www.genicam.org/GenApi/Version_1_0\">\n"
        "<Category Name=\"Root\" NameSpace=\"Standard\">";
    for (const char* feature :
         {"DeviceVendorName", "DeviceModelName", "DeviceSerialNumber", "Width", "Height",
          "PixelFormat", "PayloadSize", "AcquisitionMode", "AcquisitionStart", "AcquisitionStop",
          "AcquisitionFrameRate", "TriggerMode", "TriggerSource", "TriggerSoftware", "ExposureAuto",
          "ExposureTime", "Gain", "GainRaw", "BlackLevel"}) {
        xml += std::string("<pFeature>") + feature + "</pFeature>";
    }
    xml += "</Category>\n";
    xml += stringNode("DeviceVendorName", kVendorName);
    xml += stringNode("DeviceModelName", kModelName);
    xml += stringNode("DeviceSerialNumber", kSerialNumber);
    xml += integerNode("Width", kWidth, "RW");
    xml += integerNode("Height", kHeight, "RW");
    xml += enumNode("PixelFormat", kPixelFormat, formats);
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

}  // namespace fake_genicam
