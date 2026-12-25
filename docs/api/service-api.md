# 检测服务接口（版本 1）

检测服务 `oi_station`（任务 022）和界面之间的接口：HTTP 加 WebSocket。界面（任务 023 起）、别的电脑上的浏览器、
要主动来取数据的 MES 都按本文件连服务。本文件是契约文件（AGENTS.md 第 3 节），改动要单独提 PR，由 Max 批准。

为什么这样分工见 ARCHITECTURE.md 的“检测服务和界面”。

## 1. 基本约定

- 地址 `http://<主机>:<端口>/api/v1/`。默认只监听 `127.0.0.1`，默认端口 **8640**，用启动参数改（任务 022）。
  打开加密（3.29）以后还有 `https://<主机>:<端口>/api/v1/`，默认端口 **8643**，资源、令牌和规则完全一样，WebSocket 用 `wss://`。
- 不在 `/api/` 下的路径给界面的静态文件（3.9）。
- 正文是 UTF-8 JSON（`Content-Type: application/json`），图像是二进制（第 5 节）。带正文的请求必须声明
  `Content-Type: application/json`，否则返回 415；请求正文最大 8 MiB，超过返回 413。正文要带 `Content-Length`，
  分块传输（带 `Transfer-Encoding`）的不收，返回 411：收下来才知道有多大。例外：上传样图（3.12）、
  数据集文件（3.20）的正文是文件本身，`Content-Type: application/octet-stream`，最大 64 MiB；上传大文件（3.17）同样，最大 4 GiB。
- 时间写成带时区的 RFC 3339 本地时间，精确到毫秒，例如 `"2026-12-10T13:05:00.123+08:00"`。
  耗时是数字，单位看字段名的后缀（`_ms` 毫秒，`_sec` 秒）。
- 返回都带 `Cache-Control: no-store`。不发 CORS 头，所以浏览器里只有服务自己给的页面（同源）能调接口。
- 路径里的 `{id}` 是工位 ID，按磁盘上现在的工位文件找；找不到返回 404，`reason` 为 `station_not_found`。
- **几台相机的工位**：一个工位可以有几台相机拍同一个工件，每台一张图，一起算一件（ARCHITECTURE.md 的“几台相机拍同一个工件”）。
  相机用它的 `input`（流程输入的名字，例如 `top`、`side`）区分，在工位文件里排第一的是主相机。本文件里标着“几台相机的工位”的字段，
  只有这种工位才写，一台相机的工位没有这些字段；原来只有一张图的字段（`frame_id`、`image` 等）在这种工位里是主相机的。

### 出错时的返回

```json
{"error": {"code": "FailedPrecondition", "reason": "running", "message": "运行中不能替换流程，先停止运行"}}
```

- `code`：`oi::StatusCode` 去掉前缀 `k` 的名字，另有两个接口专用的 `Unauthenticated` 和 `TooManyRequests`。
- `reason`：给程序判断用的细分原因，取值写在各资源里；没有细分时不写这个字段。
- `message`：给人看的说明，内容不固定，程序不要解析它。

| `code` | 来自 | HTTP 状态码 |
|---|---|---|
| `InvalidArgument` | `kInvalidArgument` | 400；方法不对 405（`reason` 为 `method_not_allowed`），正文没带 `Content-Length`（分块传输）411，正文太大 413，`Content-Type` 不对 415 |
| `NotFound` | `kNotFound` | 404 |
| `AlreadyExists` | `kAlreadyExists` | 409 |
| `FailedPrecondition` | `kFailedPrecondition` | 409；`If-Match` 和现在的版本不同 412，没带 `If-Match` 428 |
| `PermissionDenied` | `kPermissionDenied` | 403 |
| `Unavailable` | `kUnavailable` | 503 |
| `Internal` | `kInternal` | 500 |
| `DeadlineExceeded` | `kDeadlineExceeded` | 504 |
| `Unauthenticated` | 接口专用：没登录，或者令牌不对、过期 | 401 |
| `TooManyRequests` | 接口专用：登录失败次数太多 | 429，带 `Retry-After` 头（秒） |

### 兼容规则

- 只加资源、字段、WebSocket 消息类型或 `reason` 的取值时，版本号不变。
- 删除字段，或者改变已有字段的含义、类型时，路径升到 `/api/v2/`。
- 客户端忽略不认识的字段和消息类型；服务忽略请求外层不认识的字段（工位文件、流程的 `content` 照它们自己的格式严格检查）。

## 2. 登录和权限

### 角色

| 角色 | 谁 | 能做什么 |
|---|---|---|
| `viewer` | 操作工 | 只看：服务信息、注册表、相机、工位文件、流程、运行状态、结果、预览图、原图局部、锁、模型库、字模库、有哪些 Python 算子、训练任务、显卡加速；登录以后能改自己的密码 |
| `engineer` | 工程师 | `viewer` 能做的，加上开始和停止运行、锁定和替换工位文件和流程、运行中改参数、给下一件的工件编号、给拍照信号、导入和删除模型、教和删除字模、管数据集、标注、转换和训练、做显卡检查、看 Python 算子的脚本和日志、看审计日志 |
| `admin` | 管理员 | `engineer` 能做的，加上解开别人的锁、看和改对接设置、改加密设置和证书、装和删训练环境、开关显卡加速和装它的运行库、存和删 Python 算子、装它们用的包（3.32）、管账号（3.26） |

角色不够返回 403 `PermissionDenied`。

### 令牌

- `POST /api/v1/auth/login` 用名字和密码换令牌，之后的请求带 `Authorization: Bearer <令牌>`。
- 令牌是操作系统的密码学随机数生成器给出的 32 字节，写成 base64url（43 个字符，不补 `=`）。令牌只存在服务的
  内存里，服务重启后要重新登录。
- 有效期 12 小时，从登录时算，不续期。过期返回 401，`reason` 为 `token_expired`；令牌不认识（写错、已退出登录、
  服务重启过）返回 401，`reason` 为 `token_invalid`。
- 不带令牌的请求：从本机（`127.0.0.1`、`::1`）来的按 `viewer` 处理；从别的地址来的，除了 `GET /api/v1/info`、
  `POST /api/v1/auth/login`、`POST /api/v1/auth/logout` 和静态文件，一律返回 401，`reason` 为 `login_required`。
- 带了令牌但令牌不对或过期时，本机来的也返回 401，不悄悄当成 `viewer`，界面才知道该重新登录。
- 监听本机以外的地址时必须给账号文件，而且里面至少有一个账号，否则服务拒绝启动。

### 账号文件

```json
{
  "format": "openinspect.users",
  "version": 1,
  "users": [
    {"name": "zhang", "role": "engineer", "password": "$argon2id$v=19$m=65536,t=3,p=4$<盐>$<哈希>"}
  ]
}
```

