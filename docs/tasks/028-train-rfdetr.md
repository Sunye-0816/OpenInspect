# 028 检测模型训练工具：用自己的图片训练 RF-DETR 并导出

- 负责人：claude（Max 2026-12-23：“这两条线全交给你做，不要Antigravity和Codex参与，直接开吧”，两条线指本任务和 029）
- 分支：五个 PR，按顺序合并。
  1. `claude/project-thread-5xfa77`：本任务单
  2. `claude/028-registry`：[契约] 依赖登记
  3. `claude/028-dataset`：读标注、检查、划分训练集和验证集
  4. `claude/028-train`：初始权重、训练、导出、报告
  5. `claude/028-docs`：使用指南
- 依赖：任务 016（`detect.rf_detr`、`export_rfdetr`）、027（分割）

## 目标

一条命令，用自己拍的、标好的图片训练出 `detect.rf_detr` 能直接用的 `model.onnx` 加 `model.json`，并告诉用户这个模型在
没训练过的图上漏了几个、误报了几个、阈值设多少合适。同一条命令换个尺寸名就能训练分割模型给 `segment.rf_detr` 用。

训练出的模型可以随产品发布，也可以用在闭源商用版里。

## 初始权重和许可证（先读）

Max 2026-12-23 在卡片上选了“DINOv2 骨干（先用它）”：

