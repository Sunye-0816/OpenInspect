# 009 Modbus TCP 输出：把检测结果写进 PLC

- 负责人：claude（Max 2026-12-08 在“阶段一下一批任务谁来做？”的卡片上选“Modbus 归 Claude，找线随后”）
- 分支：`claude/009-net-contract`（契约），之后的实现按 PR 拆分支
- 依赖：无。不依赖 OpenCV，`dev` 预设就能编译和测试

## 目标

流程最后接一个 `io.modbus_tcp` 节点：每检测一张图，就把总判定、各项测量值和各项判定按固定的寄存器布局
写进 PLC 的保持寄存器，PLC 看到序号变了就去读结果。这是路线图阶段一的“Modbus TCP 输出”。

## 选型

- 视觉这边做 **Modbus TCP 客户端（主站）**，主动写 PLC 的保持寄存器。
  - 三菱 FX5U、汇川、台达等 PLC 大多自带 Modbus TCP 服务器，配置好就能用；西门子 S7-1200/1500 用 `MB_SERVER` 指令。
    PLC 一侧基本只要留出一块寄存器。
  - 反过来由 PLC 轮询视觉（视觉做服务器），以后需要再做。
- **协议自己实现**，不引入第三方库。
  - Modbus TCP 的帧很简单：7 字节的 MBAP 头加功能码和数据。这里只用 FC16（写多个寄存器）、FC06（写单个寄存器）
    和 FC03（读保持寄存器）。
  - 依据 Modbus 组织公开的 Modbus Application Protocol Specification V1.1b3 和
    Modbus Messaging on TCP/IP Implementation Guide V1.0b（<https://modbus.org/specs.php>）。
  - 现成的库：libmodbus 是 LGPL-2.1，只能动态链接；nanoMODBUS（MIT）不带网络代码，网络部分还是要自己写。
    协议部分自己写只有两三百行，还省掉第三方库的登记和打包。
- **网络代码放进核心**：Windows 的 Winsock 和 macOS、Linux 的 socket 不一样，按 AGENTS.md 第 8 节
  “平台相关代码集中在 `core/src/`”，新增 `core/include/oi/net.h`（契约）。核心仍不依赖第三方库。

## 要做

1. **契约（单独一个 `[契约]` PR，先给 Max 批准）**：`core/include/oi/net.h`，最小的阻塞式 TCP 封装。
   - `TcpConnection`：`connect(host, port, timeout_ms)`、`sendAll`、`receiveExact`（都带超时）、`close`、`isOpen`。
     连接时打开 `TCP_NODELAY`，小包不攒着发。
   - `TcpListener`：在指定地址和端口上监听（端口填 0 时由系统分配），`accept` 带超时。
     测试里的模拟 PLC 用它，以后做服务器模式也用它。
   - 失败一律返回 `oi::Status`，不抛异常。连不上、超时、对方断开都用 `kUnavailable`，消息里写清楚原因。
   - 只新增类，不改已有类型，不用改 `OI_PLUGIN_ABI_VERSION`。
2. **核心实现**：`core/src/net.cpp`。
   - 平台差异用 `#if defined(_WIN32)` 隔开；Windows 链接 `ws2_32`，`WSAStartup` 只做一次。
   - macOS、Linux 上往已断开的连接写数据不能触发 SIGPIPE 把进程杀掉。
   - 测试 `oi_net_tests` 走 127.0.0.1：收发、超时、对方关闭、连接被拒。
