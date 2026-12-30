# 018 连续运行 oi_cli live

- 负责人：antigravity（Max 2026-12-10 在卡片上选“批准，交给 Antigravity”），Claude 审查
- 分支：先 `agy/018-live-runner`（第 1~3、6 部分：运行逻辑和单元测试），合并后再从最新的 `main` 拉
  `agy/018-oi-cli-live`（第 4、5、7 部分：命令、存图、CTest 和文档）。同一时间只开一个 PR。
- 依赖：契约 PR #61（工位文件 `oi/station.h`，格式和运行时约定见 `docs/ARCHITECTURE.md`“工位文件”一节）合并之后再开始。

## 目标

让检测机能连续工作：`oi_cli live <工位文件>` 按工位文件打开相机、加载流程，每个工位一个线程，相机每出一帧就跑一次流程，
结果由流程里的输出节点（例如 `io.modbus_tcp`）写给 PLC。相机断了自动重连，按需存 NG 图，定时打印节拍和 OK/NG 统计，
Ctrl+C 停止。做完以后，阶段一的“采集 → 检测 → 输出 PLC”能在现场连起来跑，配合外部计时核对含采图和传图的实际节拍。

## 要做

### 1. 启动（主线程）

照 `docs/ARCHITECTURE.md`“工位文件”一节的“运行时的约定”：

1. 加载插件，用 `oi::loadStationFile()` 读工位文件。
2. 每个工位用 `Flow::fromFile()` 加载一份流程。检查流程的每个输入都正好接了一台相机（相机的 `input` 对得上），类型是 `Image`。
3. 每个工位各自用 `createCameraDriver()` 建一个驱动实例。这样重连时，不同线程不会同时调用同一个驱动实例的 `open()`
   （`docs/ARCHITECTURE.md`“相机”一节的要求）。
4. 打开相机并按顺序设置参数：`open()` 失败不退出，打印一行“等待相机”，交给工位线程重试；`setFeature()` 失败报错退出，
   错误信息带工位 ID、参数名和值。
5. 前面任何一步失败（读工位文件、加载流程、建驱动、设置参数）都报错退出，已经打开的相机要关掉。

### 2. 工位线程

每个工位一个线程，循环到停止为止：

- **相机没打开时**：每隔 `reconnect_interval_ms` 试一次 `open()` → 按顺序 `setFeature()` → `start()`。成功时打印“相机已连接”，
  重连次数加一（启动时第一次连上不算）。重连时 `setFeature()` 失败记一次错误，关掉相机等下一次。等待时分段睡
  （每段不超过 100 ms），收到停止请求马上退出。
- **软件触发**：`software_trigger_interval_ms > 0` 时，到点就 `executeCommand("TriggerSoftware")`；落后了不补发，
  下一次定在“现在 + 间隔”。这时 `grab()` 的等待时间取 `grab_timeout_ms` 和离下一次触发的时间中较小的那个。
- **`grab()` 的结果**：
  - `kDeadlineExceeded`：接着等，不算错；
  - 其它错误：打印原因，关掉相机（析构），回到“相机没打开时”；
  - 成功：用帧号算丢帧（复用 `oi_cli_camera_utils` 的 `countDroppedFrames`）；`ctx.clear()`，
    `ctx.set("input.<input>", frame.image)`，`flow.run(ctx, &report)`。
