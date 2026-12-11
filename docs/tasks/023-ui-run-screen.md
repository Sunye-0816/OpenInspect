# 023 界面骨架和运行画面

- 负责人：claude（Max 2026-12-10 定：020 以后的画面都由 Claude 写；2026-12-11 在本任务单 PR 的卡片上批准）
- 分支：按顺序五个 PR，等上一个合并再开下一个：`claude/023-ui-contract`（[契约]）、`claude/023-test-camera`、
  `claude/023-ui-skeleton`、`claude/023-ui-run`、`claude/023-ui-overlay`
- 依赖：任务 022（`oi_station` 和 `--ui-dir` 已合并）。界面方案见
  [OpenInspect 图形界面选型方案](https://claude.ai/artifact/3BnQToE5aNzGoiHn1DPaCB)

## 目标

在工控机和别的电脑上用浏览器打开 `oi_station` 给出的界面：每个工位一格，显示实时预览图和画在图上的检测结果、
这一件的 OK/NG、计数和相机状态；工程师登录以后能开始、停止运行。同时搭好前端工程、npm 依赖的许可证检查和 CI，
任务 024 的流程编辑器接着用。

## 要做

### 1. [契约] 前端依赖、许可证检查和 CI（`claude/023-ui-contract`）

- 新目录 `ui/`，这个 PR 只放 `package.json` 和 `package-lock.json`（`"private": true`，`"license": "Apache-2.0"`，
  版本全部钉死，不写 `^`、`~`）：
  - 打包进界面、随产品发布的：`react`、`react-dom` 19.3.1（MIT）。
  - 只在编译、检查、测试时用的：`vite` 8.4.2、`@vitejs/plugin-react` 6.3.1、`@types/react` 19.3.3、
    `@types/react-dom` 19.3.0、`prettier` 3.10.2（都是 MIT），`typescript` 7.0.2、`@playwright/test` 1.66.0
    （Apache-2.0）。
  - 2026-12-11 在云端试装过：锁文件里一共 74 个包，大多是 Vite 和 TypeScript 各平台的二进制包，许可证只有 MIT、
    Apache-2.0、MPL-2.0（lightningcss）、ISC、BSD-3-Clause，都在白名单里；打包进界面的只有 react、react-dom
    和它们带的 scheduler（MIT）。
- `third_party/dependencies.json` 登记上面直接用到的包，再加上 Node.js（26 LTS，编译工具）和 Playwright 下载的
  Chromium（只在测试时用）。
- `tools/check_licenses.py` 加两条检查：`ui/package.json` 的每个直接依赖都已登记并批准，`dependencies` 里的
  （随产品发布）不能登记成 `tooling-only`；`ui/package-lock.json` 里的每个包都写了 `license`，而且在白名单里。
  文件头检查加上 `ui/` 下的 `.ts`、`.tsx`、`.css`。
- CI 加 `ui` 作业，只在 Linux 上跑（界面是网页，和平台无关）：
  - Node.js 26，`npm ci --ignore-scripts`（不运行依赖包的安装脚本）。
  - 依次 `npm run --if-present` 格式检查、类型检查、单元测试、编译、端到端测试：后面的 PR 加了脚本就自动跑上，
    不用再改 CI。
  - 端到端测试前编译 `dev` 预设，装 Playwright 的 Chromium 和中文字体（Noto CJK，只在 CI 上截图用，不分发）。
  - 编译出的界面目录和截图作为 CI 产物上传。
- AGENTS.md：
  - 第 3 节契约表加 `ui/package.json`、`ui/package-lock.json`：同 `vcpkg.json`，加依赖、升版本都单独提契约 PR。
  - 第 4 节加 `ui/` 一行；第 7 节加 `ui/node_modules/`、`ui/dist/` 和测试输出。
  - 第 8 节加界面的编译和测试命令。Mac 上没有 Homebrew 时，把 Node.js 官方的 tar 包解压到用户目录就能用。
  - 第 9 节加 TypeScript 的风格：Prettier 格式化，严格类型检查，不用 `any`，命名规则。

### 2. 测试相机（`claude/023-test-camera`）

- 新的测试插件，相机驱动 `acquire.test_pattern`，不用 Aravis 也能连续出图，给端到端测试和没有相机时演示用。
  只在测试里编译，不放进 `bin/plugins`，不随发行版。
- 按工位文件 `features` 里的宽、高、像素格式（`Mono8`、`Mono16`、`BGR8`）和帧率造图：灰度背景上一个移动的亮块，
  每隔几帧亮块变大一次，配合 `tests/data/cli/count_bright.json` 交替出 OK 和 NG。帧号从 1 连续递增。
- CTest：`oi_cli live --cycles` 用它跑几件，检查 OK 和 NG 都出现过。

### 3. 界面骨架（`claude/023-ui-skeleton`）

- `ui/` 下 Vite + React + TypeScript 工程，编译成 `ui/dist/`，用 `oi_station ... --ui-dir ui/dist` 打开。
  开发时 `npm run dev`：Vite 把 `/api` 和 WebSocket 转给本机的 `oi_station`，`oi_station` 加
  `--allow-origin http://localhost:5173`。
- 不加路由、状态管理、组件库、图标库和字体：页面少，React 自带的够用；中文用系统字体（Windows 上是微软雅黑）。
- 按 `docs/api/service-api.md` 写接口层：
  - HTTP：统一处理出错的格式（`code`、`reason`），按 `reason` 给中文提示。`token_expired`、`token_invalid`
    清掉令牌、提示重新登录；`TooManyRequests` 显示 `Retry-After` 的秒数。
  - 登录、退出、当前身份。令牌放在 `sessionStorage`：刷新页面不用重新登录，每个标签页一个登录（同接口文档
    “锁属于一次登录”）。本机不登录按 `viewer` 看；别的电脑来的（`info.login_required` 为 `true`）先登录。
  - WebSocket 放在 Web Worker 里：`hello`、订阅、断线自动重连（间隔从 1 秒加倍，最多 10 秒），关闭码 4401
    时提示重新登录。二进制图像（接口文档第 5 节）在 Worker 里解码、转成 `ImageBitmap` 交给页面，页面只负责画，
    预览图多的时候主线程也不卡。
- 页面框架：顶栏（工位文件名、运行状态、和服务的连接状态、当前用户和角色、登录退出）、运行画面（下一个 PR 填内容）、
  服务信息（版本、接口版本、插件 ABI、启动时间，注册表里的算子、推理后端和相机驱动）。
- `index.html` 带内容安全策略（脚本、样式、连接都只允许本站）。界面按 Vite 8 的默认目标编译：Chrome 和 Edge 111
  以上、Safari 16.4 以上。
- 测试（单元测试和端到端都用 Playwright，不另加测试框架）：
  - 单元测试（不开浏览器）：二进制图像解码（头、对齐、灰度和 BGR 转 RGBA、坏数据报错）、出错格式、重连间隔。
  - 端到端：起真的 `oi_station`（`dev` 预设编出来的，插件目录里放测试相机和 example_threshold，先用命令行建一个
    工程师账号），打开页面看服务信息和工位名；本机不登录是 `viewer`；登录、密码错、退出；服务重启后提示重新登录。
- ARCHITECTURE.md 加“界面”一节：目录结构、开发、编译和测试，工控机上怎么打开（见“不做”的原生外壳）；
  改“检测服务和界面”里外壳窗口那句。

### 4. 运行画面（`claude/023-ui-run`）

- 每个工位一格，按工位数自动排（1、2、2×2、3×2……），1366×768 和 1920×1080 的屏幕上不用滚动；字大，
  触摸屏能点（按钮至少 44 像素）。
- 每格：
  - 预览图：收到就画最新的一张，画不过来就跳过中间的，不排队。订阅的 `max_side` 按格子的实际像素算，本机最多
    1024、别的电脑最多 640；`max_fps` 本机 10、别的电脑 4（局域网 100 Mbit/s 时 4 个工位也够用）。
  - 这一件的判定：OK 绿、NG 红、没有判定灰、流程出错橙，同时写字，不只靠颜色；出错时显示 `error` 的说明。
  - 测量值（`Measurement` 的名字、值、单位、上下限，超限的标红）、异常分数和其它简单类型的输出列在图旁边，
    太多时只列前几项。
  - 计数（每秒的 `stats`）：总数、OK、NG、出错、每秒件数、流程耗时和端到端延迟的 p95、丢帧；相机状态（运行中、
    等相机、重连中、已停止）和最近一次相机事件的原因。
- 顶栏：开始、停止按钮只给 `engineer` 和 `admin`；正在开始、正在停止时按钮变灰并显示进度；开始失败时显示
  `last_error`。和服务断开时整页提示“和检测服务断开，正在重连”，不清空最后的画面。
- 端到端测试（真的 `oi_station`）：两个测试相机工位（一个灰度、一个彩色），工程师登录后开始运行，几秒内每格都出图，
  判定和计数在变；停止后状态变成已停止、计数不再变；`viewer` 没有开始、停止按钮。

### 5. 结果叠加和截图（`claude/023-ui-overlay`）

- 按同一 `seq` 的 `cycle` 消息把流程输出画在预览图上，坐标按 `width / source_width` 缩放：
  `Pose2D` 画十字和方向，`Detection` 画框和类别、置信度，`Region` 画矩形、旋转矩形、多边形，`Line2D` 画线段，
  `Circle2D` 画圆。掩膜和热力图版本 1 没有像素，不画。线宽按屏幕像素固定，不随图缩放。
- 端到端测试（Playwright 拦截 WebSocket，喂固定的消息）：
  - 每种输出类型的叠加，在已知坐标取像素，检查画上了；断线和重连；关闭码 4401。
  - 1366×768 和 1920×1080 下 1、2、4、6 个工位的截图，上传为 CI 产物，PR 里贴图。
  - 性能：4 个工位、每个 10 帧/秒、预览图长边 1024，跑 10 秒，每格画出的帧数不少于收到的 80%，页面没有超过
    200 毫秒的长任务。

## 不做

- 流程编辑器，改工位文件和参数（任务 024 起）；放大看原图像素（接口 3.8 已经有了，放到工程师画面做）。
- 运行记录和回放、账号管理界面、中文以外的语言。
- 原生外壳程序。方案里写的是用 webview 库套 WebView2 的窗口，但编译它要用的 WebView2 SDK 是微软的“专有免费”
  许可（[LicenseRef-scancode-ms-edge-webview2](https://scancode-licensedb.aboutcode.org/ms-edge-webview2.html)，
  分发时有附加条件），不在白名单里。023 先用系统自带的 Edge 打开：`msedge --app=http://127.0.0.1:8640/`
  是没有地址栏的窗口，操作工的电脑可以用 `--kiosk` 全屏。原生外壳和安装包一起再定（Max 2026-12-11 在本任务单
  PR 的卡片上同意）。
- 安装包、开机自启。

## 验收

- [ ] CI 全绿：原有三个平台的 C++ 作业，加上新的 `ui` 作业（许可证、格式、类型检查、单元测试、编译、端到端）
- [ ] `python3 tools/check_licenses.py` 通过，并且检查了 `ui/package-lock.json` 里的每个包
- [ ] PR 里贴出运行画面在 1366×768 和 1920×1080 下的截图
- [ ] （不挡合并）Max 在 Windows 工控机上：从 CI 产物取界面目录，用 `--ui-dir` 启动 `oi_station`，用 Edge 打开，
      能看到预览图和结果；有相机时接真相机试

## 待确认

- 工控机上 Edge 的版本（地址栏输入 `edge://version` 看）：界面按 Edge 111 以上编译。工控机长期不联网、Edge
  比这个老时，要么更新 Edge，要么把编译目标调低。
