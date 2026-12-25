# 把结果推给 MES（HTTP、HTTPS）

写给 MES 工程师和现场调试的人：检测服务 `oi_station` 每检测完一件，就用 HTTP POST 发一条 JSON 给 MES。本文说明怎么打开、
消息长什么样、MES 该怎么应答、断线以后怎么补发。

## 打开

在界面的“对接”页里配，要用管理员账号登录：

1. 填设备名、MES 的地址；MES 要口令时，在请求头里加一个 `Authorization`，值照 MES 给的写。
2. 点“发一条测试消息”，马上知道 MES 收没收下、为什么。会真的发一条过去（见“测试消息”），先和 MES 工程师说好。
3. 勾上“把每件的结果发给 MES”，点“保存”。马上生效，不用停止检测，也不用重启服务。

- 第一次打开时，从这时候以后的第一件开始发，不发以前的记录。关掉过再打开，把中间的件补发出去。
- 口令存进去以后，界面和接口都不再显示，要换就填新的。存着设置的文件只有系统、管理员和运行服务的账号能读写；里面是明文。
- 旧的设置自动备份在数据目录的 `backups/` 里，谁改的记在审计日志里。

### 加密（HTTPS）

MES 的地址是 `https://` 时照着填就行，端口不写就是 443。视觉先检查 MES 的证书，通不过就不发，等证书对了从断的地方接着发。

- 默认按工控机的 Windows 信任的证书机构检查：公网的 MES，或者工厂的根证书已经装进 Windows 的，不用另外设。
- MES 用自签名证书时，点“看 MES 的证书”，把 SHA-256 指纹给 MES 工程师核对，一样再点“只认这张证书”，然后保存。以后只认这一张，别人冒充不了；
  MES 换了证书，要重新看、重新选，换之前的结果留着，换好了补发。
- 也可以在同一个框里选 MES 那边给的证书文件。选的是证书机构的证书时，由它签发、主机名对得上的都认，MES 换证书不用再改。
- 没有“不检查证书”的开关：那样加密了也防不住冒充。
- 要视觉也出示证书的（双向认证）还不支持。

### 用文件配

界面上的设置存在数据目录的 `integration.json` 里（UTF-8），也可以自己写：批量装机时先写好一份，每台改个设备名。写完重启服务生效。
用 [Windows 安装包](install-windows.md) 装的，就是 `C:\ProgramData\OpenInspect\data\integration.json`；自己启动的，是
`--data-dir` 指的目录，默认是工位文件旁边的 `oi_station_data`。

```json
{
  "format": "openinspect.integration",
  "version": 1,
  "device": "AOI-01",
  "mes": {
    "url": "http://192.168.1.50:8080/api/inspection",
    "headers": {"Authorization": "Bearer 换成 MES 给的口令"},
    "timeout_ms": 5000,
    "success": {"pointer": "/code", "equals": 0}
  }
}
```

| 键 | 说明 |
|---|---|
| `device` | 必填。这台设备的名字，写进每条消息，几台设备连同一个 MES 时靠它分开。最多 128 字节 |
| `mes.enabled` | 可选，默认 `true`。`false` 是关掉，设置留着 |
| `mes.url` | 必填。`http://主机[:端口][/路径][?查询参数]`，中文和空格要写成 `%` 编码。加密时写 `https://` |
| `mes.certificate` | 可选，只认这张证书，PEM 文本，换行写成 `\n`。地址是 `https://` 才有用；不写时按这台电脑信任的证书机构检查 |
| `mes.headers` | 可选。每条消息另外带的请求头，比如口令。写了 `Content-Type` 就换掉默认的 `application/json; charset=utf-8` |
| `mes.timeout_ms` | 可选，默认 5000，100~60000。一条消息从连接到收完应答最多等这么久 |
| `mes.success` | 可选。有的 MES 不管成不成功都回 200，成没成功写在正文里，这时才要配。`pointer` 是那个值在正文里的位置（JSON Pointer，`/result/code` 表示 `result` 里的 `code`），等于 `equals` 才算收下。数字 `0` 和字符串 `"0"` 不一样，照 MES 实际返回的写 |

