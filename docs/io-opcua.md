# OPC UA 服务器

写给 PLC、SCADA 工程师和现场调试的人：检测服务 `oi_station` 可以当 OPC UA **服务器**，PLC、SCADA、MES 当客户端来连，
读每个工位的状态和结果，也可以在拍照前把工件编号写进来，写一个变量让视觉拍照。本文说明怎么打开、有哪些变量、PLC 程序怎么写。

PLC 不支持 OPC UA 时用 [Modbus TCP](io-modbus-tcp.md)（那边是视觉主动写 PLC）；结果直接发给 MES 用
[HTTP 推送](io-mes-http.md)。几样可以同时开。

## 打开

在界面的“对接”页里配，要用管理员账号登录：

1. 填设备名。
2. 勾上“打开 OPC UA 服务器”。“从哪里能连”默认是**只有这台电脑**；要让 PLC 连，选“一个网口”，填工控机接 PLC 那块网卡的 IP，
   或者选“全部网口”。
3. 点“保存”。马上生效，不用停止检测，也不用重启服务。页面上写着 OPC UA 正不正常、PLC 该连哪个地址。

改了 OPC UA 的设置或者设备名，连着的客户端会断开，要重新连，`Result/Sequence` 从 0 重新数；只改 MES 的设置不影响。

### 加密

默认不加密。OPC UA 走的网络和办公网分不开时打开：

1. “加密”选“加密和不加密的都能连”，保存。现在连着的客户端会断一下，自己重新连上，设置不用改。
2. 点“证书和信任的客户端”，下载“这台设备的证书”（`.der`），在 PLC 那边导入成信任的。
3. PLC 那边选安全策略 `Basic256Sha256`、安全模式“签名并加密”，再连。第一次会被拒绝，PLC 的证书出现在“来连过、还没信任的”里；核对指纹，
   点“信任”，PLC 再连就通了。也可以先把 PLC 的证书文件导进来。
4. 每个客户端都改好以后，把“加密”改成“只有加密的能连”。

- “什么证书都收”省掉第 3 步的信任：照样加密，只是不认是谁，谁都能来连，要靠账号和密码管。
- 打开加密以后不再收明文的密码。没有加密的客户端又要用密码登录的，要能单独把密码加密了发；不行的话改成加密连接。
- 点“不再信任”，那个客户端马上断开。OPC UA 服务器会重启，别的客户端也断一下，自己重新连上。
- 改了设备名会换一张证书，PLC 那边要重新信任。换了 IP、私钥可能泄露时，点“重新生成”。

### 用文件配

界面上的设置存在数据目录的 `integration.json` 里（UTF-8），也可以自己写：批量装机时先写好一份，每台改个设备名。写完重启服务生效。
用 [Windows 安装包](install-windows.md) 装的，就是 `C:\ProgramData\OpenInspect\data\integration.json`；自己启动的，是
`--data-dir` 指的目录，默认是工位文件旁边的 `oi_station_data`。和 MES 推送是同一个文件，两样都要时写在一起。

```json
{
  "format": "openinspect.integration",
  "version": 1,
  "device": "AOI-01",
  "opcua": {
    "listen": "0.0.0.0",
    "port": 4840,
    "anonymous": "read",
    "max_measurements": 32
  }
}
```

| 键 | 说明 |
|---|---|
| `device` | 必填。这台设备的名字，最多 128 字节 |
| `opcua.enabled` | 可选，默认 `true`。`false` 是关掉，设置留着 |
| `opcua.listen` | 可选，监听的 IP 地址。默认 `127.0.0.1`，**只有本机能连**；要让 PLC 连，写接 PLC 那块网卡的 IP，或者写 `0.0.0.0` 监听全部网卡 |
| `opcua.port` | 可选，默认 4840 |
| `opcua.anonymous` | 可选，不登录的客户端能做什么：`none` 不能连，`read`（默认）只能读，`write` 还能写工件编号、触发拍照 |
| `opcua.max_measurements` | 可选，默认 32，1~1000。测量值数组的长度，见“测量值数组” |
| `opcua.security` | 可选，`none`（默认）不加密，`optional` 加密和不加密的都能连，`required` 只有加密的能连 |
| `opcua.trust_any_client` | 可选，默认 `false`。`true` 时加密的客户端什么证书都收 |

