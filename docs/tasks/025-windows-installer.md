# 025 Windows 安装包

- 负责人：antigravity 写服务模式和安装程序；claude 写契约部分（第三方登记、安装规则、CI）。Max 2026-12-17 在本任务单
  PR 的卡片上批准，待确认的两项按建议定
- 分支：按顺序四个 PR：`claude/025-contract`（[契约]）、`agy/025-service`、`agy/025-installer`、`claude/025-ci`（[契约]）。
  哪个超过约 600 行就再拆，在 PR 里写明
- 依赖：任务 022（`oi_station`）、023（界面）。和任务 026（运行记录与回放）互不依赖

## 目标

Windows 10/11（64 位）工控机上不用装编译环境，双击一个安装程序就能装好这些东西：检测服务、界面、插件、推理后端、
相机驱动和许可证文本。装完以后开机自动启动检测服务，在开始菜单点“OpenInspect”就用 Edge 打开界面。安装包能升级、
能卸载，升级和卸载都不动工位文件、流程、模型和记录。022~024 留下的工控机验收，以后去现场装机，都用这个安装包。

## 选型

- 打包工具用 NSIS 3（zlib/libpng 许可，见 NSIS 源码的 COPYING，能闭源商用），只用 zlib 压缩。NSIS 的 LZMA 压缩模块
  是 CPL-1.0，bzip2 模块是 bzip2 许可，都不在白名单里。选了哪种压缩，打出来的安装程序就会带上哪个模块。
- 不用 WiX：从 v6 起，有收入的使用者要交“开源维护费”（FireGiant 的 Open Source Maintenance Fee 说明页）。
- 不用 Inno Setup：作者要求商用用户购买授权（jrsoftware.org 的购买页）。
- 不做原生外壳窗口：WebView2 SDK 的许可不在白名单（任务 023）。照旧用 Edge 的应用模式（`--app`），工控机都有 Edge。
- 检测服务做成 Windows 服务：开机不用登录 Windows 就开始检测，程序崩溃了由系统自动重启。

## 装好以后的样子

- 程序目录 `C:\Program Files\OpenInspect\`，安装时可以改：
  - `bin\`：`oi_station`、`oi_cli`、`oi_core`，以及它们要用的 DLL（OpenCV、Aravis、GLib 等）。LGPL 的库照旧是单独的
    DLL，用户可以换掉。
  - `bin\plugins\`：插件，以及插件旁边的 `onnxruntime\`、`openvino\`。
  - `ui\`：界面文件。
  - `licenses\`：OpenInspect 的 LICENSE、带进去的每个第三方组件的许可证全文，以及汇总的 `THIRD-PARTY-NOTICES.txt`。
  - `examples\`：示例工位文件和流程。
- 数据目录 `C:\ProgramData\OpenInspect\`：
  - `station.json`：第一次安装时放一个示例，用 Aravis 的模拟相机 `Fake_1` 加一个简单流程，不接相机也能看到运行画面。
  - `flows\`、`models\`。
  - `users.json`：账号文件。
  - `data\`：审计日志、备份、存图，以后还有运行记录（任务 026）。
  - `logs\`：服务的日志。

  升级不覆盖这里的任何文件。这个目录只有管理员和 SYSTEM 能写，普通用户只读，因为账号文件里有密码哈希。
- 服务：名字 `OpenInspect`，显示名“OpenInspect 检测服务”，用 LocalSystem 账号运行（见“已定”），自动启动，失败后
  过几秒自动重启。命令行带上面的工位文件、插件目录、界面目录、账号文件、数据目录、日志文件和 `--auto-start`
  （服务一起来就开始检测）。
- 开始菜单：
  - “OpenInspect”：运行 `msedge --app=http://127.0.0.1:8640/`。
  - “添加账号”：以管理员身份运行，在命令行窗口里输入名字、角色和密码。
  - “打开数据目录”。
  - “卸载”。
- 防火墙：给 `oi_station.exe` 加一条入站规则，只开专用网络和域网络，不开公用网络。GigE 相机的图像流是 UDP，没有
  这条规则会被防火墙挡掉；选了“允许别的电脑访问界面”时也靠它。

## 要做

### 1. `claude/025-contract`（[契约]）

- `third_party/dependencies.json` 登记 NSIS（`Zlib`）：它是打包工具，安装程序里还会带上 NSIS 的外壳和插件。
- 登记 VC++ 运行库（`LicenseRef-Microsoft-VC-Redist`，见“已定”），并把它加进许可证白名单
  （`third_party/license_policy.json` 和 `core/src/license_policy.cpp` 两处一起改）。
- 根 `CMakeLists.txt`、`cmake/OiOnnxRuntime.cmake`、`cmake/OiOpenVINO.cmake`、`cmake/OiAravis.cmake` 加 `install()` 规则，
  `cmake/OiPlugin.cmake` 跟着改：
  - `cmake --install <编译目录> --prefix <目录>` 得到上面“程序目录”的整套文件。Windows 上带 vcpkg 的 DLL。macOS、Linux
    上也能装，以后出发行版用。
  - 各库的许可证文本也装进 `licenses\`。
- 安装程序的版本就是根 `CMakeLists.txt` 里 `project()` 的版本号，现在是 0.1.0。

### 2. `agy/025-service`：`oi_station` 作为 Windows 服务

- `oi_station ... --service`：给服务管理器启动时用（`StartServiceCtrlDispatcherW`）。收到停止、关机时和按 Ctrl+C 一样
  处理：停止运行，写完队列里的存图，然后退出。
  - 平台相关的代码放在单独的文件里，用 `#if defined(_WIN32)` 隔开。
  - 其它平台上带 `--service` 就报错退出。