3. **插件 `io.modbus_tcp`**（`plugins/io_modbus_tcp/`，许可证 Apache-2.0）：
   - 输入 `measurements`（`std::vector<Measurement>`）；输出 `sequence`（`std::int64_t`，本次写入的序号）。
   - 参数：

     | 参数 | 默认值 | 说明 |
     |---|---|---|
     | `host` | 必填 | PLC 的 IP 地址或主机名 |
     | `port` | 502 | |
     | `unit_id` | 1 | 单元标识。大部分 PLC 不检查，经过网关时才有用 |
     | `start_address` | 0 | 寄存器区的起始地址，按协议从 0 开始数：PLC 手册里的 40001 对应 0 |
     | `max_count` | 16 | 测量值的槽位数，决定寄存器区的大小，地址不随测量项多少变化 |
     | `value_type` | `float32` | `float32`，或者乘以 `scale` 后取整的 `int32` |
     | `scale` | 1000 | 只用于 `int32` |
     | `word_order` | `ABCD` | 32 位数的两个寄存器谁在前。`ABCD` 高字在前，是 Modbus 的惯例；`CDAB` 低字在前，三菱、汇川、CODESYS 系常用 |
     | `timeout_ms` | 1000 | 连接和每次应答的超时 |

   - `init()` 只检查参数，不连 PLC，这样 PLC 没开时流程也能加载。
   - `run()`：没连上就先连；连上后先用 FC03 读回当前序号，从下一个开始写，免得程序重启后序号和上次相同、PLC 漏看一次。
     出错就断开并返回 `kUnavailable`，下一次 `run()` 重连。连接是上一次 `run()` 留下的时，失败后立即重连重写一次：
     不少 PLC 会断开空闲的连接，不重试的话停线后的第一件结果会丢；PLC 返回异常码时不重试（实现时补充）。
   - 寄存器布局（偏移相对 `start_address`；32 位数都从偶数偏移开始，方便 CODESYS 等按双字映射）：

     | 偏移 | 内容 |
     |---|---|
     | 0 | 序号：每次写入成功加 1，在 1~65535 之间循环；0 表示还没写过 |
     | 1 | 总判定：0 没有判定，1 OK，2 NG。有一项 NG 就是 NG |
     | 2 | 本次写入的测量项数 |
     | 3 | 标志：bit0 表示测量项多于 `max_count`，多出来的没有写 |
     | 4 起，每项 2 个寄存器 | 测量值。没找到时 `float32` 写 NaN，`int32` 写 −2147483648；超出 `int32` 范围的取最近的边界值，负方向取 −2147483647（−2147483648 只表示没找到） |
     | 4 + 2 × `max_count` 起，每项 1 个寄存器 | 各项判定：0 没有判定，1 OK，2 NG |

   - 写入顺序：先用 FC16 写偏移 1 以后的全部内容（一次最多 123 个寄存器，超过就分几次写），最后用 FC06 单独写序号。
     PLC 看到序号变了，数据一定已经写完整。
   - 处理异常响应（功能码最高位为 1）、事务号对不上、应答长度不对和超时；错误消息里写明 PLC 地址、功能码和异常码。
4. **测试**：
   - 测试里起一个模拟 PLC（`TcpListener` 加一个线程，按协议应答并记下寄存器）。
   - 检查寄存器内容、两种字序、两种数值类型、序号循环、测量项多于 `max_count`、异常响应、
     PLC 断开后下一次 `run()` 自动重连、PLC 没开时返回 `kUnavailable`。
   - 用流程文件把 `example.threshold` 接到 `io.modbus_tcp` 跑一遍，端口在测试里临时生成。
5. **文档**：
   - `docs/` 下写一份给 PLC 工程师看的寄存器说明（中文），带地址换算和字序的例子。
   - `docs/ARCHITECTURE.md` 补一段输出插件的说明。

## 不做

- 视觉做 Modbus 服务器（PLC 轮询）、PLC 触发拍照、从 PLC 读配方或指令。
- Modbus RTU（串口），以及西门子 S7、三菱 MC、欧姆龙 FINS 等其它 PLC 协议。
- 直接输出位姿（`Pose2D`）：以后加一个把位姿转成测量项的小算子，再接到这里。
- 把几个节点的测量结果合并成一个列表：以后加合并算子。

## 验收

- [x] `oi_net_tests` 和 `io.modbus_tcp` 的测试在三个平台 CI 通过（都在不带 OpenCV 的 `dev` 预设里跑）
- [x] `python3 tools/check_licenses.py` 通过
- [x] 寄存器说明文档写好（`docs/io-modbus-tcp.md`）
- [ ] Max 用实际 PLC 或 Modbus 调试工具验证一次寄存器布局

## 待确认

- 现场主要用哪几种 PLC？默认字序先按 Modbus 惯例用 `ABCD`；如果多数是三菱、汇川，可以把默认值改成 `CDAB`。
