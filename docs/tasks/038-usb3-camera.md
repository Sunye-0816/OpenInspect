# 038 支持 USB3 相机，在界面里选相机

- 负责人：claude（路线图第 7 项“较小的扩展”，项目协调按前几项的分工安排；Max 可以改）
- 分支：按顺序三个 PR，后一个等前一个合并
  1. `claude/project-thread-vwmd10`：本任务单和 [契约]
  2. `claude/038-usb3`：相机插件、服务接口、安装包和说明书
  3. `claude/038-ui`：界面
- 依赖：任务 017（`acquire.aravis`）、022（`oi_station`）、025（Windows 安装包）

## 目标

现在只能接网口（GigE Vision）相机，而且用哪台相机要手写工位文件。做完以后：

- USB3 Vision 相机（海康、大恒、大华、巴斯勒、FLIR 等的 USB3 工业相机）和网口相机一样用：连续出图、接线触发、等信号拍照、
  调参数、拔掉再插上自动接着用。
- 在流程页给工位选相机：网口和 USB3 的一起列出来，点一下就换，不用改文件。
- 相机插上了但是用不了时，界面上写明为什么、怎么办，不是一张空的列表。

## 选型

Aravis 本来就支持 USB3 Vision，打开它的 `usb` 特性就行，多一个依赖 libusb 1.0.30（LGPL-2.1-or-later，和 Aravis 一样动态链接，
可以闭源商用）。相机插件、像素格式、触发都是同一套，不另写驱动。

**Windows 上的驱动**：USB3 相机要用微软自带的 WinUSB 驱动，libusb 靠它读写相机。厂商软件（海康 MVS、巴斯勒 pylon 等）装的是
厂商自己的驱动，用那个驱动时别的软件打不开相机，这是 USB3 相机普遍的限制，[HALCON 直连 USB3 相机](https://docs.mvtec.com/interfaces/mvtec_usb3vision/1.1.0/mvtec_usb3vision.html)
也要换成 WinUSB 这类通用驱动。所以：

- 每台相机第一次用时要在设备管理器里换一次驱动，不用另外下载。步骤写进安装指南。换了以后厂商软件看不到这台相机，要用再换回来。
- 换驱动要点 Windows 的管理员确认，安装程序和界面都不替人换。

**macOS 不带 USB3**：vcpkg 编 libusb 要 autoconf 等工具，没有 Homebrew 的 Mac 上没有；产品跑在 Windows 上，不值得为它加步骤。

## 做法

### 找相机

- USB 相机的 ID 用“厂商-型号-序列号”，和网口相机一样。Aravis 0.8 自己用的是“厂商-GUID-序列号”，0.9 起也改成了带型号的，所以插件
  自己拼，以后升级 Aravis 不用改工位文件。
- 插件用 libusb 再查一遍 USB 设备，把找到了但打不开的也列出来，写明原因：没有 WinUSB 驱动（Linux 上是没有权限），或者被别的程序占着。
- WinUSB 同时只让一个程序打开。本服务正开着的相机照样列出来，不能因为自己在用就看不见。

### Aravis 0.8.36 要修的地方

用 vcpkg 的 overlay port 打两个补丁（`cmake/vcpkg-ports/aravis`）。

会崩溃的，上游在 0.9.3 修了，0.8 没有，补丁和上游的修法一样：

- 不检查“读配置描述符”成功没有。Windows 上休眠的摄像头之类的设备读不到描述符，查找相机时整个程序会崩溃，和插没插相机没有关系。
- 相机报的图像大小是 0，或者正好这时拔掉，会除以 0。

线程之间的竞争，上游到 2026-12 还没修：

- 电脑很忙时，刚交出来又马上还回去的缓冲区偶尔会丢掉，丢光以后再也没有图，相机却还连着，程序看不出来。模拟相机测出来的：处理器占满时
  6 台相机 5 秒内全部停下，改了以后不再出现。
- 停止采集时，回调可能用到已经释放的内存。读源码发现的，没有重现过。

### 拔掉和插上

- 拔掉时 `grab()` 返回 `kUnavailable`，运行引擎照旧隔一会儿重新打开，插回来就接着用。
- 等触发的时候没有图是正常的，光看超时分不出相机还在不在，所以等不到图时每秒读一次相机的寄存器。

## 要做

### 1. [契约]（`claude/project-thread-vwmd10`）

- `vcpkg.json`、`cmake/vcpkg-ports/aravis`、`cmake/vcpkg-triplets`、`cmake/OiAravis.cmake`、CI 的缓存键：Aravis 带 USB3，libusb 编成动态库。
- `third_party/dependencies.json`：登记 libusb。
- `core/include/oi/camera.h`：`CameraDeviceInfo` 加 `problem`（为什么打不开）；`OI_PLUGIN_ABI_VERSION` 8 → 9。
- `docs/api/service-api.md` 3.3：相机加 `problem`。只加字段，接口版本不变。

### 2. 相机插件和服务（`claude/038-usb3`）

- `acquire.aravis`：上面的“找相机”和“拔掉和插上”；接口 3.3 输出 `problem`；`oi_cli cameras` 也写出来。
- 测试：写一个假的 libusb，里面是一台模拟的 USB3 Vision 相机（控制、取图都按协议来），不用真相机就能测找、打开、取图、触发、
  丢帧、拔掉再插、被占用、没驱动、读不到描述符的设备。Windows 和 Linux 上都跑。
- 安装包的相机组件带上 `libusb-1.0.dll`，名字从“GigE 相机”改成“工业相机”；`docs/install-windows.md` 写怎么换驱动、怎么换回来。

### 3. 界面（`claude/038-ui`）

- 流程页加“相机”按钮：列出找到的相机，写明接口、IP、序列号、哪个工位在用；选一台，存进工位文件，曝光、触发这些设置不动。
  找不到的相机可以手写 IP 或编号。
- 用不了的相机选不了，写明原因和怎么办。

## 不做

- 厂商私有协议的 USB 相机（买的时候要认准 USB3 Vision）和普通的 USB 摄像头。
- 在界面里换 Windows 驱动、改相机 IP、调曝光、加工位。
- 厂商的 GenTL；几台相机同时拍同一个工件。

## 验收

- [ ] CI 的 Windows 和 Linux 编译、测试通过，合并后 macOS 通过
- [ ] `python3 tools/check_licenses.py` 通过；Linux 上 ASan、TSan 通过
- [ ] 模拟的 USB3 相机：每张图的内容、帧号都对，拔掉再插能接着出图
- [ ] 界面在 1366×768 和 1920×1080 上放得下
- [ ] （不挡合并）Max 在现场用真的 USB3 相机按安装指南换驱动、选相机、连续跑
