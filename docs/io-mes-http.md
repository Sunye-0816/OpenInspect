# 把结果推给 MES（HTTP）

写给 MES 工程师和现场调试的人：检测服务 `oi_station` 每检测完一件，就用 HTTP POST 发一条 JSON 给 MES。本文说明怎么打开、
消息长什么样、MES 该怎么应答、断线以后怎么补发。

## 打开

在数据目录里写一个 `integration.json`（UTF-8），重启服务生效。用 [Windows 安装包](install-windows.md) 装的，就是
`C:\ProgramData\OpenInspect\data\integration.json`；自己启动的，是 `--data-dir` 指的目录，默认是工位文件旁边的
`oi_station_data`。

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
| `mes.url` | 必填。`http://主机[:端口][/路径][?查询参数]`，中文和空格要写成 `%` 编码。还不支持 https |
| `mes.headers` | 可选。每条消息另外带的请求头，比如口令。写了 `Content-Type` 就换掉默认的 `application/json; charset=utf-8` |
| `mes.timeout_ms` | 可选，默认 5000，100~60000。一条消息从连接到收完应答最多等这么久 |
| `mes.success` | 可选。有的 MES 不管成不成功都回 200，成没成功写在正文里，这时才要配。`pointer` 是那个值在正文里的位置（JSON Pointer，`/result/code` 表示 `result` 里的 `code`），等于 `equals` 才算收下。数字 `0` 和字符串 `"0"` 不一样，照 MES 实际返回的写 |

- 文件写错、写了不认识的键时，推送不开，检测照常运行，日志和状态接口（见“看状态”）写明哪里错了。
- 口令不会出现在日志和接口里，但是文件里是明文，安装包建的数据目录这台电脑上的普通用户都能读。要挡住他们，用管理员权限
  执行：

  ```bat
  icacls "C:\ProgramData\OpenInspect\data\integration.json" /inheritance:r /grant *S-1-5-18:F *S-1-5-32-544:F
  ```

- 第一次打开时，从服务这次启动以后的第一件开始发，不发以前的记录。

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
  ]
}
```

| 字段 | 说明 |
|---|---|
| `device` | 配置里的设备名 |
| `record` | 运行记录的编号，每件加 1，和界面“记录”页里的一样 |
| `time` | 检测完成的时间，带时区 |
| `station` | 工位 ID |
| `part_id` | 工件编号，外面没给时为 `null`（见“工件编号”） |
| `seq` | 这次运行里的第几件，每次开始运行从 1 数 |
| `outcome` | `pass` 合格，`fail` 不合格，`none` 流程里没有判定，`error` 流程出错（没找到工件等） |
| `error` | `outcome` 为 `error` 时是 `{"code": ..., "message": ...}`，否则为 `null` |
| `measurements` | 全部测量项，顺序和流程里一样，没有时是空数组。`verdict` 取 `pass`、`fail`、`unknown`（没判定）。`value` 为 `null` 表示没量出来，`lower`、`upper` 为 `null` 表示这一边不限 |

不带图片，也不带检测框、位姿这类输出。要看图，用 `record` 到界面的“记录”页或者
[记录接口](api/service-api.md) 里查。以后可能加字段，MES 遇到不认识的字段请忽略。

## MES 怎么应答

一条发完、收到应答，才发下一条，所以 MES 收到的顺序和检测的顺序一样。

| 应答 | 视觉怎么做 |
|---|---|
| 2xx；配了 `success` 时正文里的值还要对得上 | 算收下了，发下一条 |
| 400、409、413、422；或者 2xx，但 `success` 指的值不等于 `equals` | 算 MES 不收这一件：记日志、计数，**跳过**，发下一条 |
| 连不上、超时、其它状态码（包括 401、403、404、5xx）；或者 2xx，但正文里没有 `success` 指的值 | 一直**重发这一条**，隔 1 秒、2 秒、4 秒……最多隔 60 秒，后面的排队等着 |

- 口令过期（401）、地址填错（404）归在重发里：改好配置、重启服务以后接着发，一件不丢。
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

视觉不读码。要在消息里带上工件编号，由 PLC、上位机或者扫码程序在**触发拍照之前**写给视觉，写成功了再触发：

- HTTP：`PUT /api/v1/stations/<工位 ID>/part`，正文 `{"part_id": "SN20261210-0815"}`，要 `engineer` 角色，见
  [接口文档](api/service-api.md) 3.15。
- OPC UA：写变量 `Stations/<工位 ID>/NextPartId`，见 [io-opcua.md](io-opcua.md)。

每个编号只用一次。没写新编号就拍照的件，`part_id` 是 `null`，不会带上一件的编号。

## 看状态

界面“运行”页最上面一行写着 MES 正不正常、积压多少条、最近一次没发成的原因。程序要读时用
`GET /api/v1/integration`（[接口文档](api/service-api.md) 3.16）的 `mes`：

| `state` | 意思 |
|---|---|
| `idle` | 都发完了 |
| `sending` | 正在发 |
| `retrying` | 上一次没发成，过一会儿重发。原因在 `last_error` |
| `unavailable` | 运行记录库打不开，发不了 |

`pending` 是还没发的条数，`sent`、`rejected` 是服务启动以来收下的、不收的条数。日志里以 `[mes]` 开头的行是同样的内容，
连续失败、原因一样时只写一次。

## 没有 MES 时先试一下

用 Python 起一个假的 MES，把收到的打印出来，配置里的 `url` 写 `http://127.0.0.1:9000/`：

```python
from http.server import BaseHTTPRequestHandler, HTTPServer

class Mes(BaseHTTPRequestHandler):
    def do_POST(self):
        print(self.rfile.read(int(self.headers["Content-Length"])).decode("utf-8"))
        self.send_response(200)
        self.end_headers()

HTTPServer(("127.0.0.1", 9000), Mes).serve_forever()
```

按下面的命令也能看出 MES 那边通不通、应答对不对（把地址和口令换成实际的）：

```sh
curl -i -X POST http://192.168.1.50:8080/api/inspection -H "Content-Type: application/json" -H "Authorization: Bearer ..." -d "{\"device\": \"AOI-01\", \"record\": 1, \"time\": \"2026-12-10T09:00:05.320+08:00\", \"station\": \"top\", \"part_id\": \"TEST\", \"seq\": 1, \"outcome\": \"pass\", \"error\": null, \"measurements\": []}"
```

这条命令会真的发一条测试数据给 MES，先和 MES 工程师说好。