- `--log-file <路径>`：日志写文件，因为服务没有控制台。超过 10 MiB 改名另起一个，最多留 10 个。没有这个参数时照旧
  写标准错误。
- 注册、删除服务的方式由实现者定，写进文档：可以由安装程序用 `sc.exe create`、`sc.exe failure` 做，也可以给
  `oi_station` 加 `--install-service`、`--uninstall-service`。
- 测试：
  - 服务模式的启动和停止在 CI 的 Windows 机器上测（GitHub 的 Windows 机器有管理员权限）：注册一个临时服务 → 启动 →
    请求服务信息 → 停止 → 删除。
  - 日志轮转在三个平台上都测。

### 3. `agy/025-installer`：安装程序

- 脚本和要用的文件放在 `packaging/windows/`，打出来的安装程序叫 `OpenInspect-<版本>-win64-setup.exe`。
- 页面依次是：
  1. 许可证（Apache-2.0）。
  2. 组件：核心和界面必装；GigE 相机、ONNX Runtime、OpenVINO 默认都装。
  3. 安装目录。
  4. “允许别的电脑访问界面”：默认不勾。勾了就监听 0.0.0.0，这时要先有账号。
  5. 安装。
  6. 完成。
- 带上微软的 `vc_redist.x64.exe`：工控机上没装 VC++ 运行库或者版本旧时，安装过程中静默装上。
- 完成时弹出命令行窗口建第一个管理员账号（`oi_station --add-user`，密码在窗口里输入），可以跳过。
- 装在已有版本上就是升级：先停服务，换掉程序文件，数据目录不动，再启动服务。再运行一次安装程序也可以改上面的选项。
- 静默安装 `/S` 给批量装机和 CI 用，可以用 `/D=` 改目录。
- 卸载：
  - 停止并删除服务，删除防火墙规则，删除程序目录。
  - 问一句“也删除数据目录？”，默认不删。静默卸载不删。
- 在“程序和功能”里写上名字、版本、发布者和大小。
- 汇总 `THIRD-PARTY-NOTICES.txt`：写一个工具 `tools/collect_licenses.py`（也可以在 CMake 里做），按
  `third_party/dependencies.json` 汇总，只收会装进去的组件，只用于训练、测试的不收。
- 文档 `docs/install-windows.md`，写清楚：
  - 怎么装、装到哪。
  - 怎么加账号，怎么改端口、打开局域网访问。
  - 怎么升级、卸载。
  - SmartScreen 的提示：还没有代码签名，要点“更多信息 → 仍要运行”。
  - 出了问题看哪个日志。

  `docs/ARCHITECTURE.md` 加一小节指过去。

### 4. `claude/025-ci`（[契约]）

- 新的工作流 `.github/workflows/package.yml`。三种情况会跑：手动触发、打 `v*` 标签、PR 改了 `packaging/`。
- 在 windows-latest 上：
  1. 用 `windows-msvc-camera` 预设，打开 ONNX Runtime、OpenVINO，编 Release。
  2. `cmake --install`。
  3. 下载 NSIS 官方的 zip（校验 SHA256），打安装包。
  4. 冒烟测试：静默安装 → 服务在跑 → `GET /api/v1/info` 的版本对 → 运行画面有结果（示例工位的模拟相机）→
     静默卸载 → 服务和程序目录都没了，数据目录还在。
  5. 安装包上传为 artifact。打标签时附到 GitHub Release，Release 怎么发由 Max 定。

## 不做

- 代码签名：要买证书，以后由 Max 定。在这之前 SmartScreen 会提示“未知发布者”。
- 原生外壳窗口；macOS 和 Linux 的安装包。
- 在界面上改工位文件、管理账号（以后的任务）；在线更新。
- 打包模型权重：权重不进仓库，用户自己放进 `models\`。

## 验收

- [ ] CI 三个平台编译、测试通过；打包工作流在 windows-latest 上打出安装包，冒烟测试通过
- [ ] `python3 tools/check_licenses.py` 通过；装好以后，`licenses\` 里每个带进去的第三方组件都有许可证全文
- [ ] （不挡合并）Max 在 Windows 工控机上走一遍：
  - [ ] 安装，然后重启电脑。不登录 Windows，服务也在检测
  - [ ] 从开始菜单打开界面，看到示例工位的运行画面
  - [ ] 用建的账号登录，改流程并保存
  - [ ] 用同一版本覆盖安装，工位文件和流程都还在
  - [ ] 卸载
- [ ] 022、023、024 留下的工控机验收可以用这个安装包一起做

## 已定（Max 2026-12-17 在本任务单 PR 的卡片上选“都批准，待确认按建议”）

- VC++ 运行库：微软的 Visual C++ Redistributable 许可允许随应用分发。安装包带上微软的 `vc_redist.x64.exe`，工控机上
  没装或者版本旧时静默装上（微软推荐的做法）。为此在许可证白名单里加 `LicenseRef-Microsoft-VC-Redist`。
- 服务用 LocalSystem 账号运行：GigE 相机、写数据目录都不用另配权限。缺点是权限比较大，以后要改用权限小的虚拟账号
  再说。

## 待确认

- 无