- **用**：Meta 的 DINOv2 ViT-S/14（[facebook/dinov2-small](https://huggingface.co/facebook/dinov2-small)，Apache-2.0，约 88 MB，
  登记表里是 approved）。它只有骨干，占 RF-DETR Nano 3050 万个参数里的 2180 万；检测头从随机参数开始学。
- **不用** RF-DETR 官方权重做初始化。它很可能在 Objects365 上预训练过：论文只给出了用 Objects365 的配方，上游
  [issue #1807](https://github.com/roboflow/rf-detr/issues/1807) 问了来源，还没有答复；而
  [Objects365 的下载页](https://www.objects365.org/download.html)写明 “available for the academic purpose only”。工具按 MD5
  认出官方权重时直接报错。
- 图片少的时候效果不够好怎么办：以后可以租显卡，用 DINOv2 起步在公开数据上预训练一份自己的底子，再用 `--init` 传进来，
  工具不用改。这要花钱，还要先改 AGENTS.md 第 1 节第 5 条，不在本任务里。
- 训练图片只能用有权使用的。权重、图片、训练出的模型都不提交。
- 上面的选择只允许 Claude 在云端下载 DINOv2-small 做验证，不在 Max 的 Mac 上下载。用户第一次训练时由工具自动下载，下载不了
  的机器可以自己下好文件再用 `--backbone-weights` 传进来。

## 调研结论（rfdetr 1.14.0，2026-12-23 发布）

在云端装 `rfdetr[train,augment,onnx]` 实际训练过（CPU，随机参数，合成图）：

- `pretrain_weights=None` 时，除了已弃用的 Base，各尺寸的骨干都从随机参数开始，**不会**加载 DINOv2：patch 大小
  （检测 16、分割 12）和位置编码的格数都和 DINOv2 的 14、37 × 37 不同。
- 骨干的参数名就是 `backbone.0.encoder.encoder.` 加上 Hugging Face 上 dinov2-small 的参数名，只有 patch 嵌入的卷积核和
  位置编码两个张量形状不同，重采样以后就能装进去。
- `RFDETR.train()` 会按配置重新建一个模型，在内存里改参数没有用；要先存成检查点，再用 `pretrain_weights=<路径>` 传。
- 训练时缩放图片默认带抗锯齿（torchvision），验证也是；而 `predict()` 和我们的 C++ 不带（见 ARCHITECTURE.md 的“预处理约定”）。
  给了非空的 `aug_config` 时训练改用 Albumentations，不带抗锯齿，和 C++ 一致；验证没有这个开关。
- Albumentations 2.0.8 是 MIT，已停止更新；它的后继 **AlbumentationsX 是 AGPL，不能用**。rfdetr 依赖的是前者。
- 联网：rfdetr 包里没有发现上报使用数据的代码；`wandb`、`mlflow`、TensorBoard 都不打开。Albumentations 导入时会联网查新版本，
  并提示换成 AlbumentationsX，工具用环境变量 `NO_ALBUMENTATIONS_UPDATE=1` 关掉。

## 要做

### 2. [契约] 依赖登记（`claude/028-registry`）

`third_party/dependencies.json`：

- rfdetr：写明训练用到的可选依赖（`train`、`augment`、`onnx`）带进来哪些主要的包和许可证，以及不能换成 AlbumentationsX。
- DINOv2 权重：加上检测、分割用的 `facebook/dinov2-small`，训练出的模型要附 Apache-2.0 文本。
- RF-DETR 官方权重：补上 Objects365 的原话和 issue #1807，状态不变。

### 3. 数据集（`claude/028-dataset`，`python/oi_tools/detection_data.py`）

只用 Python 标准库，CI 里就能测。

- 支持两种标注格式，自动识别：
  - **COCO JSON**：CVAT、Label Studio、Roboflow 等都能导出。检测和分割都能用。
  - **YOLO txt**：LabelImg 直接存的就是这种，类别名来自 `classes.txt`。只能训练检测。
- 坐标统一换算成 0~1 的比例。每个问题都报出是哪个文件、哪一行：找不到图片、类别号超出范围、框的宽高不是正数、整个框在
  图外、数字不是有限值、类别名重复或为空。略微超出图边的框裁到图内。
- 没有标注的图：COCO 里列出但没有框的是良品图；YOLO 里 `.txt` 为空的是良品图，**没有 `.txt` 的当成还没标**，跳过并提示张数，
  不能当良品去训练。
- 一个框都没有的类别去掉并提示（LabelImg 自带的 `classes.txt` 里有十几个用不到的类别）。
- 划分：按种子固定的随机划分，默认 20% 做验证；先照顾框最少的类别，保证每个类别在两边都有。也可以用 `--val-data` 指定
  单独的验证集：同一个零件连拍的几张图不能分在两边，否则结果虚高。

### 4. 训练（`claude/028-train`，`python/oi_tools/train_rfdetr.py`）

```sh
python3 -m oi_tools.train_rfdetr --data <数据集目录> --variant nano --out <输出目录>
    [--val-data <目录>] [--val-ratio 0.2] [--init dinov2|random|<检查点>] [--backbone-weights <model.safetensors>]
    [--epochs N] [--batch-size N] [--lr X] [--no-flip] [--seed 0] [--workers N] [--device auto|cpu|mps|cuda]
    [--name <模型名>] [--license <SPDX>] [--source <说明>]
```

- 尺寸名和 `export_rfdetr` 一样：4 个检测尺寸、6 个分割尺寸。分割要求每个目标都有多边形。
- 初始权重：
  - `dinov2`（默认）：下载或读取 dinov2-small，核对 SHA256；卷积核按
    [FlexiViT](https://arxiv.org/abs/2212.08013) 的伪逆法从 14 × 14 重采样到 16 × 16 或 12 × 12，位置编码双三次插值；
    和随机的检测头一起存成检查点。
  - `<检查点>`：接着自己以前训练的模型再训练（例如补拍了一批图）。必须写 `--license`，官方权重报错。
  - `random`：只用来对比和调试。
- 图片：
  - 训练图用原图，走 Albumentations（不带抗锯齿）。8 位的直接用，16 位、4 通道、带 EXIF 方向的先转成 8 位 PNG。
  - 验证图先按 C++ 的预处理约定缩放到 R × R 再交给 rfdetr，所以挑最好的一轮时看到的图和 C++ 看到的一样。
  - 增强：左右翻转、亮度对比度、轻微噪声和模糊。`--no-flip` 用于分左右的零件。
- 训练完用现有的 `export_rfdetr` 导出，再用 ONNX Runtime 按 C++ 的预处理和后处理规则跑一遍验证集，写 `train_report.json`：
  每个类别的框数、AP50；几个阈值下的漏检、误报；建议阈值；每张验证图漏了什么、误报了什么；训练用时、版本、参数。
- 输出目录里是 `model.onnx`、`model.json`、`train_report.json`、`checkpoint.pth`（以后接着训练用）。已有这些文件时不覆盖。
- 参数和数据的问题都在训练前报出来，不能训练几个小时以后才失败。
- 单元测试不装 rfdetr、torch 也能跑（按需导入，照 `train_dinomaly.py`）；要装了才能跑的部分在云端跑，结果写在 PR 里。

### 5. 使用指南（`claude/028-docs`，`docs/train-models.md`）

写给没做过训练的人：拍多少张、怎么标、用什么标注软件（只推荐许可证允许商用的，或说明它的许可证只管软件不管标出来的
数据）、装环境（Windows 加 NVIDIA 显卡、Mac、只有 CPU）、训练命令、怎么看报告、结果不好时怎么办、拷到工控机。
同时更新 README、ARCHITECTURE.md 和 `docs/prepare-models.md` 里“自训练”的说法。

## 不做

- 标注软件（清单第 5 项）；在界面上点按钮训练；在工控机上训练。
- 用公开数据集预训练；租显卡。
- 大图切块、非正方形输入、自定义分辨率；蒸馏、量化；多显卡训练。
- 改 C++。发现预处理要改（例如缩小很多倍时加抗锯齿），写在 PR 里另开任务。

## 验收

- [ ] 各 PR 的 CI 全绿，`ruff check python tools`、`python3 -m pytest -q python/tests`、`python3 tools/check_licenses.py` 通过
- [ ] 云端用合成图（三类，共 200 张左右）训练 Nano：DINOv2 起步和随机起步的 AP50 对比写在 PR 里，DINOv2 起步要明显更好
- [ ] 训练出的模型用 `oi_cli run` 跑验证图，和 `train_report.json` 里的结果一致
- [ ] 分割尺寸走通一遍：训练、导出、`segment.rf_detr` 能加载
- [ ] 中文路径、中文类别名能用
- [ ] （不挡合并）Max 用真实零件图训练一次，看漏检和误报能不能接受

## 待确认

- 无。初始权重 Max 已选；[契约] PR 单独请他批准。