- `name`：1~32 个字符，不能有空白和控制字符，可以用中文，区分大小写，文件内唯一。
- `role`：`viewer`、`engineer` 或 `admin`。
- `password`：只存 Argon2id 哈希，不存明文。写成通用的 PHC 字符串
  `$argon2id$v=19$m=<内存 KiB>,t=<遍数>,p=<通道数>$<盐>$<哈希>`，盐和哈希用标准 base64 字母表、不补 `=`。
  新算的哈希用 [RFC 9106 第 4 节](https://www.rfc-editor.org/rfc/rfc9106#section-4)的第二推荐参数：m=65536
  （64 MiB）、t=3、p=4，盐 16 字节（系统随机数），哈希 32 字节。参数跟着哈希存，以后调高参数不影响已有账号。
- 密码至少 8 个字符，最多 128 字节。
- 账号文件由服务（3.26）和命令行（任务 022）写，只有系统、管理员和写它的账号能读写。第一个管理员只能用命令行建。
- 用命令行改的，服务在每次登录、查令牌（最多每秒一次）时检查文件改过没有（修改时间和大小），改过就重新读。
- 被删掉的账号、改了角色或密码的账号，已经发出的令牌立即作废，它们的锁解开，WebSocket 用 4401 断开。用这个账号连着的
  OPC UA 客户端也一样：账号删了、密码改了，读写都不行，要重新登录；改了角色，马上按新角色算。

### 登录和退出

`POST /api/v1/auth/login`，谁都能调：

```json
{"user": "zhang", "password": "********"}
```

返回 200：

```json
{"token": "q3ZlUvUj6cB0yJm1oTZp8bW4ka9xG2nPcHq7RrLsYtE", "user": "zhang", "role": "engineer", "expires_at": "2026-12-11T01:05:00.000+08:00"}
```

- 名字不存在和密码不对都返回 401，`reason` 为 `bad_credentials`，不说是哪个不对。
- 账号文件里一个账号都没有时返回 409，`reason` 为 `no_users`：谁也登录不了，要先建一个。
- 同一个客户端地址对同一个名字连续失败 5 次后，5 分钟内再用这个名字登录都返回 429 `TooManyRequests`，
  `Retry-After` 给剩下的秒数。登录成功时清零。
- 一次只算一个登录的哈希，别的登录排队，不和检测线程抢多个核。

`POST /api/v1/auth/logout`：令牌立即作废，它持有的锁一起解开（3.7），返回 204。没带令牌也返回 204。

`PUT /api/v1/auth/password`：改自己的密码，要登录，什么角色都行；本机没登录时返回 401，`reason` 为 `login_required`。

```json
{"old_password": "********", "new_password": "********"}
```

- 返回 204。这次登录的令牌接着能用，这个账号别的登录都作废。
- 旧密码不对返回 403，`reason` 为 `wrong_password`；失败次数和登录算在一起，太多时同样返回 429。
- 新密码不合要求返回 400，`reason` 为 `bad_password`。

`GET /api/v1/auth/me`（`viewer`）：

```json
{"user": "zhang", "role": "engineer", "expires_at": "2026-12-11T01:05:00.000+08:00", "client": "192.168.1.50"}
```

本机没登录时为 `{"user": null, "role": "viewer", "expires_at": null, "client": "127.0.0.1"}`。

### 审计日志

服务把每个改动和每次登录写进数据目录（启动参数，任务 022）里的 `audit.jsonl`：一行一条 JSON，只追加。
文件超过 10 MiB 时改名为 `audit-<年月日>_<时分秒>.jsonl`，另起一个新文件，旧文件不自动删。

```json
{"time": "2026-12-10T13:05:00.123+08:00", "user": "zhang", "role": "engineer", "client": "192.168.1.50", "action": "flow.replace", "target": "top", "result": "ok", "detail": {"path": "D:/line1/flows/top.json", "old_revision": "9f2c41d07a1e3b58", "new_revision": "0b7e5a2c9d4f1e63", "backup": "backups/20261210_130500_123_flow_top.json"}}
```

| `action` | 什么时候写 | `target` |
|---|---|---|
| `service.start`、`service.stop` | 服务启动、退出 | 工位文件路径 |
| `auth.login` | 登录，成功和失败都写 | 登录用的名字 |
| `auth.logout` | 退出登录 | 名字 |
| `run.start`、`run.stop` | 开始、停止运行 | 空字符串 |
| `station_file.replace` | 替换工位文件 | 工位文件路径 |
| `flow.replace` | 替换流程 | 工位 ID |
| `flow.create` | 新建流程文件（3.5） | 工位 ID |
| `flow.params` | 改流程的参数（3.30） | 工位 ID；`detail` 里有 `changes`（每个参数的旧值和新值）、`applied`（从第几件起用新参数） |
| `lock.break` | 管理员解开别人的锁 | 锁住的文件路径 |
| `integration.replace` | 改对接设置（3.16） | `integration.json` 的路径 |
| `integration.test` | 给 MES 发测试消息（3.16） | MES 的地址，不带查询参数；`detail` 里有 `outcome` |
| `integration.opcua_trust`、`integration.opcua_untrust` | 信任、不再信任一个 OPC UA 客户端（3.16） | 证书的 `sha256`；`detail` 里有 `application_uri` |
| `integration.opcua_certificate` | 重新生成 OPC UA 服务器的证书（3.16） | 新证书的 `sha256` |
| `https.replace` | 改网页加密的设置（3.29） | `https.json` 的路径；`detail` 里有 `enabled`、`port`、`http` |
| `https.certificate` | 生成、导入网页的证书（3.29） | 新证书的 `sha256`；`detail` 里有 `source`、`names` |
| `model.import`、`model.delete` | 导入、删除模型（3.18） | 模型名 |
| `font.save`、`font.delete` | 新建或者替换、删除字模文件（3.28） | 字模文件的名字；`detail` 里有 `glyphs`（存了几个样子）、`old_revision`、`new_revision`、`backup` |
| `python.save`、`python.delete` | 新建或者替换、删除一个 Python 算子（3.32） | 算子的名字；`detail` 里有 `old_revision`、`new_revision`、`backup` |
| `python.package_install`、`python.package_remove` | 装、删 Python 算子用的包（3.32） | 空字符串、包名；`detail` 里有 `packages`（名字、版本、文件的 `sha256`） |
| `training.env_install`、`training.env_remove` | 装或更新、删除训练环境（3.19） | 训练目录 |
| `training.dataset_create`、`training.dataset_delete` | 新建、删除数据集（3.20） | 数据集名 |
| `training.classes_replace` | 改数据集的类别（3.23） | 数据集名；`detail` 里有加了、改了名、删了哪些，删掉几个目标 |
| `training.job_start`、`training.job_stop`、`training.job_cancel` | 开始、提前结束、取消训练任务（3.22） | 任务编号；`detail` 里有 `kind` 和参数 |
| `acceleration.enable`、`acceleration.disable` | 打开、关掉显卡加速（3.25） | 显卡的名字 |
| `acceleration.runtime_install`、`acceleration.runtime_remove` | 装（同时同意 NVIDIA 的许可协议）、删运行库 | 运行库的版本 |
| `acceleration.check` | 显卡检查做完、失败或取消 | 模型名，没选模型时为空字符串；`detail` 里有 `state` |
| `user.add`、`user.remove`、`user.set_password`、`user.set_role` | 加、删账号，改密码（自己改的 `user` 和 `target` 相同），改角色（3.26 或者命令行） | 名字 |

- `user`、`role`：谁做的；本机没登录、服务自己（启动、退出）、命令行时为 `null`。
- `result`：成功为 `"ok"`，失败为错误的 `code`。`detail` 按 `action` 不同，可以没有。
- 不写密码、令牌和文件内容；`flow.params` 只写改了的那几个参数的值。存一张图的标注（3.23）不写：一天能有几千次。

`GET /api/v1/audit?limit=100&before=<时间>`（`engineer`）：从新到旧给出最多 `limit` 条（1~1000，默认 100）；
给了 `before` 就只给这个时间以前的。只查当前的 `audit.jsonl`，改过名的旧文件直接打开看。

```json
{"entries": [{"time": "2026-12-10T13:05:00.123+08:00", "user": "zhang", "action": "flow.replace", "...": "同上"}], "more": true}
```

## 3. HTTP 资源

| 方法和路径 | 角色 | 说明 |
|---|---|---|
| `GET /api/v1/info` | 不用登录 | 服务信息（3.1） |
| `POST /api/v1/auth/login`、`POST /api/v1/auth/logout` | 不用登录 | 登录、退出（第 2 节） |
| `GET /api/v1/auth/me` | `viewer` | 当前身份 |
| `PUT /api/v1/auth/password` | 登录了的 | 改自己的密码（第 2 节） |
| `GET`、`POST /api/v1/users` | `admin` | 列出、加账号（3.26） |
| `PUT`、`DELETE /api/v1/users?name=<名字>` | `admin` | 改角色或者密码、删账号 |
| `GET /api/v1/registry` | `viewer` | 算子、推理后端、相机驱动（3.2） |
| `GET /api/v1/cameras` | `viewer` | 能找到的相机（3.3） |
| `GET`、`PUT /api/v1/station-file` | `viewer`、`engineer` | 读、替换工位文件（3.4） |
| `POST /api/v1/stations/{id}/camera/tune` | `engineer` | 打开工位的相机，看着图调曝光、增益（3.31） |
| `PUT`、`DELETE /api/v1/stations/{id}/camera/tune/{编号}` | `engineer` | 改曝光、增益，调完放开相机 |
| `POST /api/v1/stations/{id}/camera/tune/{编号}/shot` | `engineer` | 拍一张，返回缩小后的 8 位图 |
| `GET`、`PUT /api/v1/stations/{id}/flow` | `viewer`、`engineer` | 读、替换（新建）工位的流程（3.5） |
| `PUT /api/v1/stations/{id}/flow/params` | `engineer` | 只改流程的几个参数，运行中也能改（3.30） |
| `POST /api/v1/stations/{id}/flow/try` | `engineer` | 试跑流程（3.11） |
| `GET /api/v1/run` | `viewer` | 运行状态和统计（3.6） |
| `POST /api/v1/run/start`、`POST /api/v1/run/stop` | `engineer` | 开始、停止运行 |
| `GET /api/v1/locks` | `viewer` | 现在的锁（3.7） |
| `POST`、`DELETE /api/v1/station-file/lock` | `engineer` | 锁定（续期）、解锁工位文件 |
| `POST`、`DELETE /api/v1/stations/{id}/flow/lock` | `engineer` | 锁定（续期）、解锁工位的流程 |
| `GET /api/v1/stations/{id}/frames` | `viewer` | 工位留着的最近几帧（3.8） |
| `GET /api/v1/stations/{id}/frames/{seq}/image` | `viewer` | 一帧缩小后的 8 位图 |
| `GET /api/v1/stations/{id}/frames/{seq}/region` | `viewer` | 一帧原图的一块 |
| `GET`、`POST /api/v1/samples` | `viewer`、`engineer` | 列出、上传样图（3.12） |
| `GET /api/v1/samples/{id}/image`、`GET /api/v1/samples/{id}/region` | `viewer` | 样图缩小后的 8 位图、原图的一块 |
| `DELETE /api/v1/samples/{id}` | `engineer` | 删掉一张样图 |
| `GET /api/v1/records`、`GET /api/v1/records/{id}` | `viewer` | 运行记录（3.13） |
| `GET /api/v1/records/{id}/image`、`GET /api/v1/records/{id}/region` | `viewer` | 记录的原图缩小后的 8 位图、原图的一块 |
| `POST /api/v1/stations/{id}/flow/replay` | `engineer` | 用一批记录的原图重跑流程（3.14） |
| `GET`、`DELETE /api/v1/stations/{id}/flow/replay/{n}` | `viewer`、`engineer` | 重跑的进度和结果、取消 |
| `PUT /api/v1/stations/{id}/part` | `engineer` | 给下一件的工件编号（3.15） |
| `POST /api/v1/stations/{id}/trigger` | `engineer` | 给一次拍照信号（3.27） |
| `GET /api/v1/integration` | `viewer` | OPC UA、MES 和 PLC 对接的状态（3.16） |
| `GET`、`PUT /api/v1/integration/config` | `admin` | 读、替换对接设置 |
| `POST /api/v1/integration/mes/test` | `admin` | 给 MES 发一条测试消息 |
| `POST /api/v1/integration/mes/certificate` | `admin` | 看 MES 用的是哪张证书 |
| `GET`、`POST /api/v1/integration/opcua/certificate` | `admin` | OPC UA 服务器的证书，重新生成 |
| `GET`、`POST /api/v1/integration/opcua/clients` | `admin` | 信任的和被拒绝的 OPC UA 客户端，信任一个 |
| `DELETE /api/v1/integration/opcua/clients/{sha256}` | `admin` | 不再信任一个 OPC UA 客户端 |
| `POST /api/v1/uploads`、`DELETE /api/v1/uploads/{编号}` | `engineer` | 上传大文件、丢掉（3.17） |
| `GET`、`POST /api/v1/models` | `viewer`、`engineer` | 列出、导入模型（3.18） |
| `GET`、`DELETE /api/v1/models/{名}` | `viewer`、`engineer` | 一个模型的详情、删除 |
| `GET /api/v1/models/{名}/files/{文件}` | `engineer` | 下载模型的文件 |
| `GET /api/v1/fonts` | `viewer` | 列出字模文件（3.28） |
| `GET`、`PUT`、`DELETE /api/v1/fonts/{名}` | `viewer`、`engineer`、`engineer` | 读、存、删除一个字模文件 |
| `GET /api/v1/python` | `viewer` | Python 算子：能不能用，有哪些，装了哪些包（3.32） |
| `GET`、`PUT`、`DELETE /api/v1/python/operators/{名}` | `engineer`、`admin`、`admin` | 读、存、删除一个脚本 |
| `GET /api/v1/python/operators/{名}/log` | `engineer` | 脚本打印的东西和报错 |
| `POST /api/v1/python/packages`、`DELETE /api/v1/python/packages/{包名}` | `admin` | 装、删脚本用的包 |
| `GET /api/v1/training` | `viewer` | 训练环境（3.19） |
| `POST`、`DELETE /api/v1/training/env` | `admin` | 装（更新）、删除训练环境 |
| `GET`、`POST /api/v1/training/datasets` | `engineer` | 列出、新建数据集（3.20） |
| `GET`、`DELETE /api/v1/training/datasets/{名}` | `engineer` | 一个数据集的检查结果、删除 |
| `GET`、`PUT /api/v1/training/datasets/{名}/files` | `engineer` | 读一张图，往数据集里放一个文件 |
| `GET /api/v1/training/datasets/{名}/images` | `engineer` | 有哪些图、标了没有，有哪些类别（3.23） |
| `GET`、`PUT`、`DELETE /api/v1/training/datasets/{名}/labels` | `engineer` | 一张图的标注：读、存、改回没标 |
| `PUT /api/v1/training/datasets/{名}/classes` | `engineer` | 改类别 |
| `GET`、`POST`、`DELETE /api/v1/training/assistant` | `engineer` | 标注助手的状态、起、停（3.24） |
| `POST /api/v1/training/assistant/prepare`、`.../segment`、`.../find` | `engineer` | 先算好一张图、点出一个轮廓、找相同的 |
| `GET /api/v1/training/weights`、`DELETE /api/v1/training/weights/{id}` | `engineer` | 能用的公开权重、删掉下好的（3.21） |
| `GET`、`POST /api/v1/training/jobs` | `viewer`、`engineer` | 列出、开始训练任务（3.22） |
| `GET`、`DELETE /api/v1/training/jobs/{n}` | `viewer`、`engineer` | 任务的进度和结果、取消 |
| `GET /api/v1/training/jobs/{n}/log`、`POST /api/v1/training/jobs/{n}/stop` | `engineer` | 任务的日志、提前结束训练 |
| `GET`、`PUT /api/v1/acceleration` | `viewer`、`admin` | 显卡加速的状态、打开和关掉（3.25） |
| `POST`、`DELETE /api/v1/acceleration/runtime` | `admin` | 装、删显卡加速用的运行库 |
| `GET`、`POST`、`DELETE /api/v1/acceleration/check` | `viewer`、`engineer`、`engineer` | 显卡检查的进度和结果、开始、取消 |
| `GET`、`PUT /api/v1/https` | `viewer`、`admin` | 网页和接口的加密：状态和证书、改设置（3.29） |
| `POST /api/v1/https/certificate` | `admin` | 生成或者导入证书 |
| `GET /api/v1/audit` | `engineer` | 审计日志（第 2 节） |
| `GET /api/v1/events` | `viewer` | WebSocket（第 4 节） |

### 3.1 服务信息 `GET /api/v1/info`

```json
{
  "service": "oi_station",
  "service_version": "0.1.0",
  "api_version": 1,
  "plugin_abi_version": 5,
  "started_at": "2026-12-10T08:00:00.000+08:00",
  "station_file_name": "一号线",
  "login_required": false
}
```

- `service_version`：OpenInspect 的版本（根 `CMakeLists.txt` 的 `project(... VERSION ...)`）。
- `plugin_abi_version`：`OI_PLUGIN_ABI_VERSION`。
- `station_file_name`：工位文件的 `name`，没写时为空字符串。
- `login_required`：这个连接要先登录才能看别的资源时为 `true`（别的电脑来的、没带有效令牌）。
- 没登录也能看，所以不放路径之类的信息。

### 3.2 注册表 `GET /api/v1/registry`

```json
{
  "operators": [
    {
      "name": "measure.caliper",
      "label": "卡尺测量",
      "version": "0.1.0",
      "license": "Apache-2.0",
      "summary": "Subpixel 1D caliper edge/pair measurement in image coordinates; ...",
      "side_effects": false,
      "inputs": [{"name": "image", "type": "Image", "label": "图像"}],
      "outputs": [
        {"name": "measurements", "type": "std::vector<Measurement>", "label": "测量值"},
        {"name": "edges", "type": "std::vector<Pose2D>", "label": "边缘点"}
      ],
      "params": [
        {"name": "length", "label": "长度", "description": "Caliper length along search direction (px)", "type": "double", "default": 100.0, "min": 3.0, "max": 100000.0, "unit": "px", "choices": [], "advanced": false, "needs_stop": false},
        {"name": "polarity", "label": "极性", "description": "Edge polarity along search direction: dark_to_light, light_to_dark, any", "type": "std::string", "default": "any", "unit": "", "choices": [{"value": "dark_to_light", "label": "暗到亮"}, {"value": "light_to_dark", "label": "亮到暗"}, {"value": "any", "label": "都可以"}], "advanced": false, "needs_stop": false},
        {"name": "sigma", "label": "平滑", "description": "1D Gaussian smoothing sigma along search direction (px)", "type": "double", "default": 1.5, "min": 0.3, "max": 20.0, "unit": "px", "choices": [], "advanced": true, "needs_stop": false}
      ]
    }
  ],
  "backends": [
    {"name": "infer.onnxruntime", "version": "1.32.0", "license": "MIT AND Apache-2.0", "summary": "ONNX Runtime CPU", "priority": 100, "available": true}
  ],
  "camera_drivers": [
    {"name": "acquire.aravis", "version": "0.8.35", "license": "Apache-2.0 AND LGPL-2.0-or-later", "summary": "GigE Vision and USB3 Vision cameras via Aravis", "available": true}
  ]
}
```

- 字段对应 `OperatorInfo`、`BackendInfo`、`CameraDriverInfo`，每个数组按 `name` 排序。上面的版本号、许可证和
  中文名只是示例。
- 参数的 `type` 是默认值的类型，写法同端口：`bool`、`std::int64_t`、`double`、`std::string`。
- 数值参数声明了范围（`ParamDef` 的 `min < max`）才有 `min`、`max` 两个字段。
- `label`：界面上显示的名字（算子、端口、参数、可选值都有），插件没写时为空字符串，界面显示 `name`（可选值显示
  `value`）。`summary`、`description` 是英文，界面放在悬停提示里。
- `side_effects`：运行时会影响外部（写 PLC 等），试跑（3.11）时不运行这样的节点。
- 参数的 `unit`：显示在输入框后面的单位，没有时为空字符串。`choices`：字符串参数的可选值，没有时为空数组；
  不为空时 `type` 一定是 `std::string`，`default` 一定是其中一项的 `value`，流程里的值也只能是其中之一。
  `advanced`：不常改的参数，界面默认收起。这几项的含义见 ARCHITECTURE.md 的“算子信息里给界面用的部分”。
- 参数的 `needs_stop`：运行中不能改，要先停止运行（3.30）。`side_effects` 为 `true` 的算子，每个参数都是 `true`。
- `available`：推理后端、相机驱动在本机能不能用，和 `oi_cli` 列出来的一样。
- 名字以 `python.` 开头的是用户自己写的 Python 算子（3.32），服务不重启也会多、会少、会变，这时 WebSocket 推 `python_changed`（4.3），
  客户端重新取一次注册表。别的算子在服务运行时不变。

### 3.3 相机 `GET /api/v1/cameras`

```json
{
  "drivers": [
    {
      "name": "acquire.aravis",
      "available": true,
      "error": null,
      "cameras": [
        {"id": "Basler-acA2440-20gm-24012345", "vendor": "Basler", "model": "acA2440-20gm", "serial": "24012345", "transport": "gige", "address": "192.168.1.20", "problem": null},
        {"id": "Hikrobot-MV-CS050-10UC-00D12345678", "vendor": "Hikrobot", "model": "MV-CS050-10UC", "serial": "00D12345678", "transport": "usb3", "address": "", "problem": {"code": "FailedPrecondition", "message": "the camera has no WinUSB driver"}}
      ]
    }
  ]
}
```

- 字段对应 `CameraDeviceInfo`。每次调用都用一个新的驱动实例重新查找（`enumerate()`），可能要几秒；运行中也可以调。
- `transport`：`gige`（网口）、`usb3`、`cxp`（CoaXPress）、`cl`（Camera Link）、`clhs`（Camera Link HS）、`other`（别的或者不知道），模拟相机是
  `sim`。以后可能再加，不认识的当成 `other`。`address` 是网口相机的 IP，没有时为空字符串；厂商驱动（`acquire.gentl`）找到的相机总是空的。
- `problem`：`null` 表示能用（本服务正开着的也是 `null`）。否则是 `{"code": ..., "message": ...}`，相机找到了但是现在打不开：
  `FailedPrecondition` 是系统里的驱动或权限不对（Windows 上 USB3 相机没装 WinUSB 驱动），`Unavailable` 是被别的程序占着，其它的看 `message`。
- 驱动不可用时 `available` 为 `false`、`cameras` 为空。`acquire.gentl` 不可用是没有装相机厂商的 GenTL 驱动，只用直连的相机时不用管。
- 查找出错时 `error` 为 `{"code": ..., "message": ...}`，`cameras` 里是出错前后已经找到的，照样能用（例如几个厂商的驱动里坏了一个）。
- 同一台相机可能同时被 `acquire.aravis`（直连）和 `acquire.gentl`（经过厂商驱动）找到，各列一次，`id` 通常一样。

### 3.4 工位文件

`GET /api/v1/station-file`（`viewer`），返回头带 `ETag: "9f2c41d07a1e3b58"`：

```json
{
  "path": "D:/OpenInspect/line1/station.json",
  "revision": "9f2c41d07a1e3b58",
  "content": {"format": "openinspect.station", "version": 1, "name": "一号线", "stations": [{"id": "top", "flow": "flows/top.json", "cameras": [{"driver": "acquire.aravis", "id": "192.168.1.20"}]}]},
  "text": null,
  "problem": null
}
```

- `content`：文件内容，键的顺序和文件里一样，格式见 ARCHITECTURE.md 的“工位文件（格式版本 1、2）”。
- 文件不是合法的 JSON 时 `content` 为 `null`，`text` 是文件的原文，界面可以给人看、让人改。
- `problem`：`parseStationFile` 检查不通过时为 `{"code": ..., "message": ...}`。工位文件有错时服务照样启动，
  只是开始不了运行，这样才能在界面上把它改好。
- `revision`：文件内容的版本号，内容变了它就变。客户端只拿来比较和回传，不要解析它。

`PUT /api/v1/station-file`（`engineer`，要先锁定工位文件，见 3.7），请求头带 `If-Match: "9f2c41d07a1e3b58"`：

```json
{"content": {"format": "openinspect.station", "version": 1, "name": "一号线", "stations": ["..."]}}
```

返回 200，返回头带新的 `ETag`：

```json
{"revision": "0b7e5a2c9d4f1e63", "backup": "backups/20261210_130500_123_station.json"}
```

服务按顺序检查和执行：

1. 正在运行（包括正在开始、正在停止）：409，`reason` 为 `running`。版本 1 要先停止运行；只改流程的参数不用停（3.30）。
2. 没有锁定：409，`reason` 为 `lock_required`；锁在别人手里：409，`reason` 为 `locked`。
3. 没带 `If-Match`：428，`reason` 为 `revision_required`；和文件现在的 `revision` 不同（别人改过）：412，
   `reason` 为 `revision_mismatch`，要重新读一遍再改。
4. 用 `parseStationFile` 检查，不通过返回 400 `InvalidArgument`。错误信息里的行号和列号按服务把 `content`
   写成文件以后的文本算（UTF-8、LF、两个空格缩进、键的顺序和请求里一样）。
5. 把旧文件复制到数据目录的 `backups/<年月日>_<时分秒>_<毫秒>_station.json`（`backup` 是相对数据目录的路径），
   再写新文件：先写同目录的临时文件再改名替换，写到一半断电不会只剩半个文件。
6. 写审计日志，WebSocket 推 `config_changed`。新的工位文件下次开始运行时生效。

### 3.5 工位的流程

`GET /api/v1/stations/top/flow`（`viewer`），返回头带 `ETag`：

```json
{
  "station": "top",
  "path": "D:/OpenInspect/line1/flows/top.json",
  "shared_with": ["side"],
  "revision": "5d1e0c7b2a9f4e83",
  "content": {"format": "openinspect.flow", "version": 1, "inputs": [{"name": "image", "type": "Image"}], "nodes": ["..."], "outputs": ["locate.pose"]},
  "text": null
}
```

- 流程文件的路径按工位文件解析。`shared_with`：还有哪些工位用同一个流程文件（按解析后的绝对路径比较）。
  替换这个流程会同时改掉它们的。
- `content`、`text`、`revision` 同工位文件。读的时候不加载流程，所以没有 `problem`。
- 工位文件有错、找不到工位用哪个流程时返回 409，`reason` 为 `station_file_invalid`，先把工位文件改好（3.4）。
- 流程文件不存在时返回 404，`reason` 为 `file_not_found`，正文在 `error` 之外再带 `path` 和 `shared_with`，
  界面可以提示新建（见下面的新建流程文件）：

```json
{"error": {"code": "NotFound", "reason": "file_not_found", "message": "flow file not found: D:/OpenInspect/line1/flows/new.json"}, "path": "D:/OpenInspect/line1/flows/new.json", "shared_with": []}
```

`PUT /api/v1/stations/top/flow`（`engineer`，要先锁定这个流程，见 3.7），请求头带 `If-Match`，
正文 `{"content": {...}}`。返回 200：

```json
{"revision": "1c9a7f3e5b2d4068", "backup": "backups/20261210_131000_456_flow_top.json", "shared_with": ["side"]}
```

检查和执行的顺序同工位文件，只是第 4 步换成：

- 用 `Flow::fromJson` 加载一遍（相对路径参数按流程文件所在的目录解析），不通过时返回它的错误码（多为 400
  `InvalidArgument`；算子不在注册表里是 404 `NotFound`），`message` 带节点 ID。加载会创建算子实例并调用
  `init()`，带模型的流程要加载模型，可能要几秒。
- 再检查流程的输入和这个工位（以及 `shared_with` 里的工位）的相机一对一对得上、类型都是 `Image`，
  对不上返回 400，`reason` 为 `inputs_mismatch`。

加载不通过、而且错误能对应到某个节点时（算子不存在、参数不对、输入没连上、`init()` 失败等），`error` 里多一个
`node` 字段，是那个节点的 ID，界面拿它标出节点：

```json
{"error": {"code": "InvalidArgument", "message": "line 12, column 30: node \"gauge\" parameter \"sigma\" must be between 0.3 and 20", "node": "gauge"}}
```

新建流程文件：文件不存在时，`PUT` 带 `If-None-Match: *`，不带 `If-Match`。检查和执行的顺序同上，只是：

- 第 3 步：文件已经在了（比如别人刚建好）返回 412，`reason` 为 `file_exists`，要重新读一遍。`If-Match` 和
  `If-None-Match` 都没带，照旧返回 428 `revision_required`；带了 `If-Match` 而文件不在，返回 404 `file_not_found`。
- 第 5 步：没有旧文件，不写备份，返回的 `backup` 为 `null`；流程文件所在的目录不在时一起建。
- 审计日志的 `action` 为 `flow.create`。

### 3.6 运行

`GET /api/v1/run`（`viewer`）：

```json
{
  "state": "running",
  "started_at": "2026-12-10T08:00:05.120+08:00",
  "started_by": "zhang",
  "last_error": null,
  "stations": [
    {
      "id": "top",
      "state": "running",
      "camera_message": "",
      "next_part_id": null,
      "trigger": "camera",
      "trigger_ready": null,
      "backends": [{"node": "detect", "backend": "infer.openvino"}],
      "flow_revision": "5d1e0c7b2a9f4e83",
      "total": {
        "elapsed_sec": 3600.0,
        "cycles": 36012, "pass_count": 35890, "fail_count": 110, "none_count": 0, "error_count": 12,
        "dropped_frames": 3, "reconnect_count": 1, "camera_error_count": 0, "missed_triggers": 0, "timing_count": 36000,
        "flow_ms": {"mean": 35.1, "p50": 34.0, "p95": 41.2, "max": 80.3},
        "latency_ms": {"mean": 48.0, "p50": 46.5, "p95": 55.9, "max": 120.4},
        "rate_per_sec": 10.0,
        "saved_images": 122, "save_dropped": 0
      }
    }
  ]
}
```

- `state`：`stopped`、`starting`（正在加载流程、打开相机）、`running`、`stopping`。
- `stations` 按正在运行（或上次运行）的工位列出；还没运行过时按磁盘上的工位文件列出，统计全为 0。
- `last_error`：最近一次开始失败的原因 `{"code": ..., "message": ..., "time": ...}`，开始成功后变回 `null`。
- 工位的 `state` 由相机事件得出：`waiting_camera`（启动时相机打不开，在等它上线，`kWaiting`）、`running`
  （`kConnected`）、`reconnecting`（运行中断开或重连设参失败，`kDisconnected`、`kReconnectError`）；
  没在运行时为 `stopped`。`camera_message` 是最近一次相机事件的原因，没有时为空字符串。
- 几台相机的工位：`state` 取最差的那台（有一台 `reconnecting` 就是 `reconnecting`，否则有一台 `waiting_camera` 就是
  `waiting_camera`），`camera_message` 是第一台没连上的相机的原因，前面带相机的名字（`side: ...`）。另外多两个字段：

```json
{
  "cameras": [
    {"input": "top", "state": "running", "message": ""},
    {"input": "side", "state": "reconnecting", "message": "grab: camera not responding"}
  ],
  "pairing": {"window_ms": 50, "max_offset_ms": 12.4, "min_interval_ms": 480.2}
}
```

  - `cameras`：每台相机的状态，按工位文件里的顺序，`state`、`message` 的取值同工位的 `state`、`camera_message`。
  - `pairing`：接线触发时按到达时间凑图的情况，别的拍照方式为 `null`。`window_ms` 是工位文件的 `pair_window_ms`；`max_offset_ms` 是
    这次运行里凑成的件，几张图到达时间最多差多少；`min_interval_ms` 是同一台相机前后两帧最短隔多少；还没有时为 `null`。
    `min_interval_ms` 不到 `window_ms` 的两倍时，少一张图就可能把前后两件的图凑到一起，界面要提醒把 `pair_window_ms` 改小。
    停止以后保留，直到下次开始。
- `next_part_id`：最后写进来、还没用掉的工件编号（3.15），没有时为 `null`。
- `trigger`：什么时候拍，同工位文件里相机的 `trigger`：`camera`（相机自己出图或者接线触发）、`command`（等信号，3.27）。
- `trigger_ready`：`trigger` 为 `command` 时，现在能不能收信号：在运行、相机连着、上一件做完了。每件都会变，只是读的那一刻
  的情况。`trigger` 为 `camera` 时为 `null`。
- `backends`：流程里每个用深度学习模型的节点，这次运行实际用的推理后端（`auto` 已经换成选中的那个），`infer.tensorrt` 是在显卡上
  跑。没在运行时为空数组。
- `flow_revision`：正在跑的流程的版本号，同 3.5 的 `revision`。和流程文件现在的不一样，说明开始运行以后文件被别的程序改过，
  那些改动要停止再开始才生效。没在运行时为 `null`。
- `total` 是 `StationStatsSnapshot` 的全程统计，字段名和 `apps/oi_cli/live_runner.h` 里的一样；`saved_images`、
  `save_dropped` 是存图线程存下和丢掉的张数（存图按工位文件的 `save_images`，同 `oi_cli live`）；`recorded`、
  `record_dropped` 是记录线程记下和丢掉的条数（3.13），记录库打不开时每件都算丢掉。`missed_triggers` 是没拍成的信号数
  （3.27），运行中被拒绝的也算；几台相机的工位，图没凑齐、没检测的件也算（4.3 的 `trigger_missed`），`dropped_frames` 是几台
  相机丢帧数的和。
  停止以后保留上次运行的统计，直到下次开始。

`POST /api/v1/run/start`（`engineer`），正文可以不带：

- 每次开始都重新读磁盘上的工位文件，为每个工位加载流程、创建驱动、打开相机、设参数，规则同 `oi_cli live`。
  请求一直等到这些做完才返回，带模型的流程可能要几秒到几十秒；期间 `state` 为 `starting`，WebSocket 推 `run_state`。
- 成功返回 200，正文同 `GET /api/v1/run`。相机打不开不算失败，那个工位进入 `waiting_camera`。
- 不是 `stopped` 时返回 409，`reason` 为 `running`。正在训练、转换或者装训练环境时也返回 409，`reason` 为
  `job_running`（3.22）。正在做显卡检查时返回 409，`reason` 为 `check_running`（3.25）。
- 工位文件、流程或设参数出错时返回那个错误码（多为 400 `InvalidArgument`），`message` 带工位 ID，同时记进
  `last_error`，状态回到 `stopped`。

`POST /api/v1/run/stop`（`engineer`）：

- 请求所有工位停止，等它们停下、存图队列写完再返回 200，正文同 `GET /api/v1/run`。
- 已经是 `stopped` 时直接返回 200；正在停止时等它停完再返回；正在开始时返回 409，`reason` 为 `starting`。
- 服务退出时也先这样停止运行。

### 3.7 锁

同一个文件同一时间只让一个人改。改工位文件或流程之前先锁定，保存要持有锁，改完解锁。

- 锁属于一次登录（一个令牌）：同一个人在两台电脑上登录，也算两个人。
- 锁 120 秒后自动失效，持有的客户端每 30 秒 `POST` 一次续期。退出登录、令牌过期或作废时它的锁一起解开。
- 锁的是文件：几个工位共用一个流程文件时，锁住其中一个工位的流程就锁住了这个文件，别的工位来锁就是 `locked`。
- 运行中也可以锁定、续期，界面可以先改着，保存要等停止运行（3.4 第 1 步）；只改参数的不用等（3.30）。
- 每次锁定有一个编号 `id`：续期不变；锁解开或过期以后再锁定（同一个令牌也一样）就是新的编号。编号是不透明的
  字符串，服务重启以后也不会和以前的重复。续期、解锁带上编号就只对这一把锁起作用：锁丢过（过期、被管理员解开）
  以后，续期不会悄悄拿到一把新锁，解锁也不会解开别人后来锁上的。

`POST /api/v1/stations/top/flow/lock`：锁定，或者续期自己现在的锁，返回 200：

```json
{"lock": {"id": "5f1c0a9e3b7d4c2a8e6f0b1d9c3a7e52", "target": "flow", "path": "D:/OpenInspect/line1/flows/top.json", "stations": ["top", "side"], "user": "zhang", "client": "192.168.1.50", "acquired_at": "2026-12-10T13:00:00.000+08:00", "expires_at": "2026-12-10T13:02:00.000+08:00"}}
```

`POST /api/v1/stations/top/flow/lock?id=<编号>`：只续期这一把，返回 200，同上。这一把已经不在了时不重新锁定，
也不续期现在的锁：现在有锁（不管是谁的）返回 409 `locked`（见下），没有锁返回 409，`reason` 为 `lock_lost`。
`id` 为空返回 400。

锁在别人手里时返回 409，`reason` 为 `locked`，正文在 `error` 之外再带一个 `lock` 字段，写着谁锁的：

```json
{"error": {"code": "FailedPrecondition", "reason": "locked", "message": "zhang 正在改这个流程"}, "lock": {"target": "flow", "user": "zhang", "...": "同上"}}
```

`DELETE /api/v1/stations/top/flow/lock?id=<编号>`：只解开这一把，返回 204。这一把已经不在了（过期了、解开了，
现在是别的锁或者没有锁）也返回 204，现在的锁不动。这一把在别人手里时返回 403，正文同 `locked` 带 `lock`；
管理员可以解开别人的这一把（写审计日志 `lock.break`），客户端要先让管理员看到是谁的锁、确认以后再发。
`id` 为空返回 400。

`DELETE /api/v1/stations/top/flow/lock`（不带 `id`）：解开自己的锁，返回 204；本来就没锁也返回 204。别人的锁
返回 403，管理员可以解开别人的锁（写审计日志 `lock.break`）。锁在这期间换过人时会解开别人后来锁上的，所以客户端
解自己的锁都带 `id`。

工位文件的锁是 `POST`、`DELETE /api/v1/station-file/lock`，规则一样，`target` 为 `station_file`，`stations`
为空数组。工位文件的锁和流程的锁互不影响。

`GET /api/v1/locks`（`viewer`）：`{"locks": [ ...同上的 lock 对象... ]}`。锁的变化通过 WebSocket 的 `lock` 消息推送。

### 3.8 帧

每个工位在内存里留着最近几帧（个数是启动参数，默认 4，任务 022），给界面放大看原图用，按检测序号 `seq` 取。
停止运行以后留着的帧还能取，直到下次开始。这几个资源里的工位 ID 按正在运行（或上次运行）的工位找。

`GET /api/v1/stations/top/frames`（`viewer`），从新到旧：

```json
{"frames": [{"seq": 36012, "frame_id": 88213, "time": "2026-12-10T09:00:05.320+08:00", "width": 2448, "height": 2048, "channels": 1, "depth": "u16"}]}
```

几台相机的工位，一个 `seq` 是一件，有几张图。每一项多一个 `images`，按工位文件里相机的顺序，外面的字段是主相机的：

```json
{"seq": 512, "frame_id": 88213, "time": "2026-12-25T09:00:05.320+08:00", "width": 2448, "height": 2048, "channels": 1, "depth": "u8", "images": [
  {"input": "top", "frame_id": 88213, "offset_ms": 0.0, "width": 2448, "height": 2048, "channels": 1, "depth": "u8"},
  {"input": "side", "frame_id": 4107, "offset_ms": 12.4, "width": 1280, "height": 1024, "channels": 3, "depth": "u8"}
]}
```

- `offset_ms`：这张图比这一件最早到的那张晚到多少毫秒。

取图的两个资源都可以带 `input=side`，取这台相机的图；不带时取主相机的。这一件没有这台相机的图时返回 404，`reason` 为 `input_not_found`。

`GET /api/v1/stations/top/frames/36012/image?max_side=1024`（`viewer`）：

- 返回二进制（`Content-Type: application/octet-stream`），格式见第 5 节，`type` 为 `image`：整张图缩小到长边
  不超过 `max_side`（16~4096，默认 1024），换成 8 位，规则同预览图。
- 这一帧已经不在了：404，`reason` 为 `frame_gone`。

`GET /api/v1/stations/top/frames/36012/region?x=1200&y=980&w=64&h=64`（`viewer`）：

- 返回二进制，`type` 为 `region`：原图从 (x, y) 起宽 w、高 h 的一块，**不缩小、不换位深**，16 位图就给 16 位。
- 超出原图的部分裁掉，头里的 `x`、`y`、`width`、`height` 是裁剪以后的；完全在图外返回 400，`reason` 为 `out_of_image`。
- `w`、`h` 至少 1，`w × h` 最多 1048576（1024 × 1024），否则返回 400。

### 3.9 界面的静态文件

- 不在 `/api/` 下的 `GET` 请求，按路径返回界面目录（启动参数，任务 022）里的文件，不用登录。
- 文件不存在、而且路径最后一段没有扩展名时返回 `index.html`，给单页应用自己的路由用；有扩展名的返回 404。
- 路径不能用 `..` 跳出界面目录。没指定界面目录时这些路径都返回 404。

### 3.10 每个请求都做的检查

- `Host` 头只接受 IP 地址（IPv4，或者方括号里的 IPv6）、`localhost`，以及启动参数另外允许的主机名（比如工控机
  的计算机名），端口不管。别的名字返回 403，`reason` 为 `host_not_allowed`。这是为了挡住 DNS 重绑定：恶意网页
  把自己的域名解析到 127.0.0.1，借浏览器读本机的服务。
- WebSocket 握手带了 `Origin` 头时，它的协议、主机和端口要和这个连接、`Host` 头相同（同源），否则在握手前返回 403，
  `reason` 为 `origin_not_allowed`。不加密的连接上，协议是 `https` 的也收：前面可能有一台解密的代理。开发时界面跑在别的端口上，
  可以用启动参数另外允许（任务 022）。
- 写操作都要 `Authorization` 头里的令牌，别的网站没法让浏览器带上它，跨站请求伪造就挡住了。
- 设了别的电脑只能用加密连接时（3.29 的 `http` 为 `"redirect"`），别的电脑用 `http://` 打开网页转到 `https://`，接口和 WebSocket
  返回 403，`reason` 为 `https_required`。

### 3.11 试跑 `POST /api/v1/stations/{id}/flow/try`

工程师改流程时，用这个工位留着的一帧（3.8）或者一张样图（3.12）把流程跑一次，看每个节点的输出。试跑不改文件，
所以不用先锁定，也不写审计日志。

请求（`engineer`）：

```json
{"content": {"format": "openinspect.flow", "version": 1, "inputs": [{"name": "image", "type": "Image"}], "nodes": ["..."]}, "image": {"frame": 36012}}
```

- `content`：要试的流程，可以是还没保存的；不带时跑磁盘上的流程文件。相对路径参数照样按流程文件所在的目录解析。
- `image`：`{"frame": <seq>}` 用这个工位留着的一帧，`{"sample": <编号>}` 用一张样图，`{"record": <编号>}` 用一条运行记录
  存下的原图（3.13），只能写其中一个。几台相机的工位见下面的“几台相机的工位怎么试跑”。
- `reload`：可选，为 `true` 时不用留着的流程，重新加载（见下）。

服务按顺序检查和执行：

1. 正在运行（包括正在开始、正在停止）：409，`reason` 为 `running`。版本 1 只在停止运行时试跑，免得和产线抢 CPU、显卡。
2. 别人正在试跑：409，`reason` 为 `busy`。同一时间只跑一个。
3. 找流程和图：工位文件有错返回 409 `station_file_invalid`（同 3.5）；不带 `content` 而流程文件不存在返回 404
   `file_not_found`；这一帧已经不在了返回 404 `frame_gone`，样图不在了返回 404 `sample_not_found`，记录不在了返回 404
   `record_not_found`，记录没存图或者图已经删了返回 404 `image_gone`。
4. 加载流程，检查同 `PUT` 的第 4 步：加载不通过时返回加载的错误码，和 `PUT` 一样（多为 400，算子不存在是 404，
   能对应到节点的带 `node`），输入对不上返回 400 `inputs_mismatch`。
   `side_effects` 的节点，以及要用到它们输出的节点，先从流程里去掉，不加载、不运行。
5. 把图放进流程的输入，跑一次，返回 200：

```json
{
  "image": {"frame": 36012, "width": 2448, "height": 2048, "channels": 1, "depth": "u16"},
  "reused": false,
  "load_ms": 812.4,
  "total_ms": 35.1,
  "error": {"code": "NotFound", "message": "node \"gauge\" (measure.caliper_fixtured): no edge found", "node": "gauge"},
  "nodes": [
    {"id": "locate", "op": "locate.shape_match", "state": "ok", "elapsed_ms": 30.2, "error": null, "outputs": {"poses": {"type": "std::vector<Pose2D>", "value": ["..."]}}},
    {"id": "gauge", "op": "measure.caliper_fixtured", "state": "error", "elapsed_ms": 4.9, "error": {"code": "NotFound", "message": "no edge found"}, "outputs": {}},
    {"id": "width", "op": "measure.distance_point_line", "state": "not_run", "elapsed_ms": null, "error": null, "outputs": {}},
    {"id": "plc", "op": "io.modbus_tcp", "state": "skipped", "elapsed_ms": null, "error": null, "outputs": {}}
  ]
}
```

- `image`：同请求里的 `frame`、`sample` 或 `record`，加上图的尺寸、通道数和位深。
- `nodes` 按流程里 `nodes` 的顺序列出每个节点。`state`：`ok` 跑完了；`error` 这个节点出错；`not_run` 前面有节点
  出错，没跑到；`skipped` 试跑时不运行（`side_effects`，或者要用到它们的输出）。
- `outputs`：这个节点的全部输出端口（不只是流程输出），键是端口名，写法见第 6 节；出错的节点给出它已经写出的。
- `error`：跑的时候出错（某个节点出错，或者跑之前检查输入不通过）时为 `{"code", "message", "node"}`，没有对应的
  节点时不写 `node`；没出错为 `null`。跑的时候出错照样返回 200。
- `elapsed_ms`、`total_ms` 同 `FlowRunReport`。`load_ms` 是这次加载流程用的毫秒数，用的是留着的流程时为 0。
- 服务留着最近一次试跑加载好的流程：下一次是同一个工位、内容也一样（按服务写成文本以后比较）时直接用，
  `reused` 为 `true`，带模型的流程不用再等几秒。流程用到的文件（模板图、模型）换过了，就带 `"reload": true`。
  开始运行时放掉留着的流程。
- 开始运行（3.6）要等正在跑的试跑跑完。
- 全部节点都跳过时什么都不跑，照样返回 200。

几台相机的工位怎么试跑：

- `image` 写 `{"frame": <seq>}` 或 `{"record": <编号>}` 时，用这一件的全部图，按相机的名字放进流程的输入。
- 样图写 `{"samples": {"top": 3, "side": 4}}`，每台相机各一张，几台相机可以用同一张；不能写 `sample`。
- 图和工位现在的相机对不上（样图少一台、多一台，或者这一件拍了以后加过、改过相机）时返回 400，`reason` 为 `images_mismatch`。
- 返回的 `image` 里多一个 `images`：每台相机一张，按工位文件里相机的顺序，`{"input": "side", "width": 1280, "height": 1024, "channels": 3, "depth": "u8"}`，
  用样图时再带 `sample`；外面的尺寸是主相机的。
- `nodes` 里每个节点多一个 `input`：它的输出画在哪台相机的图上，算法同第 6 节流程输出的 `input`。

### 3.12 样图 `/api/v1/samples`

工程师把自己电脑上的图片传给服务，在上面试跑（3.11）。样图只放在内存里：最多 16 张，像素加起来最多 1 GiB，
超了丢掉最早传的；服务重启就没了。上传、删除不改文件，不写审计日志。

`POST /api/v1/samples?name=零件_0012.png`（`engineer`）：

- 正文就是图片文件，`Content-Type: application/octet-stream`，最大 64 MiB（超过返回 413）。按文件内容认格式：带
  OpenCV 编译时认 PNG、JPEG、BMP、PGM、PPM，不带时只认 PGM、PPM。16 位的 PNG、PGM 保留 16 位；彩色图转成
  B、G、R 三通道，PNG 的透明通道丢掉。
- 认不出来或者文件坏了：400，`reason` 为 `bad_image`；解出来的像素超过 256 MiB：400，`reason` 为 `image_too_large`。
- `name`：可选，给人看的名字（一般是文件名，URL 编码的 UTF-8），最长 255 字节。
- 返回 200：

```json
{"sample": {"id": 3, "name": "零件_0012.png", "width": 2448, "height": 2048, "channels": 1, "depth": "u8", "uploaded_by": "zhang", "time": "2026-12-10T14:00:00.000+08:00"}}
```

`GET /api/v1/samples`（`viewer`）：从新到旧，`{"samples": [ ...同上的 sample 对象... ]}`。编号从 1 开始递增，
服务重启后重新从 1 开始。

`GET /api/v1/samples/3/image?max_side=1024`、`GET /api/v1/samples/3/region?x=1200&y=980&w=64&h=64`（`viewer`）：
同 3.8 的帧，只是二进制头里没有 `station`、`seq`、`frame_id`，换成 `"sample": 3`（第 5 节）。样图不在了返回 404，
`reason` 为 `sample_not_found`。

`DELETE /api/v1/samples/3`（`engineer`）：返回 204；本来就不在也返回 204。

### 3.13 运行记录 `/api/v1/records`

服务把运行中每一件的结果记进数据目录里的数据库（`<数据目录>/records/records.db`，任务 026），存了原图的（工位文件的
`save_images`）连同图片文件一起对应起来。记录和图按工位文件的 `records` 设置保留，超了从最旧的删（ARCHITECTURE.md
的“工位文件”）。试跑（3.11）和批量重跑（3.14）不记。

记录库打不开（坏库改名后另建也失败，比如磁盘满了、没有写权限）时，检测照常运行，这一节的接口和批量重跑返回 503，
`reason` 为 `records_unavailable`。

记录对象：

```json
{"id": 1024, "time": "2026-12-10T09:00:05.320+08:00", "station": "top", "seq": 36012, "frame_id": 88213, "part_id": "SN20261210-0815", "outcome": "fail", "error": null, "flow_ms": 35.2, "latency_ms": 48.1, "image": {"width": 2448, "height": 2048, "channels": 1, "depth": "u16"}}
```

- `id`：记录编号，从 1 开始递增，服务重启以后接着编，删掉的编号不再用。数据库坏了另建新库时从 1 重新开始。
- `time`、`station`、`seq`、`frame_id`、`part_id`、`outcome`、`error`、`flow_ms`、`latency_ms`：同 WebSocket 的 `cycle`
  消息（4.3）。加这个功能以前的记录，`part_id` 为 `null`。
- `image`：存下的原图的尺寸、通道数和位深；没存图，或者服务已经删掉了这张图（按 `records` 的保留设置，或者按
  `save_images` 的 `max_files`），为 `null`。图片文件在服务外面被删了时这里照样有，取图返回 404 `image_gone`。
- `images`：几台相机的工位才有，同 3.8 的 `images`，`image` 为 `null` 时它也是 `null`。一件的几张图一起存、一起删，不会只有一部分。

`GET /api/v1/records?station=top&outcome=fail&outcome=error&from=<时间>&to=<时间>&before=<编号>&limit=100`（`viewer`）：

- 从新到旧给出符合条件的记录，最多 `limit` 条（1~1000，默认 100），不带流程输出。`more` 为 `true` 表示后面还有，
  拿最后一条的 `id` 当 `before` 接着取。
- `station`、`outcome` 可以写几次，满足其中一个就算；不写就不限。`outcome` 取值同 `cycle` 消息。
- `part_id`：只给工件编号和它完全相同的（区分大小写），只能写一次。
- `from`、`to`：带时区的 RFC 3339 时间，包括 `from`、不包括 `to`。`before`：只给编号比它小的。
- 参数不对返回 400。

```json
{"records": [{"id": 1024, "...": "同上"}], "more": true}
```

`GET /api/v1/records/1024`（`viewer`）：`{"record": { ...同上... , "outputs": { ... }}}`，`outputs` 同 `cycle` 消息。
记录已经删了返回 404，`reason` 为 `record_not_found`。

`GET /api/v1/records/1024/image?max_side=1024`、`GET /api/v1/records/1024/region?x=1200&y=980&w=64&h=64`（`viewer`）：
同 3.8 的帧（几台相机的工位同样可以带 `input`），二进制头里另带 `"record": 1024`（第 5 节）。记录已经删了返回 404 `record_not_found`；没存图、图已经删了
或者图片文件不在了返回 404 `image_gone`。

### 3.14 批量重跑 `/api/v1/stations/{id}/flow/replay`

工程师改了流程以后，用这个工位一批记录的原图把流程重跑一遍，看哪些件的判定变了。和试跑（3.11）一样：不改文件，
不写审计日志，停止运行时才能跑，带 `side_effects` 的节点和要用到它们输出的节点不跑。试跑和批量重跑同一时间只跑一个，
一个在跑时另一个返回 409 `busy`。

`POST /api/v1/stations/top/flow/replay`（`engineer`）：

```json
{"content": {"...": "同 3.11"}, "records": {"outcome": ["fail", "error"], "from": "2026-12-10T00:00:00.000+08:00", "limit": 500}}
```

- `content`、`reload`：同 3.11。不带 `content` 时跑磁盘上的流程文件。和试跑共用留着的流程：先试跑一件再重跑一批，
  内容没变就不用再加载。
- `records`：必填，重跑哪些记录，二选一：
  - `{"ids": [1024, 1031]}`：最多 1000 个，都得是这个工位的记录，不是的返回 400，`reason` 为 `station_mismatch`。
  - 按条件：`outcome`（数组）、`from`、`to`、`limit`，意思同上面列记录的参数，只取这个工位的记录，从新到旧最多 `limit`
    件（1~1000，默认 1000）。
- 没存图（或者图已经删了）的记录跳过，计入 `skipped`；几台相机的工位，拍了以后加过、改过相机，图和现在的相机对不上的也跳过。一件都没选到、或者全都跳过时照样返回 202，`state` 直接是 `done`。
- 检查同 3.11 的第 1~4 步：运行中 409 `running`，正在试跑或重跑 409 `busy`，工位文件有错 409 `station_file_invalid`，
  加载出错同 `PUT`。都通过以后返回 202，服务在后台一件一件地跑：

```json
{"replay": {"id": 7, "station": "top", "state": "running", "total": 120, "done": 0, "skipped": 3, "changed": 0, "errors": 0, "started_at": "2026-12-10T14:05:00.000+08:00", "finished_at": null, "error": null}}
```

- `id`：重跑编号，从 1 开始递增，服务重启后重新从 1 开始。
- `state`：`running` 正在跑；`done` 跑完了；`cancelled` 取消了（见下）；`failed` 跑不下去了（比如数据库读不出来），
  `error` 为 `{"code", "message"}`，平时为 `null`。
- `total`：要跑的件数（不含跳过的）；`done`：已经跑完的件数；`changed`：总判定和原来不一样的件数；`errors`：这次
  跑的时候流程出错的件数。
- 开始运行（3.6）时取消正在跑的批量重跑：等正在跑的那一件跑完，`state` 变成 `cancelled`，跑到哪算哪，再开始运行。
- 进度通过 WebSocket 的 `replay` 消息推送（4.3）。

`GET /api/v1/stations/top/flow/replay/7`（`viewer`）：上面的对象再加 `results`：

```json
{"replay": {"id": 7, "...": "同上", "results": [{"record": 1024, "before": "fail", "after": "pass", "error": null}]}}
```

- `results`：跑完的件，按记录从新到旧。`before` 是记录里的总判定，`after` 是这次的；`error` 是这次跑出错的说明，
  同 `cycle` 消息的 `error`。要看某一件这次的详细输出，用试跑（3.11）带 `{"record": <编号>}` 跑这一件。
- 服务只留最近一次重跑：开始下一次或者服务重启以后，旧的返回 404，`reason` 为 `replay_not_found`。

`DELETE /api/v1/stations/top/flow/replay/7`（`engineer`）：取消。正在跑的那一件跑完就停，`state` 变成 `cancelled`，
返回 204；已经跑完、取消过的也返回 204。

### 3.15 工件编号 `PUT /api/v1/stations/{id}/part`

工件编号有两个来源：

- 外面给：PLC、上位机或者扫码的程序在拍照前写进来，写成功了再触发拍照。OPC UA 也能写（`docs/io-opcua.md`），两边写的是
  同一个。
- 从图上读：流程 JSON 写了 `part_id_from` 时，流程跑完以后取那个输出的文字（读码、OCR）。有几行时取第一个不是空的行，去掉
  两头的空白；没读到，或者不符合下面 `part_id` 的要求时，这一件没有编号。

外面给了的用外面的，没给才用图上读的。

请求（`engineer`）和返回：

```json
{"part_id": "SN20261210-0815"}
```

```json
{"station": "top", "part_id": "SN20261210-0815"}
```

- `part_id`：1~128 字节的 UTF-8，不能有控制字符，不合要求返回 400。写 `null` 或空字符串表示清掉，返回里为 `null`。
- 每个编号只用一次，跟着这一件进 `cycle` 消息、运行记录、MES 和 OPC UA。没有新编号的件，`part_id` 为 `null`，不会沿用
  上一件的。
- 按时间对应：一帧用的是它到达之前最后写进来的编号，更早写的、没用上的作废。所以检测比拍照慢、几帧排着队时不会配错，
  丢了一帧也不会影响后面的。等信号拍照的工位（3.27）按**收到信号的时间**对应，不按帧到达的时间：给完信号就可以写下一件的编号。
  几台相机的工位按这一件最早到的那张图算。
- 开始运行时（状态变成 `starting`）清空所有工位的编号，变成 `starting` 以后写的留着。编号只在内存里，服务重启就没了。
- `GET /api/v1/run` 的 `next_part_id` 只管外面给的编号。
- 不用锁定，不写审计日志。

### 3.16 对接 `/api/v1/integration`

OPC UA 服务器、MES 推送和从 PLC 收拍照信号由数据目录的 `integration.json` 打开，写法见 `docs/io-opcua.md`、`docs/io-mes-http.md` 和
`docs/io-plc-trigger.md`。服务启动时读一次；用下面的 `PUT` 改马上生效，直接改文件要重启服务。

`GET /api/v1/integration`（`viewer`），现在的状态：

```json
{
  "config_error": null,
  "opcua": {"endpoint": "opc.tcp://0.0.0.0:4840", "sessions": 2, "error": null, "security": "optional", "rejected_clients": 1},
  "mes": {
    "url": "http://192.168.1.50:8080/api/inspection",
    "state": "retrying",
    "pending": 37,
    "sent": 35975,
    "rejected": 2,
    "last_sent_at": "2026-12-10T09:00:04.900+08:00",
    "last_error": {"time": "2026-12-10T09:00:06.120+08:00", "record": 1024, "message": "HTTP 503"}
  },
  "plc": {
    "address": "192.168.1.10:502",
    "connected": true,
    "error": null,
    "stations": [
      {"station": "top", "number": 1287, "captured": 1287, "done": 1286, "result": 1, "time": "2026-12-10T09:00:06.020+08:00"}
    ]
  }
}
```

- `config_error`：`integration.json` 读不了或格式不对时的原因，这时几样都不开；没有这个文件不算错，为 `null`。
- `opcua`、`mes`、`plc`：没写，或者 `enabled` 为 `false` 时为 `null`。
- `opcua.sessions`：现在连着的客户端数。`opcua.error`：没启动起来的原因（例如端口被占用），正常时为 `null`。
- `opcua.security`：同设置里的。`opcua.rejected_clients`：有几个客户端因为证书没被信任连不上，管理员看过要不要信任（见下面）。
- `mes.url`：只有协议、主机、端口和路径，不带用户名、密码和查询参数。请求头不给出来。
- `mes.state`：`idle`（全发完了）、`sending`（正在发）、`retrying`（上一次没发成，过一会儿重发）、
  `unavailable`（运行记录库打不开，发不了）。
- `mes.pending`：还没处理的记录条数，按编号差算，是估计值。`sent`、`rejected`：服务启动以来 MES 收下的、不收的条数。
- `mes.last_error`：最近一次没发成或被拒收的原因，服务启动以来没有过时为 `null`；之后发成功了也留着，看 `state` 判断现在
  好不好。
- `plc`：用 Modbus TCP 从 PLC 收拍照信号（寄存器见 `docs/io-plc-trigger.md`）。`connected` 是现在连没连着，`error` 是没连上或者
  读写出错的原因，正常时为 `null`，一秒后自动重连。`stations` 按设置里的顺序，每个工位现在的寄存器：`number` 是从 PLC 读到的
  触发号，`captured`、`done`、`result` 是写给 PLC 的“拍完的触发号”“做完的触发号”和结果（数字的意思同 `docs/io-plc-trigger.md`），
  `time` 是最近一次读到新触发号的时间。还没读到过时 `number`、`time` 为 `null`。
- 改设置会重启改到的那一样，`sessions`、`sent`、`rejected`、`last_sent_at`、`last_error` 从头算起。

`GET /api/v1/integration/config`（`admin`），返回头带 `ETag`：

```json
{
  "path": "C:/ProgramData/OpenInspect/data/integration.json",
  "revision": "4e0b7c19d2a65f38",
  "content": {
    "format": "openinspect.integration",
    "version": 1,
    "device": "AOI-01",
    "opcua": {"enabled": true, "listen": "0.0.0.0", "port": 4840, "anonymous": "read"},
    "mes": {"enabled": false, "url": "http://192.168.1.50:8080/api/inspection", "headers": {"Authorization": null}},
    "plc": {"enabled": true, "host": "192.168.1.10", "port": 502, "command_address": 200, "status_address": 210, "stations": ["top"]}
  },
  "problem": null
}
```

- `content`：文件的内容，**请求头的值都换成 `null`**，不给出来。`mes.url` 原样给出来，所以口令要放在请求头里，不要放在地址里。
- 还没有这个文件时 `revision`、`content` 为 `null`，不带 `ETag`。
- `problem`：文件读不了或者格式不对时为 `{"code": ..., "message": ...}`，这时 `content` 为 `null`：不知道口令写在哪，所以不给原文。

加密的设置（要带加密的版本，3.29 的 `supported` 为 `true`；不带的版本写了这几样按格式不对处理）：

- `opcua.security`：`"none"`（默认，不加密）、`"optional"`（加密和不加密的客户端都能连）、`"required"`（只有加密的能连，不加密的
  只能查有哪些连法）。加密时用的安全策略是 `Basic256Sha256`、`Aes128_Sha256_RsaOaep`、`Aes256_Sha256_RsaPss`，每种都有“签名”和“签名并加密”。
  后两种取值下，客户端发来的密码总是加密的，不收明文密码。
- `opcua.trust_any_client`：默认 `false`，加密的客户端要管理员信任过它的证书才能连；`true` 时什么证书都收，只加密、不认是谁。
- `mes.url` 可以写 `https://`，端口默认 443。`mes.certificate`：MES 的证书，PEM 文本。没写或者为 `null` 时按这台电脑系统里信任的证书
  机构检查；写了就只认它：是网站自己的证书时要和 MES 用的一模一样，是证书机构的证书时 MES 的证书要由它签发、主机名对得上。
  没有“不检查证书”的选项。`mes.url` 是 `http://` 时不看这一项。

`PUT /api/v1/integration/config`（`admin`），请求头带 `If-Match`；还没有这个文件时带 `If-None-Match: *`。正文是整份设置：

```json
{"content": {"format": "openinspect.integration", "version": 1, "device": "AOI-01", "mes": {"url": "http://192.168.1.50:8080/api/inspection", "headers": {"Authorization": null, "X-Line": "3"}}}}
```

返回 200，返回头带新的 `ETag`；`backup` 是相对数据目录的路径，没有旧文件时为 `null`：

```json
{"revision": "b81d5f02c6e7943a", "backup": "backups/20261210_140000_123_integration.json"}
```

服务按顺序检查和执行，哪一步不通过，原来的文件和正在用的设置都不变：

1. `If-Match`、`If-None-Match` 的检查和返回的错误同流程文件（3.5）。不用锁定，正在运行时也能改。
2. 请求头的值为 `null` 表示沿用文件里同名（大小写也一样）请求头的值；文件里没有时返回 400，`reason` 为
   `header_value_missing`。
3. 检查格式，不通过返回 400 `InvalidArgument`，`message` 写明是哪个键，不带填的值。
4. 备份旧文件（同 3.4），写新文件。这两个文件只有系统、管理员和运行服务的账号能读写。
5. 写审计日志，按新设置重启改到的那一样（`device` 改了，OPC UA 和 MES 都重启），重启完 WebSocket 推 `config_changed`，再返回：
   - MES 正在发的那一条中断以后重发，从停下的地方接着发，不丢件。以前关掉过的，再打开时把中间的件补发出去；第一次打开从
     这时候以后的第一件开始。
   - OPC UA 的客户端要重新连，`Result/Sequence` 从 0 重新数。
   - 从 PLC 收信号的，断开再按新设置连上，这时 PLC 里已经有的触发号不拍。
   - 端口被占用、MES 或 PLC 连不上不算保存失败，看 `GET /api/v1/integration`。

`POST /api/v1/integration/mes/test`（`admin`）：按 `content` 里的 `mes` **真的发一条**测试消息，不保存，`enabled` 是什么都发，不影响
正在发的结果。正文同 `PUT`，不用带 `If-Match`。检查同上面第 2、3 步；没写 `mes` 也返回 400。消息的格式同真的结果（见
`docs/io-mes-http.md`），`record` 固定为 0，`station` 为 `"test"`，`part_id` 为 `"TEST"`，`outcome` 为 `"none"`。等到有结果才返回 200，
最多等 `timeout_ms`：

```json
{"outcome": "rejected", "elapsed_ms": 38, "message": "HTTP 422: unknown device"}
```

- `outcome`：`accepted`（MES 收下了）、`rejected`（MES 不收这一件，真的结果会跳过）、`failed`（连不上、超时、别的状态码、应答看不懂，
  真的结果会一直重发）。
- `message`：没收下的原因，请求头的值已经遮住；收下时为 `null`。
- 同一时间只发一条，上一条还没结果时返回 409，`reason` 为 `test_running`。
- 证书没通过检查算 `failed`，`message` 写明原因。

`POST /api/v1/integration/mes/certificate`（`admin`）：连上 MES 做一次 TLS 握手，看它用的证书，不发数据、不保存。给界面用：把指纹给
管理员看，和 MES 那边核对过再把 `pem` 填进 `mes.certificate`。

```json
{"url": "https://192.168.1.50:8443/api/inspection"}
```

返回 200：

```json
{"certificate": {"subject": "CN=mes.factory.local", "...": "同 3.29 的 certificate"}, "trusted_by_system": false, "problem": "self-signed certificate"}
```

- `trusted_by_system`：不填 `mes.certificate` 也能通过检查；`problem` 是通不过的原因，能通过时为 `null`。
- 地址不是 `https://` 返回 400；连不上、不是 TLS 返回 503，`reason` 为 `mes_unreachable`，`message` 写明原因。最多等 10 秒。

`GET /api/v1/integration/opcua/certificate`（`admin`）：OPC UA 服务器的证书，格式同 3.29 的 `certificate`，另有
`application_uri`。`security` 从来没有打开过时还没有证书，返回 404，`reason` 为 `no_certificate`。证书由服务自己生成（自签名，10 年），`names` 是
生成那时候这台电脑的名字和地址，和网页的证书是两张；改了设备名会自动重新生成，因为应用程序 URI 里有它。

`POST /api/v1/integration/opcua/certificate`（`admin`，没有正文）：重新生成，返回同 `GET`。换了 IP 地址、私钥可能泄露时用。OPC UA
服务器会重启，客户端那边要重新信任新的证书。

`GET /api/v1/integration/opcua/clients`（`admin`）：

```json
{
  "trusted": [
    {"certificate": {"subject": "CN=PLC_1", "...": "同 3.29 的 certificate"}, "application_uri": "urn:PLC_1:S7-1500", "time": "2026-12-20T10:00:00.000+08:00"}
  ],
  "rejected": [
    {"certificate": {"subject": "CN=UaExpert@PC-7", "...": "..."}, "application_uri": "urn:PC-7:UaExpert", "time": "2026-12-25T09:12:31.000+08:00"}
  ]
}
```

- `trusted`：信任的，`time` 是信任的时间，存在数据目录里。`rejected`：服务启动以来想连、没被信任的，`time` 是最近一次来连的时间；
  只记最近 20 个，信任以后或者重启后没有了。

`POST /api/v1/integration/opcua/clients`（`admin`）：信任一个，`{"sha256": "<rejected 里的>"}`，或者 `{"certificate": "<PEM 文本>"}` 先导进来。
返回 200，正文是这一个，格式同上面 `trusted` 里的一项。马上生效，不影响连着的客户端。证书看不懂返回 400，`reason` 为 `bad_certificate`；`rejected`
里没有这个 `sha256` 返回 404，`reason` 为 `client_not_found`；最多信任 200 个，满了返回 409。

`DELETE /api/v1/integration/opcua/clients/{sha256}`（`admin`）：不再信任，返回 204；没有返回 404，`reason` 为 `client_not_found`。OPC UA 服务器会
重启，把正连着的断开。

### 3.17 名字和上传

模型、数据集的名字就是磁盘上的目录名，字模文件（3.28）的名字是去掉 `.json` 的文件名，路径里写成 URL 编码的 UTF-8。名字要合这些规则，不合返回 400，`reason` 为
`bad_name`：

- 1~64 个字符、最多 200 字节的 UTF-8，可以用中文和空格；不能有控制字符和 `\ / : * ? " < > |`。
- 不能以 `.` 或空格开头、结尾；不能是 Windows 的保留名（`CON`、`NUL`、`COM1` 等，带扩展名也不行）。
- 比较重名时不分大小写。

`POST /api/v1/uploads?name=model.onnx`（`engineer`）：先把一个大文件传上来，再在别的请求里用它的编号。

- 正文是文件本身，`Content-Type: application/octet-stream`，最大 4 GiB。服务边收边写盘，不放进内存。
- `name`：可选，给人看的名字，规则同样图（3.12）。
- 同时最多传 4 个，再多的返回 503，`reason` 为 `too_many_uploads`。磁盘剩下的不够时返回 409，`reason` 为 `disk_full`。
- 返回 200：

```json
{"upload": {"id": "8c1f4be27a905d36", "name": "model.onnx", "size_bytes": 113246208, "uploaded_by": "zhang", "time": "2026-12-24T10:00:00.000+08:00"}}
```

编号是不透明的字符串，用过一次就没了（文件挪到了该去的地方）；24 小时没用、服务重启以后也没了。用没有的编号返回 404，
`reason` 为 `upload_not_found`。`DELETE /api/v1/uploads/{编号}`（`engineer`）：不要了，返回 204；本来就不在也返回 204。

### 3.18 模型库 `/api/v1/models`

工位文件旁边 `models/` 目录里的模型，一个模型一个子目录，里面是 `model.onnx` 和 `model.json`（ARCHITECTURE.md 的“模型元数据
model.json”），可以另有训练时写的 `train_report.json` 和 `checkpoint.pth`。直接拷进目录的模型也认，不用登记。没装训练环境的
电脑也有这一节的全部接口。

`GET /api/v1/models`（`viewer`），按修改时间从新到旧：

```json
{
  "models": [
    {
      "name": "零件A-第3版",
      "path": "C:/ProgramData/OpenInspect/models/零件A-第3版/model.onnx",
      "meta": {"name": "rf-detr-nano-零件A", "task": "detect", "architecture": "rf-detr-nano", "...": "model.json 的内容"},
      "problem": null,
      "evaluation_only": false,
      "suggested_threshold": 0.43,
      "can_continue": true,
      "size_bytes": 113246208,
      "time": "2026-12-24T12:30:00.000+08:00",
      "used_by": ["top"]
    }
  ]
}
```

- `path`：`model.onnx` 的绝对路径。界面选模型时，把它换算成相对流程文件所在目录的路径，写进流程的 `..._path` 参数。
- `meta`：`model.json` 的内容；读不了、不合格式或者缺 `model.onnx` 时为 `null`，`problem` 是 `{"code", "message"}`。
- `evaluation_only`：为 `true` 时**只能用来开发测试，不能交付**，界面要明显标出来。`model.json` 里写了 `evaluation_only`，
  或者 `source` 里有 `do not ship`（加这个字段以前转出来的官方权重）就算。
- `suggested_threshold`：训练报告里的建议阈值，没有报告、没有建议值时为 `null`。
- `can_continue`：能不能在它的基础上接着训练（3.22）：有 `checkpoint.pth`，而且不是 `evaluation_only`。
- `used_by`：哪些工位保存着的流程在用它，按以 `_path` 结尾的参数解析后的路径找。流程文件读不了的工位不算。

`GET /api/v1/models/{名}`（`viewer`）：`{"model": { ...同上..., "report": { ... } }}`，`report` 是 `train_report.json` 的全文，
没有时为 `null`。模型不在返回 404，`reason` 为 `model_not_found`，下同。

`GET /api/v1/models/{名}/files/{文件}`（`engineer`）：下载，返回文件原样的字节（`application/octet-stream`，带
`Content-Length`）。`{文件}` 只能是 `model.onnx`、`model.json`、`train_report.json`，别的、或者文件不在，返回 404，`reason` 为
`file_not_found`。

`POST /api/v1/models`（`engineer`）：导入。文件先按 3.17 传好：

```json
{"name": "零件A-第3版", "files": {"model.onnx": "8c1f4be27a905d36", "model.json": "0d7b61f3c2a84e95", "train_report.json": "b2e60c57d19f438a"}}
```

- `model.onnx`、`model.json` 必填，`train_report.json` 可以没有，不收别的文件名（400）。
- 先检查再放进去，不会留下半个模型：`model.json` 不合格式、`train_report.json` 不是 JSON 对象返回 400，`reason` 为
  `bad_model`；已有同名的返回 409，`reason` 为 `model_exists`，不覆盖。不检查 `model.onnx` 能不能推理，那要在流程里试跑才知道。
- 返回 200，`{"model": { ...同上... }}`。

`DELETE /api/v1/models/{名}`（`engineer`）：连目录一起删，返回 204；本来就不在也返回 204。还有工位的流程在用时返回 409，
`reason` 为 `model_in_use`，正文在 `error` 之外再带 `used_by`；正拿它接着训练时返回 409 `job_running`（3.22）。

模型多了、少了，WebSocket 推 `models_changed`（4.3）。

### 3.19 训练环境 `/api/v1/training`

训练、转换要用 Python 和 PyTorch，只装在训练电脑上，作为单独的进程由服务启动。工控机不装，这时 3.19~3.22 里只有
`GET /api/v1/training` 和 `GET /api/v1/training/jobs` 能用，别的返回 409，`reason` 为 `training_unavailable`。

`GET /api/v1/training`（`viewer`）：

```json
{
  "state": "ready",
  "error": null,
  "dir": "D:/OpenInspect-training",
  "free_bytes": 512110190592,
  "versions": {"python": "3.12.16", "torch": "2.16.0+cu132", "rfdetr": "1.14.0", "anomalib": "2.9.1"},
  "devices": [{"id": "cuda", "name": "NVIDIA GeForce RTX 4070", "memory_bytes": 12878610432}],
  "gpu_error": null,
  "source": "official"
}
```

- `state`：

  | 取值 | 含义 |
  |---|---|
  | `unavailable` | 安装时没勾“模型训练”，这台电脑不能装训练环境。界面只显示模型库 |
  | `not_installed` | 能装，还没装 |
  | `ready` | 能用 |
  | `outdated` | 软件升级过，要装的包变了，训练环境要更新才能用 |
  | `broken` | 装过，但用不了，原因在 `error`（`{"code", "message"}`），要重新装 |

- `dir`：训练目录，没装时为默认的位置。`free_bytes`：这个目录所在的盘剩多少。
- `versions`、`devices`：装好时查到的，没装时为空对象、空数组。`devices` 是能用来训练的显卡，`id` 为 `cuda` 或 `mps`，不知道显存多大时
  `memory_bytes` 为 `null`；空数组表示只能用 CPU，这时 `gpu_error` 是用不了显卡的原因（英文），别的时候为 `null`。
- `source`：装的时候选的下载来源，没装时为 `null`。

`POST /api/v1/training/env`（`admin`）：装、更新训练环境，或者只检查能不能装：

```json
{"check_only": false, "dir": "D:/OpenInspect-training", "source": "official", "proxy": null}
```

- `check_only`：为 `true` 时只查显卡、驱动、磁盘和下载的网站连不连得上，不下载、不改东西，查完直接返回 200（见下）。有任务在跑、
  检测在运行时也能查。默认 `false`。
- `dir`：可选，训练目录的绝对路径，默认数据目录里的 `training`。要是本机的盘，目录不在、是空的，或者本来就是训练目录。Windows 上
  放在别处时，只能直接放在 NTFS 盘的根目录下（如 `D:\OpenInspect-training`），不然别人改上一级目录的名字就能把它换掉。
  不合要求返回 400，`reason` 为 `bad_dir`。目录由服务新建，只有系统、管理员和运行服务的账号能写。更新时不能改，要换地方先删掉再装。
- `source`：`official` 或 `china`（国内镜像），默认 `official`。具体地址跟着软件走，包按清单里的校验值核对。
  镜像上没有的包从官方网站下。
- `proxy`：可选，`http://<主机>:<端口>`，不能带用户名和密码。之后下载权重也用它。
- 安装返回 202，正文是一个 `install` 任务（3.22）。磁盘不够返回 409，`reason` 为 `disk_full`。取消或者中途断了，下好的留着，
  再装一次接着来。装好以后任务的 `result` 是 `{"versions", "devices", "gpu_error"}`，同 `GET /api/v1/training`。
- 只检查返回 200：

```json
{
  "check": {
    "gpus": [{"name": "NVIDIA GeForce RTX 4070", "driver": "591.44", "usable": true, "problem": null}],
    "device": "cuda",
    "free_bytes": 512110190592,
    "needed_bytes": 16106127360,
    "network": "ok",
    "network_error": null
  }
}
```

  - `gpus`：找到的 NVIDIA 显卡。用不了时 `usable` 为 `false`，`problem` 是原因：`driver_too_old` 驱动太旧，`not_supported` 型号太旧。
  - `device`：现在装的话装哪种 PyTorch，`cuda` 或 `cpu`。
  - `needed_bytes` 是估计值，含下载和展开时的临时文件。
  - `network` 为 `ok` 或 `failed`，`network_error` 是连不上的原因（英文）。

`DELETE /api/v1/training/env`（`admin`）：删掉训练环境，返回 204。数据集、权重、模型和任务记录都留着，`state` 回到 `not_installed`；
再装时默认还用原来的训练目录。有任务在跑时返回 409，
`reason` 为 `job_running`。

### 3.20 数据集 `/api/v1/training/datasets`

标好的训练图片，放在训练目录的 `datasets/` 里，一个数据集一个子目录。这一节都要 `engineer`。

数据集对象：

```json
{
  "name": "零件A",
  "kind": "labeled",
  "labeled_here": false,
  "state": "ready",
  "size_bytes": 734003200,
  "time": "2026-12-24T10:20:00.000+08:00",
  "summary": {
    "images": 212, "good_images": 20, "skipped_images": 3, "has_polygons": false,
    "classes": [{"name": "划痕", "objects": 180, "images": 96}, {"name": "压伤", "objects": 41, "images": 38}]
  },
  "problem_count": 0,
  "problems": []
}
```

- `kind`：`labeled` 是图片加标注（COCO JSON 或 YOLO txt，目录怎么放见 `docs/train-models.md`），训练检测和分割用，也可以先只传
  图片，在界面里标（3.23）；`good_defect` 是良品图和可选的缺陷图，训练缺陷检测用。
- `labeled_here`：为 `true` 时在界面里标过，标注以服务存的为准。
- `state`：`unchecked` 还没检查，或者检查以后文件又变了；`checking` 正在检查；`ready` 能拿来训练；`invalid` 有问题，不能训练。
- `summary`：检查的结果，没检查过为 `null`。`good_images` 是确认没有目标的图，`skipped_images` 是还没标、不会用的图；
  `has_polygons` 为 `true` 才能训练分割。`good_defect` 只有 `images`、`good_images`、`defect_images` 三项。
- `problems`：检查出的问题，最多 100 条，总数在 `problem_count`：
  `{"code": "box_outside_image", "file": "labels/0012.txt", "line": 3, "message": "..."}`。没有对应的文件、行号时为 `null`。
  界面按 `code` 写中文说明，不认识的显示 `message`。

| `code` | 含义 |
|---|---|
| `no_labels`、`no_objects` | 找不到标注文件；一个目标都没有 |
| `bad_label_file` | 标注文件打不开、不是这种格式、某一行写得不对 |
| `missing_image`、`bad_image` | 标注里的图不在；图打不开 |
| `size_mismatch` | 图的尺寸和标注里写的不一样 |
| `bad_class` | 类别名为空、重复，或者类别号超出范围 |
| `bad_box`、`box_outside_image` | 框或多边形的数字不对；框在图外 |
| `too_few_images` | 某个类别的图太少，分不出训练集和验证集；良品图不够 |

- `GET /api/v1/training/datasets`：`{"datasets": [ ... ]}`，按时间从新到旧，不带 `problems`。
  `GET /api/v1/training/datasets/{名}`：`{"dataset": { ... }}`，全部字段。不在返回 404，`reason` 为 `dataset_not_found`，下同。
- `POST /api/v1/training/datasets`：`{"name": "零件A", "kind": "labeled"}`，新建一个空的，返回 200 和数据集对象。已有同名的返回 409，
  `reason` 为 `dataset_exists`。
- `PUT /api/v1/training/datasets/{名}/files?path=images/0001.jpg`：放一个文件，正文是文件本身
  （`application/octet-stream`，最大 64 MiB），返回 204。同一个路径再传就换掉，所以断了重传一遍就行。
  - `path`：用 `/` 分隔的相对路径，每一段都合 3.17 的名字规则，最多 4 段；扩展名只能是 `png`、`jpg`、`jpeg`、`bmp`、`pgm`、`ppm`、
    `txt`、`json`，不合要求返回 400，`reason` 为 `bad_path`。`good_defect` 的第一段只能是 `good` 或 `defect`。
  - 一个数据集最多 20000 个文件，超过返回 409，`reason` 为 `too_many_files`。
  - `labeled_here` 的数据集只能再放图片，放 `txt`、`json` 返回 409，`reason` 为 `labeled_here`，免得旧的标注盖掉新标的。
- `GET /api/v1/training/datasets/{名}/files?path=images/0001.jpg`：读一张图，返回文件原样的字节，`Content-Type` 按扩展名
  （`image/png`、`image/jpeg`、`image/bmp`，PGM、PPM 是 `application/octet-stream`，由界面自己解码）。只给图片，
  别的扩展名返回 400 `bad_path`；不在返回 404，`reason` 为 `file_not_found`。
- 传完以后用 `check_dataset` 任务（3.22）检查。`DELETE /api/v1/training/datasets/{名}`：删掉，返回 204；本来就不在也返回 204。
- 正在检查、正在自动标、正在用它训练时，不能放文件和删除，返回 409 `job_running`。

### 3.21 权重 `GET /api/v1/training/weights`

训练、转换和标注助手能用的公开权重（`engineer`）。清单跟着软件走，不能自己加地址；自己训练的检查点走上传（3.17）。

```json
{
  "weights": [
    {"id": "dinov2-small", "use": "init", "tasks": ["detect", "segment"], "variant": null, "license": "Apache-2.0", "evaluation_only": false, "url": "https://huggingface.co/facebook/dinov2-small", "download_url": "https://huggingface.co/facebook/dinov2-small/resolve/<版本>/model.safetensors", "size_bytes": 88249856, "state": "ready"},
    {"id": "d-fine-nano-coco", "use": "init", "tasks": ["detect"], "variant": "d-fine-nano", "license": "Apache-2.0", "evaluation_only": false, "url": "https://huggingface.co/ustc-community/dfine-nano-coco", "download_url": "https://huggingface.co/ustc-community/dfine-nano-coco/resolve/<版本>/model.safetensors", "size_bytes": 15278996, "state": "missing"},
    {"id": "rf-detr-nano-coco", "use": "convert", "tasks": ["detect"], "variant": "nano", "license": "Apache-2.0", "evaluation_only": true, "url": "https://github.com/roboflow/rf-detr", "download_url": "https://repo.roboflow.com/rfdetr/<文件>", "size_bytes": null, "state": "missing"}
  ]
}
```

- `use`：`init` 是训练的初始权重，`convert` 是能直接转成模型的，`annotate` 是标注助手（3.24）用的，只能用来标注，不能训练和
  转换。`variant`：模型尺寸，不分尺寸的为 `null`。`init` 里 `variant` 为 `null` 的 `dinov2-small` 只给 RF-DETR 用；D-FINE 的
  每个尺寸有自己的一个，`d-fine-nano-coco`、`d-fine-small-coco`；`patchcore-small` 用缺陷检测 `small` 的那一个（`dinov2-reg-small`）。
- `gated`：为 `true` 时要自己去 `url` 向发布方申请，服务不能替用户下载，只能从文件导入；这样的权重另有 `license_url`，是许可证
  全文的网址，导入前要用户看过并同意。没有这个字段时是 `false`。现在只有 `sam3`。
- `evaluation_only`：为 `true` 的只能用来开发测试，转出来的模型也是，不能拿来训练。
- `url`：给人看的发布页。`download_url`：要下的那个文件的地址，不能上网的电脑可以在别的电脑上用浏览器下好再导入。
- `size_bytes`：不知道多大时为 `null`。`state`：`missing` 还没有，`ready` 下好了、校验值对。

下载和从文件导入都用 `fetch_weights` 任务（3.22）。`DELETE /api/v1/training/weights/{id}`：删掉下好的文件，返回 204。

### 3.22 训练任务 `/api/v1/training/jobs`

检查数据集、下载权重、转换、训练都是在后台跑的任务，关掉浏览器照样跑。

`POST /api/v1/training/jobs`（`engineer`），按 `kind` 写参数，返回 202 和任务对象：

```json
{"kind": "check_dataset", "dataset": "零件A"}
{"kind": "fetch_weights", "weights": "rf-detr-nano-coco", "accept_evaluation_only": true}
{"kind": "fetch_weights", "weights": "sam3", "upload": "4be27a9058c1f05d", "accept_license": true}
{"kind": "prelabel", "dataset": "零件A", "prompts": [{"class_id": 1, "text": "scratch"}], "threshold": 0.5}
{"kind": "convert", "model": "nano-官方", "variant": "nano", "weights": "rf-detr-nano-coco"}
{"kind": "convert", "model": "零件B", "variant": "seg-nano", "upload": "8c1f4be27a905d36", "license": "Apache-2.0", "source": "2026-11 在旧电脑上训练"}
{"kind": "train", "model": "零件A-第3版", "task": "detect", "variant": "nano", "dataset": "零件A", "init": {"weights": "dinov2-small"}, "options": {"epochs": 100}}
```

- `fetch_weights`：带 `upload` 时不联网，用传上来的文件，照样核对校验值。`evaluation_only` 的权重必须带
  `"accept_evaluation_only": true`，否则返回 400，`reason` 为 `evaluation_only`；下载和转换都要，表示用户在界面上确认过
  不能交付。`gated` 的权重必须带 `upload`，否则返回 400，`reason` 为 `gated`；还必须带 `"accept_license": true`，否则返回 400，
  `reason` 为 `license_not_accepted`。谁同意的记在任务和审计日志里。
- `prelabel`：用 `sam3` 把数据集里还没标的图都自动标一遍，结果是待确认的（3.23），人看过才算数。`prompts` 给每个类别写一个英文的
  名词短语，1~20 个；`threshold` 可选，0~1，默认 0.5，分数低的不要。没有 `sam3` 返回 409 `weights_missing`；
  没有没标的图返回 409，`reason` 为 `nothing_to_label`。跑的时候照样能标，已经标了的图不会被它改。
- `convert`：来源是 `weights`（要先下好）或者 `upload`（自己的 `.pth`），只能写一个。用 `upload` 时 `license`（SPDX 表达式）
  和 `source` 必填。传上来的其实是 RF-DETR 官方权重时，照官方权重算：没带 `accept_evaluation_only` 就失败，带了就把转出的模型
  标成 `evaluation_only`。
- `train`：
  - `task`：`detect`、`segment` 或 `anomaly`。`variant` 是模型的种类和尺寸，做出来的 `model.json` 里的 `architecture` 跟着它走：

    | 任务 | `variant` | `architecture` | 是什么 |
    |---|---|---|---|
    | 检测 | `nano`、`small`、`medium`、`large` | `rf-detr-` 加 `variant` | RF-DETR |
    | 检测 | `d-fine-nano`、`d-fine-small` | 同 `variant` | D-FINE，输入 640×640，适合没有显卡的工控机 |
    | 分割 | `seg-nano`~`seg-2xlarge` | `rf-detr-` 加 `variant` | RF-DETR |
    | 缺陷检测 | `small`、`base`、`large` | `dinomaly-` 加 `variant` | Dinomaly |
    | 缺陷检测 | `patchcore-small` | 同 `variant` | 良品比对：不训练，记下良品的特征，检测时比哪里不像 |
  - `init`：从哪开始，`{"weights": "dinov2-small"}` 或者 `{"model": "零件A-第2版"}`（`can_continue` 的模型，任务和 `variant` 要一样）。
    权重要对得上 `variant`（3.21），不对返回 400。缺陷检测不写。
  - `options`：可选，没写的用默认值，不认识的键返回 400：

    | 键 | 任务 | 默认 | 说明 |
    |---|---|---|---|
    | `epochs` | 检测、分割 | 100 | 轮数，1~10000 |
    | `max_steps` | 缺陷检测，`patchcore-small` 没有 | 5000 | 步数 |
    | `size` | 缺陷检测 | 392 | 输入边长（14 的倍数，112~1008） |
    | `batch_size` | 全部 | 8 | 批大小，1~256，显存不够时调小 |
    | `lr`、`flip` | 检测、分割 | 0.0001、`true` | 学习率；做不做左右翻转（分左右的零件要关掉） |
    | `val_ratio` | 全部，`patchcore-small` 没有 | 0.2 | 留多少图做验证，大于 0、小于 1。`patchcore-small` 不留：每张良品和别的良品比，算出它的分数 |
    | `val_dataset` | 检测、分割 | `null` | 用另一个数据集做验证，这时不看 `val_ratio` |
    | `seed` | 全部 | 0 | 随机种子 |
    | `device` | 全部 | `auto` | `auto`、`cpu`、`cuda`、`mps` |

  - `license`、`source`：可选，写进 `model.json`；`license` 默认 `Apache-2.0`，接着自己的模型训练时默认用它的。
- `model` 是新模型的名字，已有同名的返回 409 `model_exists`。做完以后模型自动进模型库（3.18）。

开始以前按顺序检查，参数和数据的问题在这里就报出来：

1. 训练环境不是 `ready`：409，`reason` 为 `training_unavailable`。
2. 有任务在跑：409，`reason` 为 `job_running`。同一时间只跑一个，不排队。
3. `train`、`convert`、`install`、`prelabel` 遇到检测正在运行（包括正在开始、正在停止）：409，`reason` 为 `running`，免得抢 CPU
   和显卡。遇到显卡检查（3.25）：409，`reason` 为 `check_running`。`check_dataset`、`fetch_weights` 这两种时候也能跑。
4. 数据集不是 `ready`：409，`reason` 为 `dataset_not_ready`。分割要 `has_polygons`，`kind` 要对得上任务，不对返回 400，`reason`
   为 `dataset_mismatch`。权重没下好：409，`reason` 为 `weights_missing`。`init` 的模型不能接着训练：400，`reason` 为
   `cannot_continue`。
5. 磁盘剩下的不够：409，`reason` 为 `disk_full`。

反过来，`train`、`convert`、`install`、`prelabel` 在跑时开始运行（3.6）返回 409，`reason` 为 `job_running`。标注助手（3.24）不挡别的
事：开始这几种任务、开始运行、开始显卡检查时，服务先把它关掉。

任务对象：

```json
{
  "id": 12,
  "kind": "train",
  "state": "running",
  "request": {"kind": "train", "model": "零件A-第3版", "...": "同请求，没写的填上默认值"},
  "started_by": "zhang",
  "started_at": "2026-12-24T10:30:00.000+08:00",
  "finished_at": null,
  "stage": "train",
  "progress": {"fraction": 0.37, "remaining_sec": 1860, "epoch": 37, "epochs": 100},
  "stopping": false,
  "error": null,
  "result": null
}
```

- `id`：从 1 开始递增，服务重启后接着编。任务的参数、结果和日志存在训练目录里，留最近 100 个。
- `state`：`running`；`done` 做完了；`failed` 出错，看 `error`；`cancelled` 取消了；`interrupted` 服务中途退出，没做完，要重新
  开始。
- `stage`：现在哪一步：`prepare` 准备、`download` 下载、`install` 装包、`train` 训练、`export` 转换、`evaluate` 在验证集上算结果、
  `label` 自动标、`verify` 检查。`progress` 里能给什么就给什么：`fraction` 整个任务做完多少（0~1），`remaining_sec` 大约还要多久，`epoch`、`epochs`
  第几轮和总轮数，`done_bytes`、`total_bytes` 下载；不知道的不写。
- `stopping`：正在提前结束。
- `error`：`{"code", "reason", "message"}`。`reason` 取 `out_of_memory`（显存或内存不够）、`disk_full`、`download_failed`、
  `checksum_mismatch`、`unsafe_checkpoint`（`.pth` 里有张量以外的东西，不读）、`wrong_variant`（`.pth` 不是选的那个尺寸）、`evaluation_only`、`dataset_invalid`、
  `environment_broken`、`crashed`；别的原因不写 `reason`。
- `result`：做完以后，`train`、`convert` 是 `{"model": "零件A-第3版"}`，漏检、误报在模型的 `report` 里；`check_dataset` 是
  `{"dataset": "零件A"}`，结果在数据集里；`install` 见 3.19；`fetch_weights` 是 `{"weights": "..."}`；`prelabel` 是
  `{"dataset": "零件A", "images": 120, "objects": 340}`，几张图里找到了东西、一共几个。

`GET /api/v1/training/jobs?before=<编号>&limit=20`（`viewer`）：从新到旧最多 `limit` 个（1~100，默认 20），
`{"jobs": [ ... ], "more": false}`。

`GET /api/v1/training/jobs/12`（`viewer`）：`{"job": { ... }}`，训练任务另带 `history`，每轮一条，画曲线用：
`[{"epoch": 1, "loss": 14.2, "val_ap50": 0.31}]`，缺陷检测是 `{"step", "loss"}`，`patchcore-small` 没有，是空数组。没有这个任务返回 404，`reason` 为 `job_not_found`，下同。

`GET /api/v1/training/jobs/12/log?tail=200`（`engineer`）：日志的最后几行（1~2000，默认 200），`{"lines": ["..."], "truncated": true}`。

`POST /api/v1/training/jobs/12/stop`（`engineer`）：提前结束训练，用目前最好的一轮出模型，返回 202 和任务对象。只有正在训练的
检测、分割任务能用；还没有跑完一轮、已经在导出时返回 409，`reason` 为 `cannot_stop`。

`DELETE /api/v1/training/jobs/12`（`engineer`，`install` 任务要 `admin`）：取消，等进程都退出以后返回 204，什么都不留；已经做完的也返回
204，任务记录留着。

状态变了、有新进度，WebSocket 推 `training_job`（4.3）。服务退出时取消正在跑的任务，状态记成 `interrupted`。

### 3.23 标注 `/api/v1/training/datasets/{名}/images`、`labels`、`classes`

在界面里标 `labeled` 的数据集；别的种类返回 400 `dataset_mismatch`。标注存在数据集的 `annotations.json` 里（COCO JSON，`file_name`
是相对数据集的路径），**只写已标的图**，所以整个数据集可以直接拷给别的软件用，检查（3.22）和训练也照旧读它。标注时不挡任务：
正在检查、正在用它训练也能标，存过以后数据集回到 `unchecked`，要再检查一遍才能拿来训练。

坐标是原图的像素，左上角为 0，可以有小数；照片带方向信息（EXIF）的，按转正以后的图算，和浏览器显示的一样。

`GET /api/v1/training/datasets/{名}/images`，按路径排序：

```json
{
  "revision": "5d1e0c7b2a9f4e83",
  "classes": [{"id": 1, "name": "划痕", "objects": 180}, {"id": 2, "name": "压伤", "objects": 41}],
  "images": [
    {"path": "images/0001.jpg", "state": "labeled", "objects": 3},
    {"path": "images/0002.jpg", "state": "unlabeled", "objects": 0},
    {"path": "images/0003.jpg", "state": "suggested", "objects": 5}
  ]
}
```

- `state`：`labeled` 标好了，`objects` 为 0 的是良品图；`unlabeled` 还没标，不会拿去训练；`suggested` 自动标过、等人确认，
  也不会拿去训练；`missing` 标过，但是图不在了，检查会报错，要放回图片，或者用 `DELETE` 去掉它的标注。
- `revision`：类别的版本，改类别时用。`id` 从 1 开始，删掉的不再用。
- 传上来的标注是别的格式（YOLO，或者别的软件导出的 COCO）时，要先检查通过：没检查过、有问题的返回 409 `dataset_not_ready`。
  第一次存标注、改类别时，服务照检查的结果写 `annotations.json`，把原来的标注文件挪到数据集目录的 `original-labels/` 里留着。

`GET /api/v1/training/datasets/{名}/labels?path=images/0001.jpg`，返回头带 `ETag`：

```json
{
  "path": "images/0001.jpg",
  "state": "labeled",
  "revision": "9f2c41d07a1e3b58",
  "width": 2448,
  "height": 2048,
  "objects": [
    {"class_id": 1, "box": [812.5, 640, 96, 41.5], "polygons": [[812.5, 640, 908.5, 655, 890, 681.5]], "score": null}
  ]
}
```

- `box` 是 `[左, 上, 宽, 高]`。`polygons` 是一个或几个多边形，点按 `[x1, y1, x2, y2, ...]` 排，至少 3 个点；只画了框的是空数组。
  所有目标都有多边形的数据集才能训练分割。
- `score`：自动标的有多大把握（0~1），人标的为 `null`。`width`、`height`：没标过的图为 `null`。
- 图不在返回 404，`reason` 为 `file_not_found`，下同。

`PUT /api/v1/training/datasets/{名}/labels?path=images/0001.jpg`，请求头带 `If-Match`：

```json
{"width": 2448, "height": 2048, "objects": [{"class_id": 1, "polygons": [[812.5, 640, 908.5, 655, 890, 681.5]]}]}
```

- 整张图的目标一起换掉，存了就算标好了；`objects` 为空数组就是良品图。返回 200 `{"revision": "..."}`，带新的 `ETag`。
- 有 `polygons` 时 `box` 不用写，按多边形的外框算；没有时 `box` 必填。
- 没带 `If-Match` 返回 428 `revision_required`；别人已经改过这张图，返回 412 `revision_mismatch`，要重新读一遍。
- 类别不认识、坐标不是数或者在图外、框没有面积，返回 400，`reason` 为 `bad_labels`，正文在 `error` 之外再带 `object`，是第几个
  目标（从 0 开始）。超出图边不到 1 个像素的裁到图内。一张图最多 5000 个目标，一个目标最多 10000 个点。
- `width`、`height` 是界面打开图以后看到的大小，检查时会和图片核对。

`DELETE /api/v1/training/datasets/{名}/labels?path=images/0001.jpg`：改回没标，自动标的也一起丢掉，返回 204；本来就没标也返回 204。

`PUT /api/v1/training/datasets/{名}/classes`，请求头带 `If-Match`（`images` 里的 `revision`）：

```json
{"classes": [{"id": 1, "name": "划伤"}, {"id": null, "name": "缺料"}], "delete_objects": false}
```

- 整份换掉，顺序就是显示的顺序：`id` 为 `null` 的是新加的，带原来的 `id` 的可以改名，少了的删掉。返回 200 `{"revision", "classes"}`。
- 删掉的类别还有目标时返回 409，`reason` 为 `class_in_use`；`delete_objects` 为 `true` 时连目标一起删，那些图还算标好了。
- 名字是 1~64 个字符的 UTF-8，没有控制字符，去掉两头的空格，不能重复，最多 200 个类别，不合返回 400，`reason` 为 `bad_class`。

### 3.24 标注助手 `/api/v1/training/assistant`

帮忙标注的模型：点一下出轮廓，框一个找出同一张图里相同的。它是单独的进程，大家共用一个，同一时间只算一个请求，别的排队。没有它也能标。

`GET /api/v1/training/assistant`：

```json
{"assistant": {"state": "ready", "model": "sam3", "can_find": true, "device": "cuda", "started_by": "zhang", "error": null}}
```

- `state`：`off` 没开；`starting` 正在读权重；`ready` 能用。没开时 `model`、`device`、`started_by` 为 `null`。
- `can_find`：能不能用 `find`，只有 `sam3` 能。
- `error`：上次没起来、中途出错退出的原因，`{"code", "reason", "message"}`，`reason` 同 3.22 的任务；平时为 `null`。

`POST /api/v1/training/assistant`：`{"model": "sam2.1-tiny"}`，起助手，返回 202 和上面的对象。`model` 是 `use` 为 `annotate` 的权重
（3.21）：`sam2.1-tiny`、`sam2.1-base-plus` 或 `sam3`。已经开着同一个的直接返回；开着别的就换掉。

- 训练环境不是 `ready` 返回 409 `training_unavailable`；权重没有返回 409 `weights_missing`；检测在运行返回 409 `running`；
  `train`、`convert`、`install`、`prelabel` 在跑返回 409 `job_running`；显卡检查（3.25）在跑返回 409 `check_running`。
- 10 分钟没人用就自己退出。`DELETE /api/v1/training/assistant`：关掉，返回 204；没开也返回 204。

`POST /api/v1/training/assistant/segment`：点出一个目标的轮廓：

```json
{"dataset": "零件A", "image": "images/0001.jpg", "region": [600, 500, 800, 600], "points": [[860, 655, 1], [900, 700, 0]], "box": null}
```

- `points`：`[x, y, 是不是目标]`，1 是目标上的点，0 是不要的地方，最多 50 个。`box`：框住目标，`[左, 上, 宽, 高]`。两样至少给一样，
  只给不要的点不行。坐标都是原图的像素。
- `region`：可选，只看图的这一块。模型不管图多大都先缩到约 1000 × 1000，所以目标小的时候放大了看，轮廓才细。
- 返回 200：`{"object": {"box": [...], "polygons": [[...]], "score": 0.97}, "elapsed_ms": 61}`，写法同 3.23；什么都没找到时
  `object` 为 `null`。

`POST /api/v1/training/assistant/find`：找出同一张图里相同的：

```json
{"dataset": "零件A", "image": "images/0001.jpg", "region": null, "boxes": [[812.5, 640, 96, 41.5]], "exclude": [], "text": null, "threshold": 0.5}
```

- `boxes`：框住一个或几个要找的，`exclude`：长得像但不要的，加起来最多 20 个。`text`：可选，英文的名词短语。`boxes` 和 `text` 至少给一样。
- `threshold` 可选，默认 0.5。返回 200：`{"objects": [ ...同上，按分数从高到低... ], "elapsed_ms": 240}`，框住的那几个一般也在里面。
- 现在这个模型不会找时返回 400，`reason` 为 `not_supported`。

`POST /api/v1/training/assistant/prepare`：`{"dataset", "image", "region"}`，先把一张图算好，后面点就快了，算好返回 204。没有显卡时
一张图可能要几十秒。排在 `segment`、`find` 后面；还没轮到就又来了新的 `prepare`，前一个返回 409，`reason` 为 `superseded`。

三个请求都要助手是 `ready`，否则返回 409，`reason` 为 `assistant_off`；等的时候助手被关掉也一样。图打不开返回 400，`reason` 为
`bad_image`。排队的太多返回 503，`reason` 为 `assistant_busy`；两分钟没算完返回 504。

### 3.25 显卡加速 `/api/v1/acceleration`

有 NVIDIA 显卡的工控机上，让检测、分割、缺陷检测的模型在显卡上跑（推理后端 `infer.tensorrt`，任务 033）。用的运行库是 NVIDIA 的
TensorRT for RTX，许可证不同于本软件，安装包不带，由用户自己下载，在界面里装。装好以后默认是关的，“显卡检查”通过才能打开。

`GET /api/v1/acceleration`（`viewer`）：

```json
{
  "state": "off",
  "error": null,
  "gpu": {"name": "NVIDIA GeForce RTX 4060", "driver": "591.44", "problem": null},
  "runtime": {"version": "1.8.2.18", "installed_by": "admin", "installed_at": "2026-12-24T10:00:00.000+08:00"},
  "package": {
    "version": "1.8.2.18",
    "file": "tensorrt_rtx_cu12_libs-1.8.2.18-py3-none-win_amd64.whl",
    "size_bytes": 76448160,
    "sha256": "c067bbc1b64a94e67e28d249e6c37055cf7e98a4868cbd87005ff54a9d75022a",
    "urls": [{"source": "official", "url": "https://files.pythonhosted.org/<路径>"}, {"source": "china", "url": "https://<国内镜像>/<路径>"}],
    "license": {"name": "NVIDIA TensorRT for RTX License Agreement (2025-04-21)", "url": "https://developer.download.nvidia.com/licenses/<文件>"}
  },
  "check_needed": true,
  "cache_bytes": 0
}
```

- `state`：

  | 取值 | 含义 |
  |---|---|
  | `unavailable` | 安装时没勾“NVIDIA 显卡推理”，或者这个系统不支持。界面不显示这一块 |
  | `no_gpu` | 没有能用的显卡，原因看 `gpu` |
  | `not_installed` | 有能用的显卡，还没装运行库 |
  | `outdated` | 软件升级过，要的运行库版本变了，要装新的 |
  | `broken` | 运行库的文件缺了或者变了，原因在 `error`（`{"code", "message"}`），要重新装 |
  | `off` | 装好了，没打开，模型照旧在 CPU 上跑 |
  | `on` | 打开了。流程里 `backend` 是 `auto` 的模型用显卡跑，流程不用改 |

- `gpu`：没找到 NVIDIA 显卡、没装驱动时为 `null`。`problem` 是用不了的原因，同 3.19 的 `gpus`：`driver_too_old`、`not_supported`
  （比 GTX 16 系列早）；能用时为 `null`。有几块时给第一块能用的。
- `runtime`：现在装着的，没装时为 `null`。`package`：该装哪个文件，跟着软件走，界面拿它显示下载地址；`unavailable` 时为 `null`。
- `check_needed`：打开以前要不要先检查：没有通过过，或者通过以后换了显卡、驱动或运行库。
- `cache_bytes`：编译好的模型占多少磁盘。每个模型第一次用时要为这块显卡编译一次，存在数据目录的 `cache/` 里。
- 打开以后显卡找不到了（拔了、驱动坏了），`state` 变成 `no_gpu`，下一次开始运行时改用 CPU；显卡好了又变回 `on`。

`PUT /api/v1/acceleration`（`admin`）：`{"enabled": true}`，打开、关掉，返回 200，正文同 `GET`。下一次开始运行时生效，不用重启服务。

- 正在运行时返回 409 `running`；正在试跑、批量重跑或者检查时返回 409 `busy`。下面装、删运行库也一样。
- 打开时，`state` 不是 `off`、`on` 返回 409，`reason` 为 `acceleration_unavailable`；`check_needed` 为 `true` 返回 409，`reason` 为
  `check_needed`。

`POST /api/v1/acceleration/runtime`（`admin`）：装运行库。文件先按 3.17 传好，所以工控机不用上网：

```json
{"upload": "8c1f4be27a905d36", "accept_license": true}
```

- `accept_license` 必须为 `true`，表示用户在界面上看过并同意了 NVIDIA 的许可协议，否则返回 400，`reason` 为 `license_not_accepted`。
  写进审计日志。
- 文件的 SHA256 要和 `package` 里的一样，不一样返回 400，`reason` 为 `bad_runtime`。磁盘不够返回 409 `disk_full`。
- 没有显卡时也能先装；`unavailable` 时返回 409 `acceleration_unavailable`。
- 返回 200，正文同 `GET`。装好、换了版本以后是关着的。

`DELETE /api/v1/acceleration/runtime`（`admin`）：关掉，删掉运行库和编译好的模型，返回 204；本来就没装也返回 204。

`POST /api/v1/acceleration/check`（`engineer`）：开始一次显卡检查，在服务自己的进程里跑，所以通过了就说明服务能用显卡。返回 202 和检查对象：

```json
{"model": "零件A-第3版", "images": {"samples": [3, 4], "records": [1024]}, "runs": 100}
```

- `model`：模型库里的名字（3.18）。不写时只做前三步，用来先看显卡能不能用；这样的检查通过了也不能打开。
- `images`：可选，用哪些样图（3.12）、运行记录的原图（3.13）来比较，加起来最多 50 张。不写时用服务自己生成的图。
- `runs`：测速度跑多少次，10~1000，默认 100。也可以改写 `"minutes": 30`，连续跑这么多分钟看稳不稳（1~120），两个只能写一个。
- `unavailable` 时返回 409 `acceleration_unavailable`。正在运行 409 `running`，正在试跑、批量重跑或者检查 409 `busy`，有训练任务在跑
  409 `job_running`。模型、样图、记录不在了，返回的 404 同 3.18、3.12、3.13。
- 检查在跑时，开始运行（3.6）、开始占显卡的任务（3.22）、起标注助手（3.24）返回 409，`reason` 为 `check_running`；试跑和批量重跑
  返回 409 `busy`。标注助手开着时，开始检查会先把它关掉。

检查对象：

```json
{
  "check": {
    "id": 3,
    "state": "passed",
    "request": {"model": "零件A-第3版", "images": {"samples": [3, 4], "records": [1024]}, "runs": 100},
    "started_by": "zhang",
    "started_at": "2026-12-24T10:05:00.000+08:00",
    "finished_at": "2026-12-24T10:06:10.000+08:00",
    "progress": {"fraction": 1.0, "remaining_sec": 0},
    "steps": [
      {"id": "gpu", "state": "ok", "error": null},
      {"id": "runtime", "state": "ok", "error": null},
      {"id": "compute", "state": "ok", "error": null},
      {"id": "load", "state": "ok", "error": null},
      {"id": "compare", "state": "ok", "error": null},
      {"id": "speed", "state": "ok", "error": null}
    ],
    "environment": {"service_version": "0.1.0", "os": "Windows 11 (26100)", "gpu": "NVIDIA GeForce RTX 4060", "driver": "591.44", "runtime": "1.8.2.18"},
    "load": {"compile_ms": 5200.0, "cached_ms": 640.0},
    "compare": {"reference": "infer.openvino", "images": 3, "generated": false, "targets": 14, "unmatched": 0, "max_box_diff_px": 0.03, "max_score_diff": 0.0004, "max_map_diff": null},
    "speed": {"runs": 100, "gpu_ms": {"mean": 0.0, "p50": 0.0, "p95": 0.0, "max": 0.0}, "cpu_ms": {"mean": 0.0, "p50": 0.0, "p95": 0.0, "max": 0.0}}
  }
}
```

- `state`：`running`、`passed`、`failed`（看第一个 `failed` 的步骤）、`cancelled`。`id` 从 1 开始递增，服务重启后接着编。
- `steps` 按顺序做，前一步不行后面就不做。`state`：`pending`、`running`、`ok`、`failed`、`skipped`。

  | `id` | 做什么 |
  |---|---|
  | `gpu` | 找显卡、看驱动版本 |
  | `runtime` | 核对运行库的文件，加载进服务 |
  | `compute` | 在显卡上算一个很小的模型，和已知的答案比 |
  | `load` | 为这块显卡编译选的模型，再从存下的结果加载一次 |
  | `compare` | 同样的图在显卡和 CPU 上各跑一遍，比较结果 |
  | `speed` | 反复跑，记下每次的用时 |

- 步骤的 `error`：`{"code", "reason", "message"}`。`reason` 取 `no_gpu`、`driver_too_old`、`not_supported`、`runtime_missing`、
  `runtime_broken`、`gpu_not_accessible`（找到了显卡，但是服务用不了它）、`out_of_memory`、`model_not_supported`、`mismatch`（结果和 CPU 差得
  太多）、`gpu_failed`（跑到一半显卡出错）；别的原因不写。界面按 `reason` 写怎么办。
- `compare`：`reference` 是在 CPU 上跑的推理后端。检测、分割：分数离阈值 0.01 以内的目标不算，其余要一一对应，对不上的计入 `unmatched`；框的
  四条边最多差 0.5 像素，分数最多差 0.01。缺陷检测：图像分数最多差 0.001，热力图最多差 0.01，`targets`、`unmatched`、`max_box_diff_px`
  为 `null`；检测、分割的 `max_map_diff` 为 `null`。`generated`：用的是不是服务自己生成的图。
- `speed`：流程里这一个节点从图到结果的用时，毫秒，不含加载。`environment`、`load`、`compare`、`speed` 还没做到时为 `null`。
- 上面的用时只是示例。NVIDIA 的协议不许不经它书面同意就公开性能数据，界面要提醒结果只自己用。

`GET /api/v1/acceleration/check`（`viewer`）：`{"check": { ... }}`，最近一次检查，服务重启后还在；没有检查过为 `{"check": null}`。
`DELETE /api/v1/acceleration/check`（`engineer`）：取消正在跑的，等它停下返回 204；没有在跑也返回 204。

状态变了，WebSocket 推 `acceleration`；检查有进度，推 `acceleration_check`（4.3）。

### 3.26 账号 `/api/v1/users`

都要 `admin`。改的是账号文件（第 2 节），和命令行改的是同一份。

`GET /api/v1/users`，按文件里的顺序，不给密码的哈希：

```json
{"users": [{"name": "li", "role": "admin"}, {"name": "zhang", "role": "engineer"}]}
```

`POST /api/v1/users`：

```json
{"name": "wang", "role": "viewer", "password": "********"}
```

- 返回 200 `{"user": {"name": "wang", "role": "viewer"}}`。
- 名字、密码不合要求（第 2 节“账号文件”）返回 400，`reason` 为 `bad_name`、`bad_password`；已经有这个名字返回 409，
  `reason` 为 `user_exists`。

`PUT /api/v1/users?name=<名字>`，一次改一样，`{"role": "engineer"}` 或者 `{"password": "********"}`：

- 返回 200，正文同 `POST`。角色本来就是这个时也返回 200，什么都不改，不写审计日志。
- 没有这个账号返回 404，`reason` 为 `user_not_found`。

`DELETE /api/v1/users?name=<名字>`：返回 204。没有这个账号返回 404，`reason` 为 `user_not_found`。

- 名字放在查询参数里：账号的名字可以有 `/`，也可以是 `..`，放在路径里会被浏览器改掉。
- 不能删自己，不能改自己的角色，改自己的密码要用 `PUT /api/v1/auth/password`（要旧密码），否则返回 409，`reason` 为
  `own_account`。所以在界面上怎么改，都至少剩一个管理员。
- 改了马上生效：被改的人已经登录着时，令牌作废（第 2 节）。
- 账号文件读不了或者格式不对时返回 503，不会拿新的盖掉它。算密码哈希和登录排在一起，排队的太多返回 503，带 `Retry-After`。

### 3.27 拍照信号 `POST /api/v1/stations/{id}/trigger`

工位文件里相机的 `trigger` 为 `"command"` 的工位平时等着，收到一次信号才拍一张、检测一件。信号可以从这里给，也可以由 PLC 通过
Modbus TCP（`docs/io-plc-trigger.md`）或者 OPC UA（`docs/io-opcua.md`）给，规则都一样。

请求（`engineer`）不用带正文。收下了马上返回 200，不等拍完：

```json
{"station": "top", "trigger_id": 1287}
```

- `trigger_id`：这个信号的编号，服务启动以后从 1 往上数，几个工位一起数。这一件的 `cycle` 消息（4.3）带着它；没拍成时
  `trigger_missed` 消息带着它。收下的信号一定有其中一条，除非消息在慢客户端那里被丢掉（4.4）。
- 几台相机的工位，一个信号每台都拍一张，凑齐了算一件；有一台没有图，这一件就没拍成（`no_image`）。
- 一次只做一件，不排队。不能拍时返回 409，工位文件里没有这个工位返回 404：

| `reason` | 什么时候 |
|---|---|
| `not_running` | 没在运行，或者正在开始、停止 |
| `not_command` | 这个工位不是等信号拍照的（工位文件里相机的 `trigger`） |
| `not_ready` | 相机没连上（几台相机的工位，有一台没连上） |
| `busy` | 上一件还没做完 |

- 除了 `not_command`，被拒绝的也推 `trigger_missed`；运行中的还算进 `missed_triggers`（3.6）。
- 不用锁定，不写审计日志：一天能有几万次。

### 3.28 字模库 `/api/v1/fonts`

工位文件旁边 `fonts/` 目录里的字模文件，一个文件一种字体，`read.ocr_font` 读字时拿它比。文件名是 `<名>.json`，名字的规则见 3.17；直接拷进目录的
也认，不用登记。没装这个算子的电脑也有这一节的全部接口。

文件的格式（ARCHITECTURE.md 的“教字模读文字（read.ocr_font）”）：

```json
{
  "format": "openinspect.ocr_font",
  "version": 1,
  "name": "喷码机 3 号线",
  "glyphs": [
    {"char": "A", "pixels": ["00000000ffff00000000", "……共 28 行，每行 20 个"], "aspect": 0.72, "top": 0.0, "bottom": 1.0}
  ]
}
```

- `glyphs`：教过的样子，最多 5000 个，可以是空的；同一个字可以有几个。`char` 是一个字，不能是空格。
- `pixels`：28 行，每行 20 个小写十六进制数，`0` 是背景，`f` 是笔画。
- `aspect`：字的外接框的宽除以高，0.001~1000。`top`、`bottom`：外接框的上下边在行里的位置，0 是大写字母的顶，1 是底，-10~10，`bottom` 大于 `top`。

`GET /api/v1/fonts`（`viewer`），按修改时间从新到旧：

```json
{
  "fonts": [
    {
      "name": "喷码机 3 号线",
      "path": "C:/ProgramData/OpenInspect/fonts/喷码机 3 号线.json",
      "revision": "9f2c41d07a1e3b58",
      "glyphs": 52,
      "chars": ["-", "0", "1", "2"],
      "problem": null,
      "size_bytes": 40960,
      "time": "2026-12-25T10:30:00.000+08:00",
      "used_by": ["top"]
    }
  ]
}
```

- `path`：绝对路径。界面选字模文件时，和模型一样换算成相对流程文件所在目录的路径，写进 `font_path`。
- `glyphs`：一共几个样子。`chars`：教过哪些字，不重复，按 Unicode 码位排。
- `problem`：文件读不了、不合格式时为 `{"code", "message"}`，这时 `glyphs` 为 0，`chars` 为空数组；平时为 `null`。
- `used_by`：哪些工位保存着的流程在用它，找法同模型（3.18）。

`GET /api/v1/fonts/{名}`（`viewer`），返回头带 `ETag`：`{"font": { ...同上... }, "content": { ...文件内容... }}`。不合格式时 `content` 为 `null`。
不在时返回 404，`reason` 为 `font_not_found`。界面用它看教过的字，也用它把文件存到用户的电脑上。

`PUT /api/v1/fonts/{名}`（`engineer`）：整个文件换成新的，正文 `{"content": {...}}`。教字模、改错字、从别的电脑拿一个文件来都用它。不用先锁定，
靠版本号挡住两个人同时改：

- 换掉已有的：请求头带 `If-Match`，和文件现在的 `revision` 不同时返回 412，`reason` 为 `revision_mismatch`；文件不在了返回 404 `font_not_found`。
- 新建：带 `If-None-Match: *`，已有同名的（不分大小写）返回 412，`reason` 为 `file_exists`。
- 两个都没带：428，`reason` 为 `revision_required`。
- 名字不合规则返回 400 `bad_name`；`content` 不合格式返回 400，`reason` 为 `bad_font`，`message` 写明是第几个字的哪里不对。
- `content` 里的 `name` 由服务写成 `{名}`，请求里写什么都不管。
- 换掉之前把旧文件复制到数据目录的 `backups/`（同 3.4 第 5 步），写法也同 3.4：先写临时文件再改名。
- 运行中也可以存，不影响正在跑的流程，下次开始运行时才用新的。
- 返回 200，返回头带新的 `ETag`：`{"font": { ...同上... }, "backup": "backups/20261225_103000_123_font_喷码机 3 号线.json"}`，新建时 `backup` 为 `null`。

`DELETE /api/v1/fonts/{名}`（`engineer`）：返回 204；本来就不在也返回 204。还有工位的流程在用时返回 409，`reason` 为 `font_in_use`，
正文在 `error` 之外再带 `used_by`。删之前也先复制到 `backups/`。

字模文件存了、删了，WebSocket 推 `fonts_changed`（4.3）。

教字模时要看图上分出来的字：试跑（3.11）把节点的 `teach` 设成 `true`，它的 `glyphs` 输出就是这里 `glyphs` 的写法。

### 3.29 网页和接口的加密 `/api/v1/https`

默认不加密，升级以后和以前一样。打开以后，服务在另一个端口上多收 `https://`，和 `http://` 是同一个服务；从这台电脑自己用
`http://127.0.0.1` 打开总是能用，设错了也能在工控机上改回来。设置存在数据目录的 `https.json`，证书和私钥在 `https/` 里，只有系统、
管理员和运行服务的账号能读写。改了马上生效，不用重启服务，不影响检测。

`GET /api/v1/https`（`viewer`）：

```json
{
  "supported": true,
  "enabled": true,
  "port": 8643,
  "http": "redirect",
  "listen": "0.0.0.0",
  "running": true,
  "error": null,
  "certificate": {
    "source": "generated",
    "subject": "CN=AOI-01",
    "issuer": "CN=AOI-01",
    "self_signed": true,
    "names": ["AOI-01", "192.168.1.20", "localhost", "127.0.0.1", "::1"],
    "not_before": "2026-12-24T10:00:00.000+08:00",
    "not_after": "2036-12-22T10:00:00.000+08:00",
    "sha256": "7d4c0be1...91",
    "pem": "-----BEGIN CERTIFICATE-----\n..."
  },
  "suggested_names": ["AOI-01", "192.168.1.20"]
}
```

- `supported`：这个版本带不带加密（自己编译时没打开 `OI_WITH_OPENSSL` 就不带）。不带时 `certificate` 为 `null`，改设置和证书都
  返回 409，`reason` 为 `not_supported`；MES 的 `https://` 和 OPC UA 的加密也没有。
- `enabled`、`port`、`http`：设置。`http` 是打开加密以后别的电脑还能不能用 `http://`：`"allow"` 照样能用；`"redirect"` 只能用
  加密连接（3.10）。`"redirect"` 时加密的端口没起来，别的电脑也不能退回 `http://`；`https.json` 坏了
  读不出来时按 `"redirect"` 处理。
- `listen`：服务监听的地址（启动参数），两个端口一样。为 `127.0.0.1` 时别的电脑连不上，加密不加密都没有用。
- `running`：加密的端口现在能不能连。`error`：没起来的原因（端口被占用、设置或证书文件坏了），正常时为 `null`，每 5 秒再试。
- `certificate`：现在用的证书，还没有时为 `null`。`source` 是 `generated`（服务自己生成的）或 `imported`。`names` 是证书上写的主机名和
  地址，浏览器地址栏里的要在里面才不报“名字不对”。`sha256` 是整张证书的 SHA-256，64 个小写的十六进制字符，不带冒号，和浏览器、别的工具里显示的指纹是同一个。`pem` 可以存成 `.crt`
  文件，在别的电脑上装成信任的证书。私钥不给出来。
- `suggested_names`：这台电脑现在的计算机名、IP 地址和启动参数允许的主机名，生成证书时默认用它们。

`PUT /api/v1/https`（`admin`），三个字段都要写：

```json
{"enabled": true, "port": 8643, "http": "allow"}
```

- 返回 200，正文同 `GET`。还没有证书时打开，先按 `suggested_names` 生成一张。
- `port` 1~65535，不能和 `http://` 的端口一样，否则返回 400。端口被占用不算保存失败，看 `error`。
- 改了设置或者换了证书，WebSocket 推 `config_changed`（4.3）。
- 关掉或者换端口时，从旧端口连着的（包括发这个请求的）在应答发出去以后断开。

`POST /api/v1/https/certificate`（`admin`），换一张证书，三种写法选一种：

```json
{"generate": {"names": ["AOI-01", "192.168.1.20"]}}
```

```json
{"import": {"certificate": "-----BEGIN CERTIFICATE-----\n...", "private_key": "-----BEGIN PRIVATE KEY-----\n...", "password": ""}}
```

```json
{"import": {"pkcs12": "<.pfx 或 .p12 文件的 Base64>", "password": "********"}}
```

- 返回 200，正文同 `GET`。新的连接马上用新证书，已经连着的不断。换下来的证书和私钥不留。
- `generate`：自签名，10 年，RSA 3072 位。`names` 1~50 个主机名或 IP 地址，不写时用 `suggested_names`；`localhost`、`127.0.0.1`、`::1` 总会
  加上。
- `import`：`certificate` 里第一张是服务器的证书，后面可以跟中间证书。私钥支持 RSA（2048 位以上）和 ECDSA。没有密码时 `password`
  不写或者为空字符串。
- 不行时返回 400，原来的证书不变，`reason` 为：`bad_certificate`（看不懂，或者不能给服务器用）、`bad_password`（密码不对，或者要密码）、
  `key_mismatch`（私钥和证书不是一对）、`certificate_expired`（过期了，或者还没到生效时间）、`bad_names`。

### 3.30 改参数 `PUT /api/v1/stations/{id}/flow/params`

只改流程里几个参数的值，例如判定的上下限、分数的阈值。**运行中也能改，不用停，下一件开始生效**，同时存进流程文件，下次开始运行还是新的值。
加减节点、改连线还是用 3.5，要先停止运行。

`engineer`，要先锁定这个流程（3.7），请求头带 `If-Match`（3.5 的 `revision`）：

```json
{"changes": [{"node": "gauge", "param": "upper", "value": 12.08}, {"node": "detect", "param": "score_threshold", "value": null}]}
```

- `changes`：1~200 项，同一个参数只能写一次。`value` 的类型同流程文件里的写法；`null` 表示从文件里去掉这个参数，用默认值。

返回 200，返回头带新的 `ETag`：

```json
{"revision": "1c9a7f3e5b2d4068", "backup": "backups/20261225_101500_456_flow_top.json", "shared_with": ["side"], "applied": [{"station": "top", "from_seq": 36013}, {"station": "side", "from_seq": 35877}]}
```

- `applied`：正在运行的、用这个流程文件的每个工位，从第几件（`cycle` 消息的 `seq`）起用新参数。返回时已经换好了：正在做的那一件用旧参数
  做完，后面的都用新的。没在运行时为空数组。
- 值和文件里的完全一样时什么都不做：`revision` 不变，`backup` 为 `null`，`applied` 为空数组，不写审计日志。

检查和执行的顺序。第 7 步以前出错时，文件和正在跑的检测都没有变：

1. 正在停止：409，`reason` 为 `stopping`，停完再改。正在开始运行时等它开始完。
2. 锁和版本，同 3.4 的第 2、3 步。
3. `changes` 写得不对，节点不在流程里，或者算子没有这个参数：400。
4. 正在运行时，参数的 `needs_stop`（3.2）为 `true`：409，`reason` 为 `needs_stop`。
5. 正在运行时，流程文件和正在跑的不一样（`flow_revision` 和文件的 `revision` 不同）：409，`reason` 为 `flow_file_changed`，要停止再开始
   运行才能改。节点是 Python 算子，它的脚本在开始运行以后改过、删了：409，`reason` 为 `operator_changed`，同样要停止再开始运行，
   免得改一个数就悄悄换上了新的代码。
6. 按新的值加载，不通过时返回它的错误码（多为 400）。正在运行时只重新建改了参数的节点，别的节点不动：模型不重新加载，和 PLC 的连接不断。
   改了参数的节点会重新读它用的文件（模板、标定、字模）。没在运行时整个加载一遍，同 3.5。
7. 备份旧文件、写新文件，同 3.4 的第 5 步。
8. 换到每个正在运行的工位上。
9. 写审计日志 `flow.params`，WebSocket 推 `config_changed`（`what` 为 `flow`，带 `applied`）。

能对应到节点、参数的错误，`error` 里带 `node`、`param`，界面拿它标出是哪一个：

```json
{"error": {"code": "FailedPrecondition", "reason": "needs_stop", "message": "parameter 'model_path' of node 'detect' can only be changed while stopped", "node": "detect", "param": "model_path"}}
```

审计日志里每个参数写旧值和新值，文件里没写的是 `null`（用默认值）；文字超过 200 字节的截掉：

```json
{"action": "flow.params", "target": "top", "result": "ok", "detail": {"path": "D:/line1/flows/top.json", "shared_with": ["side"], "changes": [{"node": "gauge", "param": "upper", "old": 12.05, "new": 12.08}], "applied": [{"station": "top", "from_seq": 36013}], "old_revision": "5d1e0c7b2a9f4e83", "new_revision": "1c9a7f3e5b2d4068", "backup": "backups/20261225_101500_456_flow_top.json"}}
```

### 3.31 调曝光 `/api/v1/stations/{id}/camera/tune`

停着的时候打开工位的一台相机，一边拍一边改曝光和增益，看着图调。这里只改相机里现在的值，**不改工位文件**：调好以后客户端把值写进工位文件里
相机的 `features`，用 3.4 存，下次开始运行就用它。没存就放开时，相机改回调之前的值。

`POST /api/v1/stations/top/camera/tune`（`engineer`），正文可以不带；几台相机的工位用 `{"input": "side"}` 选哪一台，不带时是主相机。
返回 200：

```json
{
  "id": "8c1f0a9e3b7d4c2a8e6f0b1d9c3a7e52",
  "station": "top",
  "idle_sec": 30,
  "exposure": {"feature": "ExposureTime", "value": 5000.0, "min": 20.0, "max": 1000000.0, "step": 1.0, "unit": "us", "auto_feature": "ExposureAuto", "auto": "Off"},
  "gain": {"feature": "Gain", "value": 0.0, "min": 0.0, "max": 24.0, "step": 0.0, "unit": "dB", "auto_feature": "GainAuto", "auto": "Continuous"}
}
```

- 按磁盘上现在的工位文件打开相机、按顺序设 `features`（同开始运行），再设成软件触发，不管工位平时是哪种拍照方式。
- `id`：这一次的编号，不透明的字符串，后面的请求都带上它。几台相机的工位多一个 `input`，是哪台相机。
- `exposure`、`gain`：相机没有这一项时为 `null`。
  - `feature`：这台相机用的特性名，存进 `features` 时用它。曝光依次找 `ExposureTime`、`ExposureTimeAbs`、`ExposureTimeRaw`，增益依次找
    `Gain`、`GainAbs`、`GainRaw`，用第一个有的：老的网口相机用后面的名字。`ExposureTime` 和 `ExposureTimeAbs` 的单位都是微秒。
  - `value`：现在的值。`min`、`max`、`step`、`unit` 同 `CameraFeatureRange`，相机没写明上限、下限时是 `null`，`step` 为 0 表示连续。
  - `auto_feature`、`auto`：管自动曝光、自动增益的特性名和现在的值（`Off`、`Once`、`Continuous`），相机没有时都是 `null`。`auto` 不是
    `Off` 时相机自己在调，`value` 每一张都会变。
- 同一时间整个服务只调一台相机。别人正在调时返回 409，`reason` 为 `busy`，`message` 里有是谁；自己（同一个令牌）正在调的那台先放开，再打开新的。
- 正在运行（包括正在开始、正在停止）：409，`reason` 为 `running`。工位文件有错：409 `station_file_invalid`。没有这台相机（`input` 不对）：
  404，`reason` 为 `input_not_found`。相机打不开、设参数失败、不能软件触发：返回那个错误码，`message` 写明原因。

`PUT .../tune/{编号}`：`{"exposure": 8000, "gain": 6.5}`，可以只写一个。自动的先关掉（`Off`），再设值；值按 `step` 取最近的。返回 200，
正文同上，是相机实际用的值，可能和要的差一点。超出 `min`、`max`，或者相机没有这一项：400，什么都没改。
相机现在不让改（例如曝光由触发信号的宽度决定）：409，`message` 写明原因。

`POST .../tune/{编号}/shot?max_side=1024`：先丢掉没人要的旧图，叫相机拍一张，返回二进制（第 5 节），`type` 为 `image`，`max_side` 同 3.8。
头里没有 `seq`、`frame_id`，多一个 `tune`：

```json
{"type": "image", "station": "top", "tune": {"exposure": 8000.0, "gain": 6.5, "mean": 0.42, "saturated": 0.013}, "x": 0, "y": 0, "width": 612, "height": 512, "channels": 1, "depth": "u8", "source_width": 2448, "source_height": 2048}
```

- `exposure`、`gain`：拍完这一张时相机里的值，没有这一项时为 `null`。
- `mean`：原图的平均亮度，0~1。`saturated`：原图里过曝的像素占多少，0~1；有一个通道到了最亮就算（U16 为 65472 以上，这样 10 位、12 位的
  相机也认得出）。
- 要连续看就一张接一张地要。想要的图比曝光加传图的时间长很多还没来：504，`reason` 为 `no_image`，可以再要。

`DELETE .../tune/{编号}`：把曝光、增益和触发改回调之前的样子，放开相机，返回 204；这一次已经不在了也返回 204。

- 编号不对，或者已经放开了：404，`reason` 为 `tune_gone`。下面几种情况服务自己放开，做的事同 `DELETE`：`idle_sec` 秒没有请求（网页关掉了）、
  开始运行（不用等调的人）、服务退出。拍的时候相机断开：503，`reason` 为 `camera_lost`，这一次也没有了。

### 3.32 Python 算子 `/api/v1/python`

用户用 Python 写的检测算子。工位文件旁边 `python/` 目录里的一个 `.py` 文件就是一个算子，算子名是 `python.<文件名>`；直接拷进目录的，下次服务启动
时也认。脚本写什么见 `docs/tasks/045-python-operators.md` 的“脚本长什么样”。

服务启动时、存脚本时，在单独的进程里读出每个脚本声明的名字、端口和参数，登记进注册表（3.2）。之后它和别的算子一样：流程编辑器里拖进去、
填参数、试跑（3.11）、批量重跑（3.14）、运行中改参数（3.30）。每个 Python 算子都多一个参数 `timeout_ms`（默认 2000）：一次超过这么久就结束
它的进程，这一件算出错。

`GET /api/v1/python`（`viewer`）：

```json
{
  "state": "ready",
  "error": null,
  "versions": {"python": "3.12.16", "numpy": "2.5.5", "opencv": "5.1.0"},
  "dir": "C:/ProgramData/OpenInspect/python",
  "operators": [
    {
      "name": "dark_spots",
      "op": "python.dark_spots",
      "label": "数黑点",
      "revision": "9f2c41d07a1e3b58",
      "problem": null,
      "size_bytes": 1240,
      "time": "2026-12-26T10:30:00.000+08:00",
      "used_by": ["top"],
      "running_old": []
    }
  ],
  "packages": [{"name": "scikit-image", "version": "0.26.0", "file": "scikit_image-0.26.0-cp312-cp312-win_amd64.whl", "size_bytes": 12582912}]
}
```

- `state`：`ready` 能用；`unavailable` 安装时没勾“Python 算子”；`broken` 运行环境起不来，原因在 `error`（`{"code", "message"}`），要重新装软件。
  不是 `ready` 时脚本照样列出来，但是不在注册表里，`versions` 为空对象，用到它们的流程加载时报算子不存在。
- `operators` 按名字排。`problem` 平时为 `null`，不能用或者用的不是现在这个文件时为 `{"code", "message", "line"}`，`line` 是第几行，不知道时为
  `null`。`code`：`bad_script` 脚本有错、文件名不合规则、许可证不许可，没登记上，`label` 为空字符串；`not_loaded` 服务启动以后在外面拷进来、
  改过的，要重启服务、在界面上再存一次或者装删一次包才用上，在这以前注册表里没有它，或者还是原来的。
- `used_by`：哪些工位保存着的流程在用它。`running_old`：正在运行、用的还是改以前的脚本的工位，停止再开始运行就换成新的。
- `packages`：管理员另外装的包，软件自带的不列。

`GET /api/v1/python/operators/{名}`（`engineer`），返回头带 `ETag`：`{"operator": { ...同上... }, "source": "import cv2\n..."}`。不在时返回 404，
`reason` 为 `operator_not_found`。不是 UTF-8 的文件 `source` 为 `null`。

`PUT /api/v1/python/operators/{名}`（`admin`）：新建，或者整个换掉，正文 `{"source": "..."}`，最大 1 MiB。

- 名字是小写字母开头的小写字母、数字、下划线，最多 48 个字符，不能是 Python 的关键字，不合规则返回 400，`reason` 为 `bad_name`。
- 版本号的规矩同字模（3.28）：换掉带 `If-Match`，新建带 `If-None-Match: *`，`reason` 也一样。
- 先检查再存：在单独的进程里读一遍脚本，最多等 60 秒。语法错误、导入失败、端口或参数声明得不对，返回 400，`reason` 为 `bad_script`，
  `error` 里带 `line` 和 `traceback`（Python 的完整报错），文件不变。只运行脚本最外层的代码，不运行 `init()`、`run()`。
- `state` 不是 `ready` 时查不了，返回 409，`reason` 为 `python_unavailable`。
- 换掉之前把旧文件复制到数据目录的 `backups/`，写法同 3.4。
- 运行中也可以存。正在跑的流程接着用原来的脚本，下次开始运行时才用新的；试跑马上用新的。
- 返回 200，返回头带新的 `ETag`：`{"operator": { ...同上... }, "backup": "backups/20261226_103000_123_python_dark_spots.py", "interface_changed": false}`，
  新建时 `backup` 为 `null`。`interface_changed`：换掉的和原来的端口或者参数不一样（原来的有错、没法比时也算），`used_by` 里的流程要打开看一眼
  还对不对。

`DELETE /api/v1/python/operators/{名}`（`admin`）：返回 204；本来就不在也返回 204。还有工位的流程在用时返回 409，`reason` 为
`operator_in_use`，正文在 `error` 之外再带 `used_by`。删之前也先复制到 `backups/`。

`GET /api/v1/python/operators/{名}/log?tail=200`（`engineer`）：脚本 `print()` 出来的和每次报错的完整信息，最后几行（1~2000，默认 200），
`{"lines": ["..."], "truncated": true}`。试跑、批量重跑、正式运行都写在同一个日志里，每行带时间。

`POST /api/v1/python/packages`（`admin`）：装脚本要用的别的包。工控机多半不上网，所以收的是 `.whl` 文件，在能上网的电脑上从 pypi.org 下好，
按 3.17 传上来：

```json
{"uploads": ["8c1f4be27a905d36", "0d7b61f3c2a84e95"]}
```

- 几个一起装，要么都装上，要么都不装。已经装着的同名包换成新的。
- 不是 `.whl`、和这个 Python 或者系统对不上、想换掉软件自带的包：400，`reason` 为 `bad_package`。
- 还缺别的包：409，`reason` 为 `missing_packages`，`error` 里带 `missing`，例如 `["scipy>=1.14"]`，什么都没装，补上一起再传。
- 装的时候等它装完才返回 200，正文同 `GET /api/v1/python`。已经在跑的进程接着用原来的包，下次开始运行、试跑时用新的。
- 装完、删完把全部脚本重新读一遍：原来缺包没登记上的，装好就能用了；在外面改过、`not_loaded` 的也一起用上。
- 装什么包、许可证允不允许，由装的人负责。

`DELETE /api/v1/python/packages/{包名}`（`admin`）：返回 204；本来就没装也返回 204。装着的别的包要用它时返回 409，`reason` 为
`package_in_use`，`error` 里带 `needed_by`。软件自带的删不了，返回 400 `bad_package`。

脚本存了、删了，包装了、删了，WebSocket 推 `python_changed`（4.3）。

## 4. WebSocket `GET /api/v1/events`

- 地址 `ws://<主机>:<端口>/api/v1/events`。同时最多 8 个连接，再多的在握手前返回 503，`reason` 为 `too_many_connections`。
- 服务发的文本消息是 JSON 对象，都有 `type` 字段；二进制消息是图像（第 5 节）。
- 客户端只发文本 JSON，每条最多 64 KiB。
- 服务每 30 秒发一次 ping（浏览器会自动回 pong），连续 2 次没回就断开。

关闭码：

| 关闭码 | 什么时候 |
|---|---|
| 1001 | 服务退出 |
| 4400 | 连上 5 秒内没发 `hello`，或者第一条不是合法的 `hello` |
| 4401 | 别的电脑来的没带令牌；令牌不对或过期；连接期间令牌过期、退出登录或作废 |
| 4429 | 客户端收得太慢，发送队列里全是不能丢的消息（4.4） |

### 4.1 hello 和 welcome

连上后客户端先发 `hello`：

```json
{"type": "hello", "token": "q3ZlUvUj6cB0yJm1oTZp8bW4ka9xG2nPcHq7RrLsYtE", "subscribe": {"stations": ["top"], "preview": {"max_side": 1024, "max_fps": 10}}}
```

- `token`：登录拿到的令牌；本机不登录时写 `null` 或者不写。
- `subscribe`：可选，内容同 4.2 的 `subscribe` 消息；不写时订阅全部工位的结果和统计、不要预览图。

服务回 `welcome`，带上当前的运行状态和锁，之后的变化都靠推送：

```json
{"type": "welcome", "api_version": 1, "user": "zhang", "role": "engineer", "server_time": "2026-12-10T13:00:00.000+08:00", "run": {"state": "running", "...": "同 GET /api/v1/run"}, "locks": []}
```

### 4.2 客户端发的消息

`subscribe`：整个替换现在的订阅，没写的字段用默认值。

```json
{"type": "subscribe", "stations": ["top", "side"], "results": true, "stats": true, "preview": {"max_side": 1024, "max_fps": 10}}
```

| 字段 | 默认值 | 说明 |
|---|---|---|
| `stations` | 全部工位 | 订阅哪些工位的 `cycle`、`trigger_missed`、`camera` 消息和预览图；工位文件里没有的 ID 忽略 |
| `results` | `true` | 要不要 `cycle` 消息 |
| `stats` | `true` | 要不要 `stats` 消息 |
| `preview.max_side` | 0 | 预览图的长边最多多少像素（16~4096）；0 表示不要预览图 |
| `preview.max_fps` | 10 | 每个工位每秒最多几件的预览图（0.1~30）。几台相机的工位，一件每台相机各一张，要么都发，要么都不发 |

`trigger_missed` 按 `results` 订阅。`run_state`、`config_changed`、`lock`、`replay`、`models_changed`、`python_changed`、`training_job`、`dropped` 不用订阅，总会发。看不懂的消息服务回一条
`{"type": "error", "code": "InvalidArgument", "message": "..."}`，连接不断。

### 4.3 服务推的消息

`run_state`：运行状态变了（开始、开始完成、开始失败、停止）。开始失败时 `state` 回到 `stopped`，`error` 为
`{"code": ..., "message": ...}`，平时为 `null`。

```json
{"type": "run_state", "time": "2026-12-10T08:00:05.120+08:00", "state": "running", "by": "zhang", "error": null}
```

`camera`：相机事件。`event` 取 `waiting`、`connected`、`disconnected`、`reconnect_error`，对应
`CameraEventKind`；`is_reconnect` 只对 `connected` 有意义，`true` 表示断线后重新连上。

```json
{"type": "camera", "time": "2026-12-10T09:12:00.500+08:00", "station": "top", "event": "disconnected", "is_reconnect": false, "message": "grab: camera not responding", "station_state": "reconnecting"}
```

几台相机的工位多一个 `input`，是哪台相机；`station_state` 是整个工位的（3.6）。

`cycle`：每件的结果。

```json
{
  "type": "cycle",
  "time": "2026-12-10T09:00:05.320+08:00",
  "station": "top",
  "seq": 36012,
  "frame_id": 88213,
  "part_id": "SN20261210-0815",
  "trigger_id": null,
  "outcome": "fail",
  "error": null,
  "flow_ms": 35.2,
  "latency_ms": 48.1,
  "outputs": {
    "locate.pose": {"type": "Pose2D", "value": {"x_px": 1224.312, "y_px": 1018.774, "angle_deg": -0.452, "scale": 1.0, "score": 0.973, "has_physical": false, "x_mm": null, "y_mm": null}},
    "gauge.measurements": {"type": "std::vector<Measurement>", "value": [{"name": "width", "value": 12.071, "unit": "mm", "lower": 11.95, "upper": 12.05, "verdict": "fail"}]}
  }
}
```

- `time` 是流程跑完的时间。`seq` 是这个工位从 1 开始连续的检测序号，客户端看到跳号说明中间的结果被丢了（4.4）。
  `frame_id` 是相机帧号，0 表示相机不提供。
- `part_id`：这一件的工件编号（3.15），外面没给、图上也没读到时为 `null`。
- `trigger_id`：是哪个拍照信号拍的（3.27）；不是等信号拍照的工位为 `null`。
- `outcome`：`pass`、`fail`、`none`（没有 PASS、FAIL 的测量）、`error`（流程出错，原因在 `error`，这时
  `outputs` 可能不全或者为空）。总判定的规则同 `oi_cli live`。
- `flow_ms`、`latency_ms` 同 `CycleResult`。
- `images`：几台相机的工位才有，同 3.8 的 `images`。
- `outputs`：流程的输出（流程 JSON 的 `outputs`，没写时为全部节点的全部输出端口），键是 `<节点ID>.<端口名>`，
  写法见第 6 节。

`trigger_missed`：一个拍照信号（3.27）没拍成，不管信号从哪来。`trigger_id`：信号收下了、后来没拍成时是它的编号；当场被拒绝的
为 `null`。`reason`：`not_running`（没在运行）、`not_ready`（相机没连上，或者拍的时候断开了、停止了运行）、`busy`（上一件还没做完）、
`no_image`（拍了，但是没收到图）。

```json
{"type": "trigger_missed", "time": "2026-12-10T09:00:05.320+08:00", "station": "top", "trigger_id": null, "reason": "busy"}
```

几台相机的工位：图没凑齐的件不检测，也推一条，`reason` 为 `no_image`，多一个 `missing`，是没有图的相机，例如 `["side"]`；别的 `reason`
时是空数组。接线触发的工位也会有（`trigger_id` 为 `null`），一台相机的工位只有等信号拍照的才有。

`stats`：运行中每秒一次，`interval` 是上一秒的统计，`total` 是全程统计，字段同 3.6 的 `total`。

```json
{"type": "stats", "time": "2026-12-10T09:00:06.000+08:00", "stations": [{"id": "top", "state": "running", "interval": {"elapsed_sec": 1.0, "cycles": 10, "...": "同 total"}, "total": {"elapsed_sec": 3601.0, "...": "..."}}]}
```

`config_changed`：工位文件、流程或者对接设置（3.16）被替换了，或者新建了流程文件。`what` 为 `station_file`、`integration`、`https`（3.29）
时 `stations` 为空数组；`https` 时 `revision` 为 `null`。`what` 为 `flow` 时多一个 `applied`：运行中改了参数（3.30）时同它的返回，
别的时候为空数组。

```json
{"type": "config_changed", "time": "2026-12-10T13:10:00.456+08:00", "what": "flow", "stations": ["top", "side"], "revision": "1c9a7f3e5b2d4068", "applied": [], "by": "zhang"}
```

`lock`：锁的变化（锁定、解锁、过期、被管理员解开），`lock` 为 `null` 表示解开了；续期不推。

```json
{"type": "lock", "time": "2026-12-10T13:00:00.000+08:00", "target": "flow", "path": "D:/OpenInspect/line1/flows/top.json", "stations": ["top", "side"], "lock": {"user": "zhang", "...": "同 3.7"}}
```

`replay`：批量重跑的进度（3.14），`replay` 同 `POST` 返回的对象（不带 `results`）。跑的时候每个连接每秒最多 5 条，
状态变了（跑完、取消、失败）一定推一条。

```json
{"type": "replay", "time": "2026-12-10T14:05:03.000+08:00", "replay": {"id": 7, "station": "top", "state": "running", "total": 120, "done": 37, "skipped": 3, "changed": 5, "errors": 0, "started_at": "2026-12-10T14:05:00.000+08:00", "finished_at": null, "error": null}}
```

`models_changed`：模型库（3.18）里多了、少了一个模型。`change` 为 `added` 或 `deleted`；直接在磁盘上改的不推。

```json
{"type": "models_changed", "time": "2026-12-24T12:30:00.000+08:00", "model": "零件A-第3版", "change": "added", "by": "zhang"}
```

`fonts_changed`：字模库（3.28）里存了、删了一个字模文件。`change` 为 `saved` 或 `deleted`；直接在磁盘上改的不推。

```json
{"type": "fonts_changed", "time": "2026-12-25T10:30:00.000+08:00", "font": "喷码机 3 号线", "change": "saved", "by": "zhang"}
```

`python_changed`：Python 算子（3.32）变了，注册表（3.2）也跟着变了。`change` 为 `saved`、`deleted`（`operator` 是哪个）或 `packages`（装、删了包，
`operator` 为 `null`）；直接在磁盘上改的不推。

```json
{"type": "python_changed", "time": "2026-12-26T10:30:00.000+08:00", "operator": "dark_spots", "change": "saved", "by": "admin"}
```

`training_job`：训练任务的进度（3.22），`job` 同列表里的任务对象（不带 `history`）。每个连接每秒最多一条，状态变了一定推一条。
训练每跑完一轮，`epoch_result` 是 `history` 里新加的那一条，平时为 `null`。

```json
{"type": "training_job", "time": "2026-12-24T10:52:00.000+08:00", "job": {"id": 12, "kind": "train", "state": "running", "...": "同 3.22"}, "epoch_result": {"epoch": 37, "loss": 3.8, "val_ap50": 0.88}}
```

`acceleration`：显卡加速（3.25）的状态变了，`acceleration` 同 `GET /api/v1/acceleration`。

```json
{"type": "acceleration", "time": "2026-12-24T10:10:00.000+08:00", "acceleration": {"state": "on", "...": "同 3.25"}, "by": "admin"}
```

`acceleration_check`：显卡检查（3.25）的进度，`check` 同检查对象。每个连接每秒最多一条，换步骤、做完一定推一条。

```json
{"type": "acceleration_check", "time": "2026-12-24T10:05:30.000+08:00", "check": {"id": 3, "state": "running", "...": "同 3.25"}}
```

`dropped`：这个连接有消息被丢掉了，最多每秒一条，数字是上一条 `dropped` 以后丢掉的条数。

```json
{"type": "dropped", "time": "2026-12-10T09:00:07.000+08:00", "previews": 12, "cycles": 0}
```

### 4.4 慢客户端

- 工位线程只把结果放进服务内部有上限的队列，转 JSON、缩图、发送都在别的线程，工位线程从不等客户端。
- 每个连接一个发送队列，最多 64 条或者 32 MiB，先到哪个算哪个。
- 预览图每个工位最多排一件的（几台相机的工位是每台相机一张）：新的来了，还没发出去的旧的直接换掉（按张计入 `dropped.previews`），
  所以客户端收得慢时预览图自动降帧。
- 队列满了先丢预览图，再丢最旧的 `cycle` 或 `trigger_missed` 消息（计入 `dropped.cycles`）。其它消息不丢；队列里全是
  不能丢的消息还是满的，服务用关闭码 4429 断开这个连接，不影响别的连接。
- 一件的预览图在同一 `seq` 的 `cycle` 消息之后发，界面可以按 `seq` 把结果画在图上。

## 5. 图像的二进制格式

WebSocket 的预览图和 HTTP 的 `.../image`、`.../region` 用同一种格式，多字节的数一律是小端。

| 字节 | 内容 |
|---|---|
| 0~3 | 魔数，ASCII `OIIM`（`0x4F 0x49 0x49 0x4D`） |
| 4~7 | uint32：头 JSON 的字节数 N，含末尾补齐的空格 |
| 8 ~ 8+N−1 | 头 JSON（UTF-8），末尾用空格（`0x20`）补齐，使 8+N 是 8 的倍数 |
| 8+N 起 | 像素数据，到消息末尾 |

头 JSON：

```json
{"type": "preview", "station": "top", "seq": 36012, "frame_id": 88213, "x": 0, "y": 0, "width": 612, "height": 512, "channels": 1, "depth": "u8", "source_width": 2448, "source_height": 2048}
```

| 字段 | 说明 |
|---|---|
| `type` | `preview`：WebSocket 推的预览图；`image`：HTTP 取的整张缩小图；`region`：HTTP 取的原图局部 |
| `station`、`seq`、`frame_id` | 哪个工位的哪一件，同 `cycle` 消息 |
| `input` | 几台相机的工位才有：是哪台相机的图 |
| `sample` | 样图的 `image`、`region`（3.12）：样图编号，这时没有 `station`、`seq`、`frame_id` |
| `tune` | 调曝光时拍的 `image`（3.31）：曝光、增益和亮度，这时没有 `seq`、`frame_id` |
| `record` | 运行记录的 `image`、`region`（3.13）：记录编号，`station`、`seq`、`frame_id` 同这条记录 |
| `x`、`y` | 这块的左上角在原图里的位置（原图像素）；`preview`、`image` 为 0 |
| `width`、`height` | 这块像素的宽和高 |
| `channels` | 1 为灰度；3 为彩色，每个像素按 B、G、R 排（同 `oi::Image`） |
| `depth` | `u8`、`u16` 或 `f32`；`preview` 和 `image` 总是 `u8` |
| `source_width`、`source_height` | 原图的宽和高。`preview`、`image` 缩小的倍数按下面的规则从头里算，不是 `width / source_width` |

像素从上到下逐行排，每行从左到右，一个像素的各通道挨着放，行和行之间没有填充：每行
`width × channels × 样本字节数`（u8 为 1，u16 为 2，f32 为 4）字节，一共 `height` 行，消息总长正好是
8 + N + 像素字节数。像素从 8 的倍数的位置开始，JavaScript 可以直接在 `ArrayBuffer` 上建 `Uint16Array`、`Float32Array`。
头 JSON 末尾补的空格是合法的 JSON 空白，N 个字节可以整个交给 JSON 解析器。

`preview` 和 `image` 的缩小和换 8 位：

- 取最小的整数 k，使 `max(宽, 高) / k` 向上取整后不超过 `max_side`；每 k × k 个像素取平均成一个像素
  （右边、下边不满 k 的按实际个数平均），结果的宽高是原图宽高除以 k 向上取整。原图本来就不超过 `max_side` 时 k 为 1。
- 客户端从头里算回 k：k = ⌈max(`source_width`, `source_height`) ÷ max(`width`, `height`)⌉（向上取整），算出来的
  就是上面取的 k。缩小图的像素 (i, j) 是原图 x 在 [i·k, (i+1)·k)、y 在 [j·k, (j+1)·k) 里的像素的平均，原图坐标 =
  缩小图坐标 × k。原图的宽或高不是 k 的倍数时，最右一列、最下一行只盖住剩下的不满 k 个像素，`width / source_width`
  比 1/k 大一点，按它换算坐标会越往右下偏得越多。
- 先平均，再换成 8 位：U16 取高 8 位（右移 8 位；相机的 16 位图已经左移到高位，见 ARCHITECTURE.md 的“相机”）；
  F32 把 0~1 映射到 0~255，超出的截断，NaN 当 0。
- 4 通道（B、G、R、A）的图丢掉 A，变成 3 通道。

## 6. 流程输出的 JSON 写法

每个输出写成 `{"type": <端口类型>, "value": <值>}`，`type` 的写法同 `PortDef::type`。

| 类型 | `value` 的例子和说明 |
|---|---|
| `bool` | `true` |
| `std::int64_t` | `42`。JavaScript 只能精确表示绝对值不超过 2^53 的整数 |
| `double` | `0.125`。NaN 和无穷大写成 `null` |
| `std::string` | `"OK"`。不合法的 UTF-8 字节换成 U+FFFD |
| `Image` | `{"width": 2448, "height": 2048, "channels": 1, "depth": "u16"}`，只给尺寸，像素走第 5 节 |
| `Region` | 见下 |
| `Pose2D`、`std::vector<Pose2D>` | 见下；数组就是对象的数组，下同 |
| `std::vector<Detection>` | 见下 |
| `std::vector<Measurement>` | 见下 |
| `AnomalyResult` | 见下 |
| `std::vector<Line2D>`、`std::vector<Circle2D>` | 见下 |

几台相机的工位，每个输出多一个 `input`：它的坐标是哪台相机的图上的，界面只画在这张图上：

```json
{"locate_side.poses": {"type": "std::vector<Pose2D>", "value": ["..."], "input": "side"}}
```

- 服务按流程的连线算：节点有图像输入时，看这些图像从哪个流程输入来（经过预处理算子也算，例如 `input.side` → 去畸变 → 定位）；没有图像
  输入时（例如 `judge.detections`、几何测量），看它的全部输入。都来自同一台相机时是那台相机，来自几台或者哪台都不是时为 `null`，不画。
- 运行记录里的 `outputs` 也带着它，流程后来改了，旧记录照样画得对。

通用规则：点写成 `{"x": ..., "y": ...}`；角度都是度，在图像上看逆时针为正（同 `Pose2D::angle_deg`）；
`has_physical` 为 `false` 时毫米字段为 `null`；`float` 字段（`confidence`、`AnomalyResult::score`）转成 double 写，
可能多出几位小数（例如 `0.9100000262260437`），显示时自己取位数。

`Region`，`kind` 取 `rect`、`rotated_rect`、`polygon`、`mask`，只写这种区域用到的字段（`rect` 的 `angle_deg` 为 0）：

```json
{"kind": "rotated_rect", "cx": 640.5, "cy": 480.25, "width": 200.0, "height": 80.0, "angle_deg": 12.5}
{"kind": "polygon", "points": [{"x": 10.0, "y": 20.0}, {"x": 110.0, "y": 20.0}, {"x": 60.0, "y": 95.5}]}
{"kind": "mask", "mask": {"width": 2448, "height": 2048, "channels": 1, "depth": "u8"}}
```

掩膜（`Region` 的 `mask`、`Detection` 的 `mask`）版本 1 只给尺寸（`Detection` 的还有位置），不给像素。

`Pose2D`：

```json
{"x_px": 1224.312, "y_px": 1018.774, "angle_deg": -0.452, "scale": 1.0, "score": 0.973, "has_physical": true, "x_mm": 61.216, "y_mm": 50.939}
```

`std::vector<Pose2D>`（找到几个就有几个，没找到是空数组）：

```json
[{"x_px": 410.5, "y_px": 300.25, "angle_deg": 90.0, "scale": 1.0, "score": 0.91, "has_physical": false, "x_mm": null, "y_mm": null}]
```

`std::vector<Detection>`，没做分割时 `mask` 为 `null`：

```json
[{"class_id": 2, "class_name": "scratch", "confidence": 0.9100000262260437, "box": {"kind": "rect", "cx": 300.0, "cy": 220.0, "width": 40.0, "height": 18.0, "angle_deg": 0.0}, "mask": null, "contours": []}]
```

做了分割时，`mask` 是截取下来的那一块，`x`、`y` 是它左上角的像素在原图里的列、行；`contours` 是原图坐标的轮廓：

```json
[{"class_id": 2, "class_name": "scratch", "confidence": 0.875, "box": {"kind": "rect", "cx": 300.0, "cy": 220.0, "width": 40.0, "height": 18.0, "angle_deg": 0.0}, "mask": {"x": 281, "y": 212, "width": 39, "height": 17, "channels": 1, "depth": "u8"}, "contours": [[281, 214, 300, 212, 319, 220.5, 298, 228]]}]
```

- 一条轮廓写成一个平铺的数组 `[x1, y1, x2, y2, ...]`，不用 `{"x", "y"}`：每件的结果都存进运行记录，这样省一半以上。
  坐标保留到 0.1 像素，是整数时写成整数。首尾两点不重复，至少 3 个点。
- 外轮廓和孔都在 `contours` 里，不分先后，填充时用奇偶规则。
- 没做分割，或者没有目标像素时，`mask` 为 `null`，`contours` 为 `[]`。以前存的运行记录里没有 `contours` 和
  `mask` 的 `x`、`y`，客户端按没有轮廓处理。

读码、OCR 的结果多一个 `text`，是读出来的内容；别的检测没有这个字段：

```json
[{"class_id": 0, "class_name": "DataMatrix", "confidence": 0.8500000238418579, "box": {"kind": "rotated_rect", "cx": 620.0, "cy": 410.5, "width": 120.0, "height": 120.5, "angle_deg": -90.0}, "mask": null, "contours": [[680.2, 350, 680, 470.5, 559.8, 471, 560, 350.5]], "text": "SN20261210-0815"}]
```

- `class_name` 是码制（`QRCode`、`DataMatrix`、`Code128` 等）或者文字的种类。
- `contours` 只有一条，是四个角：从内容自己的左上角起，在图像上看顺时针排。`box` 的 `angle_deg` 是内容“从左到右”的方向，
  倒着的字是 180。

`std::vector<Measurement>`，`verdict` 取 `pass`、`fail`、`unknown`：

```json
[{"name": "width", "value": 12.034, "unit": "mm", "lower": 11.95, "upper": 12.05, "verdict": "pass"}]
```

`AnomalyResult`，热力图版本 1 只给尺寸，没有热力图时为 `null`：

```json
{"score": 0.7310000061988831, "heatmap": {"width": 392, "height": 392, "channels": 1, "depth": "f32"}}
```

`std::vector<Line2D>`（没标定时 `rms` 是像素）和 `std::vector<Circle2D>`：

```json
[{"p1_px": {"x": 100.0, "y": 200.5}, "p2_px": {"x": 900.0, "y": 210.25}, "has_physical": true, "p1_mm": {"x": 5.0, "y": 10.025}, "p2_mm": {"x": 45.0, "y": 10.513}, "rms": 0.012, "score": 0.95}]
[{"center_px": {"x": 640.2, "y": 480.7}, "radius_px": 120.33, "has_physical": false, "center_mm": null, "radius_mm": null, "rms": 0.21, "score": 1.0}]
```

## 7. 安全

- 默认在局域网上是明文 HTTP，同一网段的人能截获令牌和图像。工控机连产线设备的网口最好和办公网分开；分不开的，打开加密
  （3.29），并把 `http` 设成 `"redirect"`。加密用 TLS 1.2 以上。
- 自签名的证书只有在别的电脑上装成信任的，或者核对过指纹，才能防住有人冒充工控机；浏览器提示不安全时直接点继续，只防偷看。
- 证书的私钥只有系统、管理员和运行服务的账号能读，接口、日志和备份里都没有。
- 账号文件只存加盐的慢哈希，这台电脑上的普通用户读不了；令牌只在内存里，审计日志不写密码、令牌和文件内容。
- 从网上建不了第一个管理员：没有账号时，别的电脑连不上，本机的浏览器也只按 `viewer`。
- MES 的口令写在数据目录的 `integration.json` 里，请求头的值接口和日志都不给出来。改设置要 `admin`：它决定结果发到哪、OPC UA
  给谁连。测试消息能让服务往任意 `http://`、`https://` 地址发一条固定内容的请求，所以也要 `admin`，并写审计日志。OPC UA 默认也不加密，
  在对接设置里打开（3.16）。
- 暴力猜密码靠登录的失败次数限制挡；DNS 重绑定和跨站请求靠 3.10 的检查挡。
- 样图（3.12）由服务用 OpenCV 解码，只有登录的工程师能传，大小和张数都有上限。
- 训练和标注助手（3.19~3.24）在单独的进程里跑，和服务用同一个系统账号，所以：训练环境的目录只有系统和管理员能写；接口只收名字、编号和
  规定好的参数，不收命令行，除了管理员装训练环境时选目录，也不收路径；传上来的 `.pth` 只按张量读，里面夹带别的对象就报错，
  不会执行。
- Python 算子（3.32）就是在工控机上运行管理员写的代码，所以：装软件时不勾“Python 算子”就没有这个功能；存、删脚本和装包只有管理员能做，
  都写审计日志；脚本在单独的进程里跑，Windows 上服务是系统账号时，脚本用权限低得多的 LocalService 账号，改不了程序和系统，读不到账号文件、
  证书私钥和对接设置，只能写自己的工作目录。它能读别的普通文件、能联网，所以别人给的脚本先看过再放进来。管理员的密码等于
  能在这台电脑上运行代码：开着这个功能又允许别的电脑连的，打开网页加密（3.29）。
- 显卡加速（3.25）的运行库加载进服务自己的进程，所以只收和软件里写死的 SHA256 完全一样的文件，放在只有系统和管理员能写的目录里，
  加载以前再核对一遍。

## 8. 以后加的（只加资源或字段，不升版本）

掩膜和热力图的像素；试跑时看中间图像、运行中试跑、样图存盘。