- 文件写错、写了不认识的键时，推送不开，检测照常运行，“对接”页、日志和状态接口（见“看状态”）写明哪里错了。
- 自己写的文件跟着数据目录的权限走，安装包建的数据目录这台电脑上的普通用户都能读。在“对接”页里存一次，就只有系统、管理员和
  运行服务的账号能读写了。

## 消息

`POST <url>`，正文是一条 JSON，一件一条：

```json
{
  "device": "AOI-01",
  "record": 1024,
  "time": "2026-12-10T09:00:05.320+08:00",
  "station": "top",
  "part_id": "SN20261210-0815",
  "seq": 36012,
  "outcome": "fail",
  "error": null,
  "measurements": [
    {"name": "宽度", "value": 12.53, "unit": "mm", "lower": 12.0, "upper": 12.5, "verdict": "fail"},
    {"name": "孔径", "value": 5.01, "unit": "mm", "lower": 4.9, "upper": null, "verdict": "pass"}
  ],
  "texts": [
    {"name": "read.text", "value": "SN20261210-0815"}
  ]
}
```

| 字段 | 说明 |
|---|---|
| `device` | 配置里的设备名 |
| `record` | 运行记录的编号，每件加 1，和界面“记录”页里的一样 |
| `time` | 检测完成的时间，带时区 |
| `station` | 工位 ID |
| `part_id` | 工件编号，外面没给、图上也没读到时为 `null`（见“工件编号”） |
| `seq` | 这次运行里的第几件，每次开始运行从 1 数 |
| `outcome` | `pass` 合格，`fail` 不合格，`none` 流程里没有判定，`error` 流程出错（没找到工件等） |
| `error` | `outcome` 为 `error` 时是 `{"code": ..., "message": ...}`，否则为 `null` |
| `measurements` | 全部测量项，顺序和流程里一样，没有时是空数组。`verdict` 取 `pass`、`fail`、`unknown`（没判定）。`value` 为 `null` 表示没量出来，`lower`、`upper` 为 `null` 表示这一边不限 |
| `texts` | 流程输出里的文字，也就是读码、读文字的“内容”，顺序和流程里一样，没有时是空数组。`name` 是 `<节点 ID>.<端口>`，`value` 是读到的内容，一次读到几个时每个一行（`\n` 隔开），没读到时是空字符串 |

**几台相机的工位**（几台相机拍同一个工件，一件还是一条消息），`measurements` 每一项多一个 `camera`，是在哪台相机的图上量的：

```json
{"name": "孔径", "value": 5.01, "unit": "mm", "lower": 4.9, "upper": 5.1, "verdict": "pass", "camera": "side"}
```

- 几台相机上用同样的算子时，测量名往往一样，要用 `camera` 和 `name` 一起认是哪一项。相机的名字就是界面上给它起的，例如 `top`、`side`。
- 一项要用几台相机的图才算得出来时，`camera` 是 `null`。
- 一台相机的工位没有这个字段。

不带图片，也不带检测框、位姿这类输出。要看图，用 `record` 到界面的“记录”页或者
[记录接口](api/service-api.md) 里查。以后可能加字段，MES 遇到不认识的字段请忽略。

### 测试消息

在“对接”页点“发一条测试消息”时，发的就是上面这种消息，`record` 和 `seq` 是 0，`station` 是 `"test"`，`part_id` 是 `"TEST"`，
`outcome` 是 `"none"`，`measurements`、`texts` 是空数组。真的结果 `record` 从 1 开始，MES 可以靠 `record` 为 0 认出来、不入库，但是照样要应答。

## MES 怎么应答

一条发完、收到应答，才发下一条，所以 MES 收到的顺序和检测的顺序一样。

