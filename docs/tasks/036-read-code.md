# 036 读码：一维码和二维码

- 负责人：claude（Max 2026-12-24：“把读码功能加上”）
- 分支：按顺序六个 PR
  1. `claude/project-thread-tgdfl6`：本任务单和 [契约]
  2. `claude/036-zxing-cpp`：放进 ZXing-C++ 的源码（上游文件，没有手写代码）
  3. `claude/036-read-code`：读码算子 `read.code`、`read.code_fixtured`（等 1、2）
  4. `claude/036-judge-text`：判定算子 `judge.text`（等 1）
  5. `claude/036-part-id`：读到的码当工件编号，进记录、OPC UA 和 MES（等 1）
  6. `claude/036-ui`：界面和说明书（等 3、4、5）
- 依赖：任务 024（流程编辑器）、027（轮廓显示）、029（工件编号、MES、OPC UA）。OCR 是任务 037，用同样的结果格式和判定算子

## 目标

在流程编辑器里拖一个“读码”节点，就能读出图上的一维码和二维码：运行画面把码框出来、写上内容；按内容判 OK/NG；读到的码可以当
这一件的工件编号，跟着结果进运行记录、OPC UA 和 MES。全部在界面里点，不用敲命令。

## 选型

用传统算法，不用深度学习，也就没有权重要下载（Max 2026-12-24：“读一维码和二维码一般用传统算法”）。

- **ZXing-C++ 3.2.2**（Apache-2.0，内含的 libzueci 是 BSD-3-Clause，允许闭源商用）。一套库读全部常用码制，纯 C++，不依赖别的库。
  - [Dynamsoft 的 QR 对比](https://www.dynamsoft.com/codepool/qr-code-reading-benchmark-and-comparison.html)（卖读码软件的厂家做的，
    536 张图）里，它是开源库中读得最多的：74%，BoofCV 61%，OpenCV 的微信模型 50%，ZBar 39%。
  - 库要用 C++20 编译，头文件是 C++17。只有这个第三方库按 C++20 编，我们自己的代码还是 C++17。
- 比过、不用的：ZBar 是 LGPL，读得也少；OpenCV 自带的只认 QR 和 EAN/UPC；libdmtx（BSD-2-Clause）只读 Data Matrix，一张图几百毫秒到
  几秒，太慢。
- **光用 ZXing 不够**。同一家的
  [Data Matrix 对比](https://www.dynamsoft.com/codepool/data-matrix-reading-benchmark-and-comparison.html)里，它读工件上直接打的码
  只有 23%。2026-12-24 用合成的图（1224 × 1024）试过，短板有两个，都能在外面补上：
  - 一维码斜着放就读不到：它只沿横、竖两个方向扫。按梯度方向找出条码、转正再读，正常打印的斜条码从 21% 到 100%。
  - 点阵码（针打、激光打点）的点是分开的，它找不到边。先模糊到点连起来再读，从 0~6% 到 94%~100%。

## 做法

### 读码 `read.code`（第 3 个 PR）

- 输入 `image`；输出 `detections`、`count`（`std::int64_t`）、`text`（`std::string`，全部内容，一个码一行，从上到下、从左到右）。
  `read.code_fixtured` 多一个输入 `poses`，搜索区域跟着定位结果走，和 `measure.caliper_fixtured` 一样。
- 没读到不算出错：`detections` 是空的，要不要判 NG 由 `judge.text` 定。
- 参数：
  - 读哪些码制，一种一个勾：QR、Data Matrix、Code 128、Code 39、EAN/UPC 默认勾上，其余（Code 93、ITF、Codabar、PDF417、Aztec、
    GS1 DataBar）默认不勾。勾得少，读得快，也不容易误读。
  - 图上有几个码（默认 1）：读够就停。
  - 用多大力气：快、标准（默认）、尽力。越往后试的办法越多，读不到时花的时间也越长。
  - 最长时间（默认 1000 ms）：到了就不再试下一种办法。
  - 搜索区域：中心、宽、高、角度，宽或高为 0 是整张图。
- 一遍一遍地试，读够就停：原图；找出斜的一维码转正；放大；模糊几档（点阵码）；锐化（拍糊的）。
- 置信度：二维码写没用掉的纠错能力，1 是一点没坏，越小说明码越脏、越接近读不出来；一维码没有这个数，写 1。

### 判定 `judge.text`（第 4 个 PR）

- 只依赖核心，读码和 OCR 共用。输入 `detections`，输出 `measurements`。
- 判：个数、每条的长度、最低置信度、内容、有没有重复。内容的规则可以选：不判、等于、包含、开头是、结尾是、简单格式、正则。
  - 简单格式：`#` 是一个数字，`@` 是一个字母，`?` 是任意一个字，其余照字面。
  - 比之前可以忽略空格、不分大小写。正则和 `?` 按字算，一个汉字算一个。
- 日期规则由任务 037 加。

### 当工件编号（第 5 个 PR）

- 流程 JSON 加 `part_id_from`，写一个文字输出的名字，例如 `read.text`。外面（OPC UA、HTTP）给了编号的用外面的，没给才用读到的。
- MES 的消息加 `texts`：流程输出里全部文字的名字和内容，这样一件上有几个码、几行字都能送到。OPC UA 的整条 JSON 也一样。

### 界面（第 6 个 PR）

- 流程编辑器里能选“工件编号取自”哪个输出。
- 运行画面、试跑、记录页在图上写读到的内容，不写码制和置信度。
- `docs/ARCHITECTURE.md` 写读码和判定两节；`docs/io-mes-http.md`、`docs/io-opcua.md` 改掉“视觉不读码”。

## 契约改动（第 1 个 PR）

- `core/include/oi/types.h`：`Detection` 加 `text`；写明读码、OCR 时 `box`、`contours` 的方向和角的顺序。`OI_PLUGIN_ABI_VERSION` 加 1。
- `core/include/oi/flow.h`：`Flow::partIdFrom()`；流程 JSON 加可选的 `part_id_from`，格式版本不变。读它、查它的代码一起放在这个 PR 里。
- `docs/api/service-api.md`：`Detection` 的 `text`；工件编号的第二个来源。只加字段，接口版本不变。
- `third_party/dependencies.json` 登记 ZXing-C++；`AGENTS.md` 加读码这一层。

## 不做

- 文字识别（任务 037）；邮政码；彩色码。
- 按 ISO/IEC 15415、15416、29158 给码评级：要有标定过的光源和反射率，普通工位做不到。
- 一个码分在几张图里拼起来读。
- 读码结果和外面给的编号不一致时报警。需要时再加。

## 验收

- [ ] CI 编译、测试通过，`python3 tools/check_licenses.py` 通过
- [ ] 合成图片：正常打印的一维码、二维码任意角度都读到；点阵 Data Matrix 至少读到 90%；没有码的图不误读
- [ ] 2448 × 2048 的图写出每一档的耗时
- [ ] 界面里从空流程搭出“读码 → 判定”，运行后记录和 MES 消息里有读到的编号
- [ ] （不挡合并）Max 用现场的真实工件试一次