- **总判定**：和 `oi_cli run` 同一个规则。把 `main.cpp` 里的判定逻辑抽成共用函数，`run` 和 `live` 都用它。
- **耗时**：`flow_ms` 是 `report.total_ms`；`latency_ms` 是流程跑完时的 `steady_clock` 减 `frame.image.timestamp_ns`。
  多相机用本件最早的图像时间戳。直连通常从图像头包起算，厂商 GenTL 驱动从整帧通知起算。
  完整节拍另测，见[图像延迟从哪里开始算](../ARCHITECTURE.md#图像延迟从哪里开始算)。
- 停止请求（Ctrl+C、`--cycles`、`--duration`）在 `grab_timeout_ms` 加一点余量内生效；退出前 `stop()` 相机。

### 3. 统计

每个工位统计：检测次数，PASS、FAIL、无判定、出错各多少次，丢帧数，重连次数，存图张数和来不及存、丢掉的张数，
`flow_ms` 和 `latency_ms` 的 p50、p95、最大值（复用 `oi_cli_bench_stats` 的 `summarizeTimings`），以及检测速率（件/秒）。
定时打印这一段时间的统计，结束时打印全程的统计。统计数据由工位线程写、主线程读，要加锁或者用原子量。

### 4. 命令

```
oi_cli live <工位文件> [--plugins <目录>] [--cycles <N>] [--duration <秒>] [--stats-interval <秒>] [--quiet]
```

- `--cycles N`：每个工位检测满 N 次就停（测试用）；`--duration S`：运行 S 秒后停；都不写时一直运行到 Ctrl+C。
- `--stats-interval S`：每隔 S 秒打印一次统计，默认 10，0 表示只在结束时打印。
- 不加 `--quiet` 时逐件打印一行，例如 `[top] #12 frame 345 PASS flow 12.3 ms latency 15.6 ms`；流程出错时
  `[top] #13 frame 346 ERROR <消息>`。加了 `--quiet` 只打印统计、出错和相机连接变化。多个线程打印时用一把锁，一行一次写完。
- Ctrl+C：用 `std::signal(SIGINT, ...)`，处理函数里只写一个 lock-free 的 `std::atomic<bool>`（Windows 的 CRT 也支持 SIGINT）。
- 退出码：正常停止（Ctrl+C、`--cycles`、`--duration`）为 0；启动失败为 1。运行中流程出错、相机断开只计数，不影响退出码。

### 5. 存图

- `save_when` 为 `ng`（FAIL 或流程出错）或 `all` 时，工位线程把（工位、序号、判定、图）放进存图队列，所有工位共用
  一个写盘线程。队列有上限（例如 64 张），满了就丢掉这一张并计数，不能让检测等存盘。
- 存成 PNG（U16 存 16 位），用 `oi::writeImageFile`（`oi/cv_imgio.h`，支持中文路径）。不带 OpenCV 编译时，
  有工位要存图就在启动时报错退出。启动时创建存图目录。
- 文件名：`<年月日>_<时分秒>_<毫秒>_<工位ID>_<序号>_<PASS|FAIL|NONE|ERROR>.png`，用本地时间，按名字排序就是时间顺序。
- `save_max_files > 0` 时，启动时扫一次目录里符合上面命名的 `.png`（按名字排序），之后每存一张就删掉超出的最旧的文件。
  不碰目录里别的文件。
- 停止时把队列里的图写完再退出。

### 6. 代码组织和单元测试（第一个 PR）

- 工位线程、重连、软件触发、总判定和统计放进静态库 `oi_cli_live`（照 `oi_cli_bench_stats`、`oi_cli_camera_utils` 的做法），
  不依赖 OpenCV；第二个 PR 的 `live` 命令只做参数解析、打印和存图。
- 单元测试 `tests/cli/test_live_runner.cpp`：在测试里用 `Registry::addCameraDriver()` 注册一个假的相机驱动（不需要 Aravis），
  流程用 `example.threshold_count`，覆盖：
  - 正常出图 N 次，次数、总判定、统计正确；
  - `grab()` 超时不算错；帧号跳号算丢帧；
  - `grab()` 返回 `kUnavailable` 后按间隔重连并重新设置参数，重连次数正确；
  - 启动时 `open()` 失败不退出，相机之后能打开就开始检测；
  - 软件触发按间隔发、落后不补发；
  - 停止请求在 `grab_timeout_ms` 加余量内生效；
  - 流程出错计数，工位继续运行。

### 7. CTest 和文档（第二个 PR）

- 带相机编译时：`tests/data/cli/` 加一个工位文件，用模拟相机 `Fake_1` 和 `example.threshold_count` 流程，
  `oi_cli live <文件> --cycles 3`，检查退出码 0、3 件的输出和结束统计；再加一个流程文件不存在的工位文件，检查退出码 1。
  存图的检查（`ng`、`all`、`max_files`）用 `--cycles` 跑几件后数目录里的文件。
- `docs/ARCHITECTURE.md` 的“命令行工具 oi_cli”一节加上 `oi_cli live`。

## 不做

- 几台相机拍同一个工件、配对后一起检测（工位文件版本 1 不支持）。
- 流程出错时给 PLC 写一个 NG（现在靠 PLC 的看门狗，见 `docs/io-modbus-tcp.md`），以后要做的话另开任务单。
- 图形界面、远程控制、日志文件、Windows 服务和开机自启。
- 契约文件一律不改。工位文件格式不够用时在 PR 里写出来。

## 验收

- [ ] Mac 上 `dev`、`dev-opencv`、`dev-camera` 预设编译、`ctest` 通过
- [ ] CI 全绿，三个平台的相机作业都跑了 `oi_cli live` 的 CTest
- [ ] `python3 tools/check_licenses.py` 通过
- [ ] PR 描述写明在哪个平台验证过；手边有 GigE 相机时，硬件触发或软件触发连续跑 10 分钟以上，写明相机型号、帧率、
      `latency_ms` 的 p95 和丢帧数

## 待确认

- 无
