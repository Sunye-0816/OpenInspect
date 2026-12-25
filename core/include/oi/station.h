// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 工位文件：一台检测机上有哪些工位，每个工位用哪台相机、跑哪条流程、怎么存图，
// 运行记录留多久，供连续运行使用。
// 本文件是契约文件（见 AGENTS.md 第 3 节）；JSON 格式和运行时的约定见 docs/ARCHITECTURE.md
// 的“工位文件”一节。
// 这里只有数据结构和解析：不打开相机，不加载流程。插件不使用本文件，改动它不影响插件 ABI。
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "oi/camera.h"
#include "oi/status.h"

namespace oi {

// 一个工位最多几台相机。
inline constexpr std::size_t kMaxStationCameras = 8;

// 打开相机后设置的一个参数，含义同 ICamera::setFeature()：GenICam 标准特性名和字符串值。
struct StationFeature {
    std::string name;
    std::string value;
};

// 什么时候拍一张。
enum class CameraTrigger {
    // 程序不管：相机自由运行，或者由接到相机上的线触发（在 features 里设）。来一帧检测一帧。
    kCamera,
    // 程序收到一次拍照信号（PLC、OPC UA、HTTP）才拍一张：features 设完以后，程序把相机设成
    // 软件触发，每个信号执行一次 TriggerSoftware，没有信号时来的帧丢掉。
    // 只有检测服务 oi_station 能收信号。
    kCommand,
};

// 工位上的一台相机。
struct StationCamera {
    // 取到的图放进流程的哪个输入，Context 里的键名是 "input.<input>"；流程里这个输入的类型必须是
    // Image。一个工位有几台相机时各不相同，也是这台相机在接口、界面和存图文件名里的名字。
    std::string input = "image";
    // 相机驱动名，例如 "acquire.aravis"。
    std::string driver;
    // 相机 ID 或 IP、帧缓冲区个数和驱动专用的选项，原样交给 ICameraDriver::open()。
    CameraOpenSpec open;
    // 打开相机以后、start() 之前按顺序设置；断线重新打开以后再按顺序设置一遍。
    std::vector<StationFeature> features;
    // 一个工位有几台相机时，trigger 和 software_trigger_interval_ms 每台都一样。
    CameraTrigger trigger = CameraTrigger::kCamera;
    // 大于 0 时，运行时每隔这么多毫秒对这台相机执行一次 TriggerSoftware，用于测试和演示。
    // 一台相机的工位要先在 features 里把相机设成软件触发；几台相机的由程序设，每次一起拍。
    // 0 表示不发，相机自由运行或者由外部硬件触发。trigger 为 kCommand 时必须是 0。
    int software_trigger_interval_ms = 0;
};

// 什么时候把取到的图存盘。
enum class SaveImagesWhen {
    kNever,  // 不存
    kNg,     // 总判定为 FAIL，或者流程出错
    kAll,    // 每张都存
};

// 一个工位：一条流程，加一台或者拍同一个工件的几台相机。运行时每个工位一个线程，各自加载一份流程。
struct StationConfig {
    // 工位 ID：字母、数字、下划线，不以数字开头，文件内唯一。
    std::string id;
    // 流程文件的路径（UTF-8）。文件里写的相对路径已经按工位文件所在的目录解析成绝对路径。
    std::string flow_path;
    // 1~kMaxStationCameras 台，多于一台要格式版本 2。几台相机拍的是同一个工件：每台一张，凑齐了
    // 放进流程的几个输入，跑一次，算一件。
    std::vector<StationCamera> cameras;
    // 几台相机由接线触发时，到达时间相差不超过这么多毫秒的算同一件。要比几台相机的图先后到的时间差
    // 长，比两件之间的时间的一半短。只有一台相机，或者由程序叫相机拍时不用它。
    int pair_window_ms = 50;
    // 每次 grab() 最多等多少毫秒。等不到帧不算出错（触发模式下没有触发就是这样），
    // 这个值只决定停止运行时多快退出。相机的 trigger 为 kCommand，或者工位有几台相机时，
    // 也是一件最多等多久的图，要比曝光加传图的时间长。
    int grab_timeout_ms = 1000;
    // 相机打不开（启动时还没上电，或者运行中断开）时，每隔多少毫秒再试一次。
    int reconnect_interval_ms = 2000;
    SaveImagesWhen save_when = SaveImagesWhen::kNever;
    // 存图目录（UTF-8），save_when 不是 kNever 时必填；相对路径已按工位文件所在的目录解析。
    std::string save_dir;
    // 本工位存的图在目录里最多保留多少张，超出时删掉本工位最旧的；0 表示不限。几台相机的工位，
    // 一件的几张一起存、一起删。
    int save_max_files = 1000;
    // OK 件抽样存图（只有 save_when 为 kNg 时可以不是 0）：没按 kNg 存的件
    // （总判定为 PASS 或 NONE）每这么多件存一张，留着以后对比。
    // 每次开始运行后存这类件里的第 1、N+1、2N+1……件。0 表示不存。
    int save_ok_every = 0;
};

// 运行记录和记录里的图保留多久（任务 026）。只有检测服务 oi_station 记运行记录，
// oi_cli live 不管这些设置。超了从最旧的删；每项为 0 表示不限。
struct RecordsConfig {
    // 记录留多少天。删记录时连它的图一起删。
    int keep_days = 90;
    // 记录里的图留多少天。删图不删记录。
    int image_keep_days = 30;
    // 记录里的图总共最多多少 GiB（1 GiB = 2^30 字节），只算服务存下并记在库里的图。
    int image_max_gb = 20;
};

// 一个工位文件的内容。
struct StationFile {
    std::string name;
    std::vector<StationConfig> stations;
    // 顶层的 records；文件里没写时为上面的默认值。
    RecordsConfig records;
};

// 解析工位文件的 JSON 文本，检查格式和取值：未知的键、缺少的键、类型和范围、重复的工位 ID、
// 同一台相机写了两次、不是 ng 却写了 ok_every、等信号拍照却又定时触发、
// 一个工位的几台相机输入重名或者拍照方式不一样。
// 不检查相机在不在、流程文件能不能加载，这些在运行开始时检查。
// base_dir 用来把相对路径（flow、save_images 的
// dir）解析成绝对路径，为空时保持原样（按当前工作目录）。 失败时 *out 保持不变，返回
// kInvalidArgument，消息带行号和列号。
Status parseStationFile(const std::string& json_text, const std::string& base_dir,
                        StationFile* out);

// 按 UTF-8 路径读取工位文件，相对路径按文件所在的目录解析。文件打不开时返回 kNotFound。
Status loadStationFile(const std::string& utf8_path, StationFile* out);

}  // namespace oi