- 文件写错、写了不认识的键时，OPC UA 不开，检测照常运行，“对接”页、日志和状态接口（见“看状态”）写明哪里错了。
- 端口被占用、网卡还没好时，每 5 秒再试一次，不用重启服务。
- Windows 安装包已经给 `oi_station.exe` 加了“专用网络”和“域网络”的防火墙规则，不用另开 4840 端口。网口被识别成“公用网络”
  时连不上，先在 Windows 网络设置里改成专用网络。

## 连接

| 项 | 值 |
|---|---|
| 地址 | `opc.tcp://<工控机 IP>:4840` |
| 安全策略、安全模式 | 没打开加密时只有 `None`、`None`。打开以后有 `Basic256Sha256`、`Aes128_Sha256_RsaOaep`、`Aes256_Sha256_RsaPss`，每种都有“签名”和“签名并加密”；`None` 只在“加密和不加密的都能连”时还能用 |
| 身份 | 匿名，或者用户名和密码（和网页界面是同一套账号）。不支持用证书登录 |
| 命名空间 | `urn:openinspect:station`，下标一般是 2；下标可能变，程序里最好按这个 URI 去查 |

写工件编号、触发拍照要 `engineer` 或 `admin` 角色的账号，或者把“不登录的客户端”（`anonymous`）设成能写；`viewer` 角色只能读。
服务没配账号文件时，用密码登录一律被拒绝。密码连续输错会锁一段时间，规则和网页登录一样，但是分开计数：全部 OPC UA 客户端的同一个用户名算在一起，网页登录
不受影响。

账号删了或者改了密码，用它连着的客户端最多 1 秒后会话就被关掉，订阅也停，要用新的密码重新登录；改了角色按新的角色算。
给 PLC 单独建一个账号，不要用某个人的。改了这个账号的密码，马上在 PLC 上也换掉：PLC 拿旧密码自动重连，错 5 次以后要等
5 分钟才能登录。

## 变量

节点 ID 都是字符串，下表写的是 `s=` 后面的部分，例如 `ns=2;s=Stations/top/Result/Outcome`。`<工位>` 是工位 ID，里面的 `/` 写成
`%2F`，`%` 写成 `%25`。在 UaExpert 这类软件里，从 `Objects` → `OpenInspect` 往下找。

| 节点 | 类型 | 说明 |
|---|---|---|
| `Device` | String | 配置里的设备名 |
| `Version` | String | OpenInspect 的版本 |
| `RunState` | String | `stopped`、`starting`、`running`、`stopping` |
| `Stations/<工位>/State` | String | `stopped`、`waiting_camera`、`running`、`reconnecting` |
| `Stations/<工位>/Ready` | Boolean | 可以触发拍照：正在运行，而且相机连着。等信号拍照的工位还要上一件做完了 |
| `Stations/<工位>/NextPartId` | String，**可写** | 下一件的工件编号，用过以后变空 |
| `Stations/<工位>/Trigger` | UInt32，**可写** | 触发号：写一个不是 0 的数就拍一张，见“触发拍照” |
| `…/TriggerCaptured`、`TriggerDone` | UInt32 | 拍完的触发号、做完的触发号 |
| `…/TriggerResult` | Int32 | 做完的那个触发号的结果，数字的意思见“触发拍照” |
| `Stations/<工位>/Counters/Total` | UInt32 | 这次运行检测了几件 |
| `…/Counters/Pass`、`Fail`、`None`、`Error` | UInt32 | 其中合格、不合格、没有判定、流程出错的件数 |

最近一件的结果，都在 `Stations/<工位>/Result/` 下面：

| 节点 | 类型 | 说明 |
|---|---|---|
| `Sequence` | UInt32 | OPC UA 打开以来的第几件，**变了就是有新结果**。0 表示还没有 |
| `Time` | DateTime | 检测完成的时间（OPC UA 规定用 UTC，比北京时间早 8 小时） |
| `PartId` | String | 工件编号，外面没给、图上也没读到时为空 |
| `RunSeq` | UInt32 | 这次运行里的第几件，每次开始运行从 1 数 |
| `Outcome` | Int32 | 总判定：0 没有判定，1 OK，2 NG，3 流程出错（没找到工件等） |
| `Error` | String | 流程出错的原因，没出错时为空 |
| `FlowMs` | Double | 流程用了多少毫秒 |
| `MeasurementCount` | Int32 | 测量项数，可能比数组长 |
| `Names`、`Units` | String 数组 | 测量项的名字、单位 |
| `Cameras` | String 数组 | 几台相机的工位：各项是在哪台相机的图上量的，例如 `top`、`side`；几台相机的图都用到的一项是空的。几台相机的测量名一样时靠它分。一台相机的工位全是空的 |
| `Values` | Double 数组 | 测量值，没量出来是 NaN |
| `Lower`、`Upper` | Double 数组 | 下限、上限，这一边不限时是负、正无穷大 |
| `Verdicts` | Int32 数组 | 各项判定：0 没有判定，1 OK，2 NG |
| `Json` | String | 这一件的全部内容，和[发给 MES 的消息](io-mes-http.md)一样，只是没有 `record` |

