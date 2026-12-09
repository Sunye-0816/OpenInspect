# 017 GigE 相机驱动插件 acquire.aravis

- 负责人：antigravity（Max 2026-12-09 在卡片上选“Aravis 直连”）
- 分支：先 `agy/017-acquire-aravis`（第 1~4 部分：插件、测试、文档），合并后再从最新的 `main` 拉
  `agy/017-oi-cli-camera`（第 5 部分：`oi_cli` 的 `cameras`、`grab`）。同一时间只开一个 PR。
- 依赖（**都合并之后**再开始，排在任务 016 之后）：
  - 契约 PR #52：相机接口 `oi/camera.h`，ABI 4；
  - 契约 PR #55：Aravis 编译集成，vcpkg 的 `camera` 特性（Aravis 0.8.36，只开 GigE Vision），
    CMake 选项 `OI_WITH_ARAVIS` 和目标 `oi::aravis`，预设 `dev-camera`、`windows-msvc-camera`，CI 的相机作业，
    以及 `dependencies.json` 里 Aravis、GLib 等的登记和插件要声明的许可证表达式；
  - Claude 另开的小 PR：Windows 上 `PluginLoader` 在插件自己的目录里找它依赖的 DLL（Aravis、GLib 的 DLL
    和插件放在一起）。

## 目标

用 Aravis 实现相机驱动 `acquire.aravis`：不装厂商 SDK，直接枚举、打开 GigE Vision 相机，按 GenICam 标准名配置参数，
自由运行或触发取图，交出 `docs/ARCHITECTURE.md`“相机”一节约定的 `oi::Image`。再给 `oi_cli` 加列相机和存图的命令，
Max 可以在工控机上用真相机验证。

## 要做

### 1. 插件骨架

- 目录 `plugins/acquire_aravis/`，在 `plugins/CMakeLists.txt` 里放进 `if(OI_WITH_ARAVIS AND OI_WITH_OPENCV)`；
  `oi_add_plugin(acquire_aravis SOURCES ... LIBS oi::aravis oi::cv_bridge opencv_imgproc)`。OpenCV 只用来做 Bayer 去马赛克。
- `oi_register_plugin` 里只调用 `r->addCameraDriver(&createDriver)`。
- `CameraDriverInfo`：`name` 为 `acquire.aravis`，`version` 为 `0.1.0`，`license` 用 #55 在 AGENTS.md 第 8 节给的表达式
  `Apache-2.0 AND LGPL-2.0-or-later AND LGPL-2.1-or-later AND LGPL-2.1-only AND MIT AND BSD-3-Clause AND Zlib`（OpenCV 是 Apache-2.0，已经包含在内），
  `summary` 写明这一版只支持 GigE Vision、`device_timestamp` 是纳秒。
- 工厂只构造对象。`available()` 返回 true（插件能加载，说明 Aravis 的动态库找到了）。
- 像素格式转换写成不依赖 Aravis 的纯函数，放在单独的文件里，方便测试。

### 2. 驱动：`enumerate()`、`open()`

- Aravis 的设备列表和接口开关（`arv_update_device_list`、`arv_get_n_devices`、`arv_get_device_*`、`arv_enable_interface`）
  是进程内的全局状态。插件里用一个全局互斥锁保护所有这类调用，这样多个驱动实例、多个线程同时用也安全。
- `enumerate()`：先 `arv_update_device_list()`，再逐个取 `id`（`arv_get_device_id`）、`vendor`、`model`、`serial`
  （`arv_get_device_serial_nbr`）、`address`。`transport` 由 `arv_get_device_protocol` 换算：`GigEVision` 为 `gige`；
  不列出 Aravis 的模拟相机（协议为 `Fake`）。
- `open(spec)`：
  - `buffer_count` 小于 0 返回 `kInvalidArgument`，0 表示默认 8 个。这一版没有专用选项，任何 `aravis.` 开头的键都返回
    `kInvalidArgument`，别的前缀忽略。
  - `arv_camera_new(spec.id, &error)`，`id` 可以是设备 ID 或 IP 地址。找不到返回 `kNotFound`；其余失败（例如控制权被
    别的程序占着）返回 `kUnavailable`，消息里带 Aravis 的错误文字。
  - GigE 相机打开后调用 `arv_camera_gv_auto_packet_size` 协商包大小（网卡开了巨型帧就能用大包），失败不算错误。
  - 监听设备的 `control-lost` 信号，收到后用一个原子变量记下，之后 `grab()` 返回 `kUnavailable`。
  - 模拟相机：`id` 以 `Fake_` 开头时（Aravis 0.8 的模拟相机一般是 `Fake_1`，以实际为准），先在锁里
    `arv_enable_interface("Fake")` 再打开。只用于测试和演示，`enumerate()` 不列出它。

