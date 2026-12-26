# 044 增加两种模型：十几张良品就能用的缺陷检测、没有显卡也快的目标检测

- 负责人：antigravity（编码）；契约、审查、合并、用真权重验证：claude。Max 2026-12-25：“还有没做完的你跟Antigravity一起做，codex没额度了”，
  项目协调把这件排给 Antigravity，Max 可以改
- 分支：按顺序合并，后一个等前一个合并了再开工
  1. `claude/project-thread-1u16l4`：本任务单和 [契约]
  2. `agy/044-patchcore`：良品比对的训练工具、算子
  3. `agy/044-patchcore-ui`：良品比对进服务和界面，说明书
  4. `agy/044-dfine`：D-FINE 的训练工具、算子
  5. `agy/044-dfine-ui`：D-FINE 进服务和界面，说明书
- 依赖：任务 016、019（两个算子）、028、030（训练工具和训练界面）、041（改阈值不重新加载模型）

## 目标

清单里的候选是 Dinomaly2、PatchCore、D-FINE。查完以后**做两个，一个先不做**：

| | 做不做 | 补上现在的什么缺口 |
|---|---|---|
| PatchCore | **做，排第一**。骨干换成已经在用的 DINOv2 | 现在的 Dinomaly 要训练 5000 步，Mac 上用自带的显卡约 1.4 小时，只有处理器时更久，良品也要多。良品比对不训练，10 来张良品、几分钟出模型，适合现场换型和刚上线图还少的时候 |
| D-FINE | **做，排第二**。只做 nano、small 两个小尺寸 | 没有显卡的工控机上，RF-DETR 最小的 nano 也要 0.1 秒左右，输入只有 384。D-FINE nano 快一倍以上，输入还是 640，小目标占的像素更多 |
| Dinomaly2 | **先不做** | 官方代码还是预览版，写着“可能有错，有些设置和论文不完全一样”。它比 Dinomaly 多的主要是“一个模型管很多种产品”；我们是一种产品一个模型，论文里这种情况只差零点几个百分点。等 anomalib 正式收进去，升级 anomalib 就能用上 |

两种都在界面的“模型”页里训练，在流程里从下拉框选模型，和现在的模型用起来一样。现有的 RF-DETR、Dinomaly 都留着，精度要求高、图够多时
还是用它们。

## 依据

### 准不准（都是论文自己报的，公开数据集，不代表我们的零件）

整图分得出好坏的能力（AUROC，100 是满分）：