**测量值数组**：七个数组的长度固定，都是 `max_measurements`，第 i 个元素说的是同一项，顺序和流程里一样。没用到的位置是 0 或空
字符串，有效的只有前 `MeasurementCount` 个；项数比数组长时，多出来的只在 `Json` 里。PLC 里的数组也按这个长度建。

开始运行、停止都不清掉最近一件的结果。换了工位文件、下一次开始运行时，工位节点跟着增减，没变的工位不受影响。

## PLC 程序怎么读结果

1. 记住上次的 `Sequence`，定时读它（或者订阅它），**变了**就说明有新结果。只判断“变了”，不要判断“加了 1”：读得慢时会跳过
   几件；视觉服务重启、改了 OPC UA 的设置后从 0 重新数。
2. 变了以后，用**一次读请求**把 `Sequence` 和要用的变量一起读回来（西门子用 `OPC_UA_ReadList`，别的平台找“读多个变量”的
   指令）。一次读请求读到的一定是同一件；分成几次读，中间可能换成了下一件。只订阅也行，但是各变量的通知可能不在同一条里，
   要按同一件用时改用读，或者只订阅 `Json`。
3. 先看 `Outcome`。3（流程出错）按 NG 处理，还是停线报警，由现场定。
4. 建议设看门狗：触发拍照后，规定时间内 `Sequence` 没变就按视觉故障处理。

每件都要、一件都不能少的客户端（SCADA、数据采集软件），订阅 `Json`：采样间隔写 0，队列长度写大一些（比如 100，最大 1000），
丢弃方式选“丢最旧的”。视觉最快每 10 毫秒发布一次，两次发布之间的几件都在队列里。断线期间的件补不回来，要补的用
[MES 推送](io-mes-http.md) 或者[记录接口](api/service-api.md)。

## 工件编号

编号有两个来源，外面给了的用外面的，没给才用图上读的：流程里有读码或者读文字的节点时，在“流程”页把“工件编号取自”设成它的
“内容”，读到的就写进 `Result/PartId`，PLC 什么都不用写。一件上有几个码、几行字时，全部内容在 `Json` 的 `texts` 里。

要由 PLC 给编号时，在**触发拍照之前**写给视觉：

1. 等 `Ready` 为 true。
2. 把编号写进 `NextPartId`，等写请求返回成功。
3. 触发拍照。
4. `Sequence` 变了以后读结果，核对 `Result/PartId` 是不是刚才写的。

- 编号是 String，1~128 字节，不能有控制字符，不合要求返回 `BadOutOfRange`。写空字符串表示清掉。
- 每个编号只用一次，用过以后 `NextPartId` 变空。没写新编号就拍照的件不会带上一件的编号：图上读到了用读到的，否则 `PartId` 是空的。
- 按时间对应：一张图用的是它到达之前最后写进来的编号。所以要等写成功了再触发，不要同时做。
- 开始运行时清空所有工位的编号，所以要先开始运行，再写编号。
- [接口文档](api/service-api.md) 3.15 的 HTTP 接口写的是同一个编号。

## 触发拍照

只用于拍照方式是“等信号拍照”的工位（怎么选、怎么设见 [io-plc-trigger.md](io-plc-trigger.md)）。工件停稳以后：

1. 等 `Ready` 为 true。有工件编号的，先写 `NextPartId`。
2. 往 `Trigger` 写一个新的触发号，比如每件加 1，不能是 0。写请求返回成功，就是相机已经去拍了。
3. `TriggerCaptured` 等于这个号时，图已经收到，工件可以动了。
4. `TriggerDone` 等于这个号时做完了。用**一次读请求**把 `TriggerDone`、`TriggerResult` 和 `Result/` 下要用的变量一起读回来，
   读到的一定是这一件的。