### 3. 相机：`ICamera`

- `setFeature`、`getFeature`、`executeCommand`：
  - 用 `arv_device_get_feature` 找节点，找不到返回 `kNotFound`；
  - 按节点类型处理：整数、浮点数按十进制解析（不受系统区域设置影响），枚举按枚举项的名字，布尔用 `true`、`false`，
    字符串原样；命令节点只能用 `executeCommand`，用 `setFeature` 返回 `kInvalidArgument`；
  - 当前不可写（例如采集中改 `Width`）返回 `kFailedPrecondition`；值的格式不对、超出范围，或 Aravis 设置失败，返回
    `kInvalidArgument`，消息里带 Aravis 的错误文字；
  - `getFeature` 的浮点数要能原样读回（可以先用 `%.15g`，读回不相等再用 `%.17g`）。
- `start()`：
  - 已经开始返回 `kFailedPrecondition`；
  - 读 `PixelFormat`，不在下面的支持列表里返回 `kInvalidArgument`，消息写明格式名；
  - 按 `arv_camera_get_payload` 的大小建 `buffer_count` 个缓冲区，`arv_camera_create_stream` 之后全部 push，
    再 `arv_camera_start_acquisition`；记下开始时的宽、高、像素格式。
- `stop()`：`arv_camera_stop_acquisition`，释放 stream 和缓冲区；没有开始时直接返回 Ok。析构时自动 `stop()`。
- `grab(timeout_ms, out)`：
  - 没有开始返回 `kFailedPrecondition`；收到过 `control-lost` 返回 `kUnavailable`；
  - 在剩余时间内反复 `arv_stream_timeout_pop_buffer`：取不到返回 `kDeadlineExceeded`；状态不是
    `ARV_BUFFER_STATUS_SUCCESS`、或者数据比应有的短，就 push 回去接着等（这一帧算丢掉）；
  - 取到后转换到 `out->image`，**立刻把缓冲区 push 回 stream**。这样调用方拿着多少帧都不会让驱动缺缓冲区；
  - `frame_id` 用 `arv_buffer_get_frame_id`，`device_timestamp` 用 `arv_buffer_get_timestamp`（纳秒），
    `image.camera_id` 是设备 ID，`image.timestamp_ns` 是收到时的 `steady_clock`。
- 每台相机留几张 `oi::Image` 循环用：找一张 `data.use_count() == 1` 且尺寸、格式相同的就直接覆盖，没有才新分配。
  这样稳定运行时 `grab()` 不分配内存。

支持的像素格式（输出见 ARCHITECTURE“相机”一节的表）：

| 相机的格式 | 转换 |
|---|---|
| `Mono8` | 复制 |
| `Mono10`、`Mono12`、`Mono14`、`Mono16`（每像素 2 字节，小端） | 左移 6、4、2、0 位 |
| `Mono10p`、`Mono12p`（GenICam 的打包格式，低位在前） | 解包后左移。例：`Mono12p` 的字节 `AB CD EF` 是像素 `0xDAB`、`0xEFC` |
| `Mono10Packed`、`Mono12Packed`（GigE Vision 老格式，3 字节 2 个像素） | 解包后左移。例：`Mono12Packed` 的 `AB CD EF` 是 `0xABD`、`0xEFC` |
| `BayerRG8`、`BayerGR8`、`BayerGB8`、`BayerBG8` | `cv::cvtColor` 成 B、G、R |
| `RGB8`（以及老名字 `RGB8Packed`）、`BGR8`（`BGR8Packed`） | 换成 B、G、R |

- 打包格式在“宽 × 位数”不是 8 的倍数时，`start()` 返回 `kInvalidArgument`。
- Bayer 要用 OpenCV 按左上角 2×2 命名的别名：`BayerRG8` 用 `cv::COLOR_BayerRGGB2BGR`，`BayerGR8` 用
  `COLOR_BayerGRBG2BGR`，`BayerGB8` 用 `COLOR_BayerGBRG2BGR`，`BayerBG8` 用 `COLOR_BayerBGGR2BGR`。
  不要用 `COLOR_BayerRG2BGR` 这类老名字，它们按第二行命名，和 GenICam 的名字对不上，红蓝会弄反。

### 4. 测试 `tests/plugins/test_acquire_aravis.cpp`

加在 `tests/CMakeLists.txt` 的 `if(TARGET oi_plugin_acquire_aravis)` 里，像别的插件测试一样用 `PluginLoader` 按路径加载插件。