| | MVTec AD | VisA | 来源 |
|---|---|---|---|
| 原版 PatchCore，4 张良品 | 88.8 | 85.3 | [AnomalyDINO](https://arxiv.org/abs/2405.14529) 引用的结果 |
| 良品比对（DINOv2-small，输入 448），4 张良品 | 97.6 | 91.3 | 同上 |
| 同上，16 张良品 | 98.3 | 93.8 | 同上 |
| 同上，全部良品（每种几百张） | 99.3 | 97.2 | 同上 |
| Dinomaly（base），全部良品，一个模型管所有产品 | 99.6 | 98.7 | [Dinomaly2](https://arxiv.org/abs/2510.17611) 表 2 |

所以良品比对是“图少、要快”时用的，图攒够了换 Dinomaly 更准，界面上照这个意思写。原版 PatchCore 用 ImageNet 上训练的骨干，图少时差一截，
还要多登记、多下载一个权重，所以换成 DINOv2。论文没写用的是不是带寄存器的版本，我们用带的（Dinomaly 已经在用），第 2 个 PR 里用真权重看一眼。

D-FINE nano 在 COCO 上比 RF-DETR nano 低约 5 个点（42.8 对 48.0，[D-FINE](https://github.com/Peterande/D-FINE)、
[RF-DETR](https://arxiv.org/abs/2511.09554) 表 2），在 100 个小数据集上微调以后两个差不多（58.2 对 57.8，同一篇表 4）。但 RF-DETR 那边用的是
官方权重，我们不能用它做初始权重，只能从 DINOv2 骨干开始、检测头从头学；D-FINE 的 COCO 权重连检测头都是练好的，图少时更占便宜。这一条要
用真权重试过才算数，见“要做”第 4 个 PR 的关口。

### 快不快

2026-12-25 在云端 4 核处理器（Xeon 2.1 GHz，32 位浮点）上测的，每种测 4 次，模型参数是随机的，只看耗时。这台机器忽快忽慢，只能看个大概：

| 模型 | 输入 | ONNX Runtime | OpenVINO |
|---|---|---|---|
| RF-DETR nano（现有） | 384 | 101~114 ms | 80~106 ms |
| D-FINE nano | 640 | 37~53 ms | 27~29 ms |
| D-FINE small | 640 | 96~117 ms | 80~91 ms |
| Dinomaly small（现有） | 392 | 210~267 ms | 170~234 ms |
| 良品比对，8000 个特征 | 392 | 166~257 ms | 136~166 ms |

良品比对**运行时**只比 Dinomaly 快一点，好处在不用训练。D-FINE 的 medium、large 在处理器上已经不比 RF-DETR 快，有显卡时 RF-DETR 更准，所以不做。

### 许可证

| | 许可证 | 说明 |
|---|---|---|
| 良品比对的做法 | Apache-2.0 | 自己写，需要时参考 anomalib（已登记）里的 `anomaly_dino`、`patchcore`。没有新的库 |
| 良品比对的权重 | Apache-2.0 | 就是 Dinomaly small 在用的 DINOv2 带寄存器版（`dinov2-reg-small`），不用另外下载 |
| D-FINE 的代码 | Apache-2.0 | 用训练环境里已经有的 transformers 5.27.1 里的实现，没有新的库，训练环境的包清单不变 |
| D-FINE 的 COCO 权重 | Apache-2.0 | 只用在 COCO 上从头练的那两个（`ustc-community/dfine-nano-coco`、`dfine-small-coco`）。名字里带 `obj2coco`、`obj365` 的用过 Objects365，**禁止** |

D-FINE 的权重有两件事要 Max 知道：COCO 的标注是 CC BY 4.0，图片是网上各人的照片；骨干先在 ImageNet 上练过，ImageNet 的图片限非商用研究。
发布方（中科大、百度）都按 Apache-2.0 放出了权重，登记表里本来就是“允许”，但它和 RF-DETR 官方权重一样有“数据集条款管不管得到权重”的
疑问，没有定论。区别在于 RF-DETR 用的 Objects365 写明只限学术，而且官方没答复用没用。

## 界面上是什么样

- “开始训练”选“缺陷检测”，尺寸里多一项“良品比对（small）：不用训练，10 来张良品就行，几分钟出模型”，选它时没有步数、验证比例这些选项。
  其余几项写成“Dinomaly small”等等。
- 选“检测”，尺寸分两组：“RF-DETR”和“D-FINE（快，适合没有显卡的工控机）”，D-FINE 有 nano、small。第一次用提示下载权重，和 DINOv2 一样。
- 流程里不加新节点：`anomaly.dinomaly`、`detect.rf_detr` 认得新模型，界面上的名字改成“缺陷检测”“目标检测”。算子名不变，旧流程照样能用。
- 训练结果、建议阈值、下载、导入、显卡检查，都和现在一样。

## 做法

### 良品比对（`patchcore-small`）

- **建库**：每张良品过一遍 DINOv2-small（带寄存器版，最后一层，过最后的归一化），每个 14×14 小块一个 384 维特征，归一成单位长度。全部良品
  的特征放一起，多于 10000 个时用 k-center greedy 挑 10000 个留下（anomalib 的 `KCenterGreedy`）。
- **打分**：图上每个小块找库里最像的一个，距离是 1 − 余弦相似度。整图的分数取最大的 **3 块**的平均（只取 1 块良品容易误报，取 1% 会把小污点平均掉），热力图是每块的距离放大到输入大小。
- **定阈值不留验证图**：良品本来就少。给一张良品打分时，库里去掉它自己的特征，这样每张良品都有一个“没见过它”时的分数。图像阈值 θ = 良品最高原始分 × 1.2（像素阈值取单块最大距离 × 1.2；良品几乎是同一张图时报错）；归一化用 `min = 0`、`max = 2θ`（即原始距离 ÷ (2θ) 裁到 0~1，0.5 就是阈值，不用 anomalib 的 `PostProcessor`）。有缺陷图时照样打分，用于算 `suggested_threshold`（缺陷分先截到 2θ，不然缺陷很明显时会算成 1，什么都查不出来）和 `metrics`，报告的字段和 Dinomaly 一样，用同一份代码。
- **短处**：它只看“这一块像不像良品上的某一块”，不管位置，所以**少一个孔、漏装一个件，查不出来**（少了孔的地方是平的，平的地方良品上到处都有）。这种用目标检测数个数（`detect.rf_detr` 加 `judge.detections`）。
- **导出**：编码器、特征库、打分、归一化都在一个 `model.onnx` 里，输入输出的名字、形状和 Dinomaly 完全一样（`input`、`pred_score`、
  `anomaly_map`），预处理也一样，所以 C++ 只要认得这个结构名。图里不要有形状随数据变的算子（`NonZero` 之类），TensorRT 才能用。
- `model.json` 的 `architecture` 是 `patchcore-small`。

### D-FINE（`d-fine-nano`、`d-fine-small`）

- **训练**：transformers 的 `DFineForObjectDetection`，结构参数写死在代码里，不联网取；权重从本机的 `.safetensors` 读，类别数不一样的几层
  重新初始化。自己写训练循环（损失模型里自带），图片增强、数据划分、每轮在验证集上算 AP50、留最好的一轮、提前结束、接着训练，规则都同 RF-DETR。
- **导出**：输入 640×640、0~1 的 RGB，不减均值；输出改成和 RF-DETR 一样的 `dets [1, 300, 4]`、`labels [1, 300, 类别数]`。都是对每个类别各自
  取 sigmoid，所以 C++ 的解码、Python 的 `decode_outputs` 都不用改，只要认得结构名。
- `model.json` 的 `architecture` 就是 `d-fine-nano`、`d-fine-small`，`mean` 全 0、`std` 全 1。

## 要做

### 1. 任务单和 [契约]（`claude/project-thread-1u16l4`）

- `docs/api/service-api.md` 3.21、3.22：新的 `variant`、每种能用的选项、D-FINE 的两个初始权重。只加取值，接口版本不变。
- `third_party/dependencies.json`：D-FINE 权重写明是哪两个文件、从哪来；transformers 多一个用途；Dinomaly2 写明为什么先不用。
- `AGENTS.md` 第 2 节选型表的“检测”“缺陷”两行。
- 核心的头文件、`model.json` 格式、训练环境的包清单都不变。

### 2. 良品比对的训练工具和算子（`agy/044-patchcore`）

- `python/oi_tools/train_patchcore.py`：命令行和给界面调用的入口，写法照 `train_dinomaly.py`。两边共用的（读图、阈值、报告、检查 ONNX）抽出来共用，
  不要复制一份。
- `anomaly.dinomaly` 认得 `patchcore-` 开头的结构名，`label` 改成“缺陷检测”，`summary` 和错误信息跟着改。
- 测试：用随机参数的小编码器跑通建库、打分、导出，ONNX Runtime 和 PyTorch 的结果一致；去掉自己再打分的规则；特征多于上限时挑出来的个数；
  C++ 用假后端测新结构名能用、别的结构名照旧报错。

### 3. 良品比对进界面（`agy/044-patchcore-ui`）

- `oi_station` 按 3.22 收 `patchcore-small` 和它的选项，权重用 `dinov2-reg-small`；`worker.py` 按 `variant` 分给两个训练程序。
- 界面按上面“界面上是什么样”改。训练中没有曲线（`history` 是空的），不要画一个空框。
- `docs/train-models.md` 加“良品比对还是 Dinomaly”怎么选，`docs/ARCHITECTURE.md` 的缺陷检测一节。

### 4. D-FINE 的训练工具和算子（`agy/044-dfine`）

- `python/oi_tools/train_dfine.py`，和 `train_rfdetr.py` 共用的部分（划分、写报告、用 ONNX 评估）抽出来共用。
- `detect.rf_detr` 认得 `d-fine-` 开头的结构名，`label` 改成“目标检测”。现有测试里“`d-fine-m` 要报错”那一条改成别的结构名。
- 测试：随机参数、很小的图跑通训练一轮、导出、接着训练；ONNX Runtime 和 PyTorch 一致；导出的模型用 `oi_cli` 跑，框和 Python 算的一致。
- **关口**：Claude 在云端用真权重、合成图和 RF-DETR nano（从 DINOv2 开始）比一次，写进 PR。D-FINE nano 的 AP50 低 0.1 以上，或者没有
  快一倍，就停在这里，不做第 5 个 PR，这个 PR 也不合并。

### 5. D-FINE 进界面（`agy/044-dfine-ui`）

- `oi_station` 按 3.21、3.22 加两个权重和两个 `variant`；初始权重和尺寸对不上时返回 400。
- 界面按上面改；接着训练的模型只列同一种结构的。
- `docs/train-models.md` 加“RF-DETR 还是 D-FINE”怎么选，`docs/ARCHITECTURE.md` 的目标检测一节。

## 不做

- Dinomaly2：理由见上。以后升级 anomalib 时再看。
- 良品比对的 base、large，D-FINE 的 medium、large：处理器上太慢，有显卡时有更准的 RF-DETR 和 Dinomaly。
- 在工控机上直接“教良品”（不装训练环境）：要把 DINOv2 编码器随产品发布，还要在 C++ 里建库，等现场用过良品比对、确实需要再做。
- D-FINE 官方的 80 类 COCO 模型直接转换来用：只认人、车、杯子这些，工业上用不着。
- EfficientAD：anomalib 里的实现训练时要用 ImageNet 的一部分图，按 AGENTS.md 第 1 节第 5 条不能用来训练要交付的模型。

## 验收

- [x] CI 的 Windows 和 Linux 编译、测试通过，合并后 macOS 通过；`python3 tools/check_licenses.py` 通过
- [x] 用真权重：20 张合成的良品，没有显卡的电脑上 5 分钟内出良品比对的模型，缺陷图的分数都比良品高
- [x] D-FINE nano 过了第 4 个 PR 的关口
- [x] 界面里从传图、训练、流程里选模型到试跑走一遍，试跑的结果和训练报告一致
- [x] 旧流程、旧模型不用改，照样能用
- [ ] （不挡合并）Max 用真实零件图各训练一次

## 待确认（Max）

1. D-FINE 的 COCO 权重能不能做交付模型的初始权重（见“许可证”）。不行的话第 4、5 个 PR 都不做。
2. 同意 Claude 在云端下载三个公开权重做验证，放在仓库外面，不提交，也不在 Mac 上下载：`dfine-nano-coco`（15 MB）、`dfine-small-coco`
   （42 MB）、timm 的 `vit_small_patch14_reg4_dinov2.lvd142m`（88 MB）。不下载数据集，图片用合成的。