| `TriggerResult` | 意思 |
|---|---|
| 0 | 做完了，但是流程里没有判定 |
| 1 | OK |
| 2 | NG |
| 3 | 流程出错 |
| 4 | 没拍：没在运行、相机没连上，或者这个工位不是等信号拍照的 |
| 5 | 没拍：上一件还没做完 |
| 6 | 拍了，但是没收到图 |

- 每写一次就是一个信号，写和上次一样的数也拍。没拍成（4、5）时写请求返回 `BadInvalidState`，`TriggerDone` 也变成这个号，两样看
  一样就行。
- 写请求超时、不知道写进去没有时，先读一下 `Trigger`：等于这个号就是写进去了，等 `TriggerDone`；不等于再写一次。
- 一次只做一件，不排队。界面上的“拍一张”和 Modbus TCP 也能给同一个工位信号，它们拍的件不影响这几个变量，但是会让 `Ready` 变成
  false。
- 写 0 把另外三个变量清成 0，不拍。
- 触发拍照后规定时间内 `TriggerDone` 没变，按视觉故障处理。
- 工件在动的，不要用这个办法：每次从写到曝光的时间不一样，用接线触发。

## 安全

- 默认**不加密**，密码和数据在网线上都是明文，这时只在设备专用的网络里用。和办公网分不开时打开加密（见“加密”），不管加不加密都不要接到
  互联网；“从哪里能连”填接 PLC 那块网卡的 IP，比“全部网口”好。
- “不登录的客户端”设成能写，这个网络里的任何设备就都能写工件编号、触发拍照，只在 PLC 不方便用密码登录时用。
- 客户端只能写 `NextPartId` 和 `Trigger`，不能开始、停止运行，也不能改流程。
- 登录会记进审计日志，客户端一栏写 `opcua`。

## 看状态

界面的“对接”页和“运行”页最上面一行写着 OPC UA 正不正常、连着几个客户端。程序要读时用
`GET /api/v1/integration`（[接口文档](api/service-api.md) 3.16）的 `opcua`：`sessions` 是现在连着的客户端数，`error` 是
没启动起来的原因，正常时为 `null`。日志里以 `[opcua]` 开头的行是同样的内容。

| 现象 | 多半是 |
|---|---|
| 连不上，超时 | “从哪里能连”还是默认的“只有这台电脑”；防火墙或者网络类型是“公用网络” |
| 连不上，被拒绝 | 服务没启动，OPC UA 没打开或者没启动起来（看“对接”页），或者端口写错 |
| 提示安全策略不支持 | 客户端选了加密，这边没打开，两边改成一样；或者客户端用的是已经不安全的 `Basic128Rsa15`、`Basic256`，换一种 |
| 加密连接返回 `BadSecurityChecksFailed`、`BadCertificateUntrusted` | 客户端的证书还没信任，到“证书和信任的客户端”里点“信任”；或者客户端那边没信任这台设备的证书 |
| 客户端报 `BadCertificateTimeInvalid` | 两边的时钟差太多，先对时 |
| `BadIdentityTokenRejected`、`BadUserAccessDenied` | “不登录的客户端”设成了不能连，又没登录；用户名、密码不对，或者输错太多次被锁住 |
| 写编号、触发号返回 `BadUserAccessDenied` | 没登录，或者登录的账号是 `viewer` 角色 |
| 写编号、触发号返回 `BadTypeMismatch` | 编号写的不是 String，触发号写的不是 UInt32 |
| 写触发号返回 `BadInvalidState` | 没拍，原因看 `TriggerResult`：4 是没在运行、相机没连上或者拍照方式不对，5 是上一件还没做完 |

用 Python 的 [asyncua](https://pypi.org/project/asyncua/) 可以先不接 PLC 试一下（`pip install asyncua`，它是 LGPL，只在调试的电脑上
用，不随产品发布）：

```python
from asyncua import ua
from asyncua.sync import Client

with Client("opc.tcp://127.0.0.1:4840") as client:
    ns = client.get_namespace_index("urn:openinspect:station")
    names = ["Sequence", "PartId", "Outcome", "Values"]
    nodes = [client.get_node(ua.NodeId(f"Stations/top/Result/{name}", ns)) for name in names]
    print(client.read_values(nodes))  # 一次读请求
```