- 像素格式的纯函数：上表每种格式都用手写的字节核对，包括表里的两个例子和 `Mono10p` 的 5 字节 4 像素；Bayer 用
  一张 R、G、B 位置分别填 200、100、50 的小图，4 种排列都核对内部像素是 B=50、G=100、R=200（红蓝没有对调）。
- 用模拟相机 `Fake_1`：
  - `listCameraDrivers()` 里有 `acquire.aravis`，版本和许可证正确；`enumerate()` 成功且不含模拟相机；
  - `open` 的错误：不存在的 ID 返回 `kNotFound`；`buffer_count` 为 -1、选项 `aravis.nope` 返回 `kInvalidArgument`；
  - 参数：读写 `Width`、`Height`、`PixelFormat`；不存在的特性返回 `kNotFound`；值不对返回 `kInvalidArgument`；
    采集中改 `Width` 返回 `kFailedPrecondition`；对命令节点用 `setFeature` 返回 `kInvalidArgument`；
  - 自由运行：取 10 帧，`frame_id` 递增，图像尺寸等于 `Width × Height`，`camera_id` 是设备 ID，`timestamp_ns` 递增；
  - 软件触发：`TriggerMode` 为 `On`、`TriggerSource` 为 `Software`，`grab(100)` 返回 `kDeadlineExceeded`；
    `executeCommand("TriggerSoftware")` 之后能取到一帧；
  - `start()` 之前 `grab()` 返回 `kFailedPrecondition`，`start()` 两次返回 `kFailedPrecondition`，`stop()` 两次都是 Ok；
  - 相机析构以后，之前交出的图仍然有效；
  - 多台相机：两个线程各开一个模拟相机，同时各取 50 帧，都成功、帧号各自递增。Aravis 不允许同一个模拟相机打开两次时，
    在 PR 里写明，改成一个线程取图、另一个线程枚举。在 Mac 上用 ASan 和 TSan 各跑一遍。

### 5. `oi_cli` 的 `cameras` 和 `grab`（第二个 PR）

- `oi_cli cameras [--plugins <目录>]`：列出相机驱动，以及每个驱动找到的相机（ID、厂商、型号、序列号、接口、IP）。
- `oi_cli grab --driver <驱动> --camera <ID 或 IP> [--feature <名>=<值>]... [--count <N>] [--trigger software]
  [--timeout <毫秒>] --out <目录> [--plugins <目录>]`：
  - 按给出的顺序设置参数，`start()` 后取 N 帧（默认 1）；`--trigger software` 时每帧之前先软件触发一次；
  - 每帧存成 `<目录>/frame_<帧号>.png`（U16 存 16 位 PNG），打印帧号、尺寸、和上一帧的间隔；
  - 最后打印丢帧数（帧号不连续的个数）；有错误时退出码为 1。
- CTest 用模拟相机取 3 帧，检查退出码、输出和文件个数（照 `tests/cli/check_cli.cmake` 的写法）。
- `docs/ARCHITECTURE.md` 的“命令行工具 oi_cli”一节加上这两个命令。

### 6. 文档（第一个 PR）

`docs/ARCHITECTURE.md` 的“相机”一节末尾加一段 `acquire.aravis`：

- 这一版只支持 GigE Vision；支持的像素格式；默认 8 个缓冲区；自动协商包大小；模拟相机 `Fake_1`。
- 现场注意：
  - 一台相机接一个网口，开巨型帧；
  - Windows 防火墙可能挡住相机发来的 UDP 图像包，要给程序放行；
  - 相机和网卡的 IP 要在同一网段。

## 不做

- USB3 Vision（要 libusb，以后另开）、厂商的 GenTL 和 GenICam 官方运行库。
- 连续运行（取图后跑流程、输出），以后另开任务单。
- 多相机的同步触发和配对、事件（Event）、Chunk 数据、动作命令（Action Command）、PTP 时钟同步。
- 契约文件（AGENTS.md 第 3 节）一律不改。发现契约不够用，在 PR 里写出来。

## 验收

- [ ] Mac 上 `cmake --preset dev-camera`、`cmake --build --preset dev-camera`、`ctest --preset dev-camera` 通过，包括模拟相机的测试
- [ ] CI 全绿，三个平台的相机作业都跑了模拟相机的测试
- [ ] `python3 tools/check_licenses.py` 通过
- [ ] PR 描述写明在哪个平台验证过；手边有 GigE 相机的话，写明型号、分辨率、像素格式和实测帧率

## 待确认

- Max 手边有没有 GigE 相机可以联调。没有也不影响这个任务，模拟相机能覆盖全部测试。
