# 022 检测服务 oi_station

- 负责人：claude（待 Max 在本任务单 PR 上确认）
- 分支：分三个 PR，按顺序做：`claude/022-station-skeleton`、`claude/022-station-run`、`claude/022-station-edit`
- 依赖：任务 021（接口契约 `docs/api/service-api.md` 和第三方库登记合并以后再开工）

## 目标

新的常驻程序 `oi_station`：按工位文件连续检测（复用 `oi_cli live` 的 `LiveRunner`），同时按
`docs/api/service-api.md` 提供 HTTP 和 WebSocket 接口，给之后的界面用。`oi_cli live` 保留，行为不变。

## 要做

### 1. 第一个 PR：程序骨架、登录和只读接口

- 新目录 `apps/oi_station/`，可执行文件 `oi_station`：
  `oi_station <工位文件> --plugins <插件目录> [--listen <地址>] [--port <端口>] [--users <账号文件>] [--data-dir <目录>]`。
  `--listen` 默认 `127.0.0.1`；监听其它地址而没有账号文件时报错退出。
- 把 021 登记的 cpp-httplib、nlohmann/json 和密码哈希库按登记的版本放进 `third_party/<名称>/`，带原 LICENSE，
  做成只给 `apps/oi_station` 和它的测试用的 CMake 目标。
- 实现服务信息、注册表、相机列表、登录、令牌、角色检查、审计日志（写在 `--data-dir` 里）。
- 账号先用命令行管理：`oi_station --add-user <名字> --role <角色> --users <账号文件>`，密码从标准输入读。
- 测试：进程内起服务（端口 0，由系统分配），用 cpp-httplib 的客户端调接口。覆盖：没登录能读不能写、密码错、
  令牌过期、未知资源、错误格式和 HTTP 状态码、账号文件里没有明文密码。

### 2. 第二个 PR：运行、结果推送和预览图

- 开始、停止、状态接口。版本 1 每次开始都重新读工位文件、加载流程、打开相机。
- `CycleResult` 加上流程输出：按流程的 `outputs` 从 `Context` 里取值，大块数据共享不拷贝。`oi_cli live` 不受影响。
- `LiveRunner` 的回调运行在工位线程里，只把结果放进有上限的队列；转 JSON、缩图、发送都在别的线程。
  队列满了丢掉并计数，工位线程不等。
- WebSocket：订阅、结果消息、相机事件、运行状态变化、每秒统计、预览图。预览图由单独的线程按客户端要求的最大边长
  和帧率缩小；16 位图右移成 8 位。慢客户端先丢预览图并计数，不影响别的客户端。
- 每个工位保留最近几帧（数量可配置，默认 4），给“原图局部”接口用。
- 测试：照 `tests/cli/test_live_runner.cpp` 用 `Registry::addCameraDriver` 注册假相机。起服务、开始运行、
  收 WebSocket 消息、检查预览图的头和像素、停止。再测一个客户端一直不读消息时，别的客户端和工位照常。
  ASan 和 TSan 各跑一遍。

### 3. 第三个 PR：改工位文件和流程

- 读取和整体替换工位文件、每个工位的流程。先校验，通过后把旧文件备份到 `--data-dir` 再写入。只有工程师能改，
  每次都写审计日志。运行中替换返回 `kFailedPrecondition`。
- CTest：用测试插件启动 `oi_station`，请求服务信息后退出，同时检查退出码和输出（照 `tests/cli/check_cli.cmake`）。
- 文档：`docs/ARCHITECTURE.md` 加“检测服务 oi_station”一节，写启动参数、账号文件、审计日志和数据目录；
  AGENTS.md 第 4 节的 `apps/` 那一行加上 `oi_station`（这一处改动单独提契约 PR）。

## 不做

- 界面（任务 023 起）。
- TLS、运行中改参数立即生效、运行记录和回放、Windows 服务和开机自启、多台检测机集中管理。
- 多台相机配对检测同一工件（工位文件版本 1 每个工位一台相机）。

## 验收

- [ ] CI 三个平台编译、测试通过；Linux 上 ASan、TSan 通过
- [ ] `python3 tools/check_licenses.py` 通过
- [ ] 服务只监听本机时，别的电脑连不上；监听局域网时没有账号文件就拒绝启动
- [ ] （不挡合并）Max 在 Windows 工控机上用工位文件启动 `oi_station`，浏览器打开服务信息的地址能看到版本

## 待确认

- 负责人：待 Max 在本任务单 PR 上确认由 Claude 做（方案文档里定的分工是服务接口和检测服务由 Claude 做）。