| 应答 | 视觉怎么做 |
|---|---|
| 2xx；配了 `success` 时正文里的值还要对得上 | 算收下了，发下一条 |
| 400、409、413、422；或者 2xx，但 `success` 指的值不等于 `equals` | 算 MES 不收这一件：记日志、计数，**跳过**，发下一条 |
| 连不上、超时、其它状态码（包括 401、403、404、5xx）；或者 2xx，但正文里没有 `success` 指的值 | 一直**重发这一条**，隔 1 秒、2 秒、4 秒……最多隔 60 秒，后面的排队等着 |

- 口令过期（401）、地址填错（404）归在重发里：改好设置以后接着发，一件不丢。
- 应答越快越好：每件要等上一件的应答，应答要 100 毫秒，一秒最多发 10 件。跟不上时先攒着，不影响检测。先存下来再慢慢处理，
  是比较稳妥的做法。
- 应答正文最多 1 MB。不跟随重定向（3xx）。

## 断线、重启和重复

- 结果先存进本机的运行记录库，再从库里发，发到哪一条也记在库里。MES 停机、网线断了、视觉服务重启，恢复以后都从断的
  地方按顺序补发。
- 补发得了多久，看记录保留多少天（工位文件 `records` 的 `keep_days`，默认 90 天）。停得比这还久，删掉的那些发不出去，
  日志里会写。
- **同一件可能收到两次**：MES 已经收下、应答在路上断了，视觉会再发一遍。请按 `device` + `record` + `time` 去重，收到
  重复的照样回 2xx。只看 `record` 不够：记录库损坏重建以后，编号从 1 重新开始。
- 检测太快、记录库写不过来而丢掉的件（`GET /api/v1/run` 里的 `record_dropped`），MES 也收不到。

## 工件编号

编号有两个来源，外面给了的用外面的，没给才用图上读的。

**图上读的**：流程里有读码或者读文字的节点时，在“流程”页把“工件编号取自”设成它的“内容”。读到几行时取第一行。没读到，或者
超过 128 字节、带控制字符时，这一件的 `part_id` 是 `null`。

一件上不止一个码（例如序列号和批次标签）时，给编号单独放一个读码节点，只勾它的码制，或者把区域框在它上面。几个码放在一个节点里读，
漏读序列号的那一件会把批次号当成编号。

**外面给的**：由 PLC、上位机或者扫码程序在**触发拍照之前**写给视觉，写成功了再触发：

- HTTP：`PUT /api/v1/stations/<工位 ID>/part`，正文 `{"part_id": "SN20261210-0815"}`，要 `engineer` 角色，见
  [接口文档](api/service-api.md) 3.15。
- OPC UA：写变量 `Stations/<工位 ID>/NextPartId`，见 [io-opcua.md](io-opcua.md)。

每个编号只用一次。没写新编号就拍照的件不会带上一件的编号：图上读到了用读到的，否则 `part_id` 是 `null`。

## 看状态

界面的“对接”页和“运行”页最上面一行写着 MES 正不正常、积压多少条、最近一次没发成的原因。程序要读时用
`GET /api/v1/integration`（[接口文档](api/service-api.md) 3.16）的 `mes`：

| `state` | 意思 |
|---|---|
| `idle` | 都发完了 |
| `sending` | 正在发 |
| `retrying` | 上一次没发成，过一会儿重发。原因在 `last_error` |
| `unavailable` | 运行记录库打不开，发不了 |

`pending` 是还没发的条数，`sent`、`rejected` 是服务启动、改设置以来收下的、不收的条数。日志里以 `[mes]` 开头的行是同样的内容，
连续失败、原因一样时只写一次。

## 没有 MES 时先试一下

用 Python 在工控机上起一个假的 MES，把收到的打印出来，“对接”页里的地址填 `http://127.0.0.1:9000/`：

```python
from http.server import BaseHTTPRequestHandler, HTTPServer

class Mes(BaseHTTPRequestHandler):
    def do_POST(self):
        print(self.rfile.read(int(self.headers["Content-Length"])).decode("utf-8"))
        self.send_response(200)
        self.end_headers()

HTTPServer(("127.0.0.1", 9000), Mes).serve_forever()
```
