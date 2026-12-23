# 用自己的图片训练检测和分割模型

本指南说明怎么用自己拍的零件图训练 RF-DETR 模型，得到 `detect.rf_detr`（画框）或 `segment.rf_detr`（画轮廓）能直接用的
`model.onnx` 和 `model.json`。训练出的模型可以随产品交付，也可以用在闭源商用版里（见第 8 节）。

整个过程分四步：拍图、标注、训练、看报告。前两步最花时间，也最影响效果。

> **不在工控机上训练。** 训练要装 Python 和 PyTorch，占满处理器和显卡。请用另一台电脑，训练完把模型目录拷到工控机。

## 1. 先确定要不要训练

| 要找的东西 | 用哪个 | 要准备的图 |
|---|---|---|
| 说得出名字、看得见边界的目标：孔、螺钉、划痕、缺料 | 本指南的检测或分割 | 每种都要有足够多的实物图，并逐个标注 |
| 说不清长什么样的异常，或者坏件太少 | `anomaly.dinomaly`（`python3 -m oi_tools.train_dinomaly`） | 只要良品图 |
| 位置、尺寸 | 模板匹配、卡尺、找圆找线 | 不用训练 |

检测和分割怎么选：只要知道有没有、在哪、有几个，选检测，标注快得多，推理也快；要按面积判断、或者目标又斜又长（例如斜着的
划痕，框里大部分是背景），选分割。

## 2. 拍图

- **用产线上那台相机、镜头、光源和工作距离拍。** 手机拍的图训练出来的模型，到产线上基本不能用。
- 把会遇到的变化都拍进去：不同批次、不同摆放角度、灯新和灯旧、有油污和没油污。
- 数量没有准数，下面只是起步的参考，够不够以第 5 节的报告为准：每种目标先标 100 个左右，分散在不同的零件上；
  效果不够再补拍，优先补报告里漏掉的那些样子。
- 一定要拍良品图（什么目标都没有的图），占总数一到三成。没有良品图，就看不出模型会不会把好件判成坏件。
- 图片格式用 PNG、BMP 或 JPEG。小缺陷不要用压缩很重的 JPEG。
- 目标不能太小。模型先把整张图缩放到固定大小（例如 `nano` 是 384 × 384）再看：500 万像素（2448 × 2048）的图缩到 384，
  原图上 20 像素宽的划痕只剩 3 个像素。缩小后不到 8 个像素的目标，建议换大一点的尺寸、把视野拍小一点，或先裁出要看的区域。

## 3. 标注

### 3.1 用什么软件

标注软件只在标注时用，不会进入产品。下面两个的许可证都允许商用：

| 软件 | 许可证 | 特点 |
|---|---|---|
| [Label Studio](https://github.com/HumanSignal/label-studio) 社区版 | Apache-2.0 | `pip` 就能装，浏览器里标，框和多边形都能标。一个人用选它 |
| [CVAT](https://github.com/cvat-ai/cvat) | MIT | 功能多，几个人一起标方便，要用 Docker 装 |

用 LabelImg 标过的老数据可以直接训练检测模型。注意这两个软件都有网页版的收费服务，产线图片不想传到外面就装在自己电脑上。

装 Label Studio（装在单独的虚拟环境里）：

```powershell
py -3.12 -m venv C:\temp\label-studio-venv
C:\temp\label-studio-venv\Scripts\python.exe -m pip install label-studio
C:\temp\label-studio-venv\Scripts\label-studio.exe start
```

浏览器会打开 `http://localhost:8080`。新建项目，导入图片，标注模板选“Object Detection with Bounding Boxes”（检测）或
“Semantic Segmentation with Polygons”（分割），把类别名改成自己的，中文也可以。

### 3.2 标注的规矩

- **每张图里的每个目标都要标。** 漏标一个，等于告诉模型“这个不算”。
- 框贴着目标的边，不要留一圈空白。分割沿着边缘点一圈，点到能看出形状就够。
- 拿不准算不算缺陷的，先定一条规矩再标。两个人标准不同，模型学不会。
- 良品图也要提交（在 Label Studio 里打开图，不画框，直接点提交）。没提交、没标完的图不要一起导出，它们会被当成良品。

### 3.3 导出成什么格式

训练工具自动识别下面的格式。把导出的压缩包解压到一个目录，这个目录就是训练命令的 `--data`：

| 格式 | 怎么得到 | 目录里要有 | 能训练 |
|---|---|---|---|
| COCO JSON | Label Studio 导出时选带图片的 COCO | `result.json`、`images/` | 检测、分割 |
| COCO JSON | CVAT 导出时选 COCO 1.0，勾选保存图片 | `annotations/instances_default.json`、`images/` | 检测、分割 |
| YOLO txt | Label Studio 导出时选带图片的 YOLO | `classes.txt`、`images/`、`labels/` | 检测 |
| YOLO txt | LabelImg 保存格式选 YOLO | `classes.txt`、图片和同名的 `.txt` 放在一起 | 检测 |

- 分割要标多边形，不要用画笔：画笔导出的是掩膜，不是多边形，训练工具会报错。
- YOLO 格式里，`.txt` 为空的是良品图；没有 `.txt` 的图当成还没标，跳过并提示张数。
- 标注有问题（找不到图片、框在图外、类别对不上等），工具在开始训练前就报错，并写出是哪个文件、哪一行。

## 4. 训练

### 4.1 用什么电脑

- **有 NVIDIA 显卡的 Windows 或 Linux 电脑**（建议）。显存不够时把 `--batch-size` 调小。
- **Apple 芯片的 Mac**：也能用它的显卡，一般比 NVIDIA 显卡慢。
- **只有处理器**：能训练，很慢，适合先拿几十张图把流程走一遍。云端 4 核处理器实测，`nano` 尺寸 180 张图每轮约 3 分钟，
  默认的 100 轮要 5 个小时左右；尺寸越大越慢。

内存建议 16 GB 以上，硬盘留 15 GB。

> 目前只在 Linux 上用处理器实际训练过，显卡和 Windows 上还没有实测。

### 4.2 安装

需要 Python 3.11 以上，建议 3.12。以 Windows 为例，先按 [prepare-models.md](prepare-models.md) 第 3.1、3.2 节装好 Python、
拿到仓库代码，再在仓库目录里执行：

```powershell
py -3.12 -m venv C:\temp\oi-train-venv
C:\temp\oi-train-venv\Scripts\python.exe -m pip install --upgrade pip
```

**有 NVIDIA 显卡时，先装带 CUDA 的 PyTorch**，因为 Windows 上默认装的是只用处理器的版本。打开
[PyTorch 官网的安装页](https://pytorch.org/get-started/locally/)，选 Stable、Windows、Pip、Python 和 CUDA 版本，把页面给出的命令里的
`pip3` 换成 `C:\temp\oi-train-venv\Scripts\python.exe -m pip` 再执行。没有 NVIDIA 显卡就跳过这一步。

然后装训练工具：

```powershell
C:\temp\oi-train-venv\Scripts\python.exe -m pip install -e ".\python[detect-train]"
C:\temp\oi-train-venv\Scripts\python.exe -m pip uninstall -y av
```

第二行卸掉的 `av`（读写视频的库）是别的包顺带装进来的，安装包里含 GPL 的 x264、x265。训练和导出都用不到它。

确认显卡能用（应显示 `True`）：

```powershell
C:\temp\oi-train-venv\Scripts\python.exe -c "import torch; print(torch.cuda.is_available())"
```

### 4.3 开始训练

```powershell
C:\temp\oi-train-venv\Scripts\python.exe -m oi_tools.train_rfdetr `
  --data D:\数据\法兰_标注 `
  --variant nano `
  --out D:\oi-models\flange-v1
```

- `--variant`：检测填 `nano`、`small`、`medium`、`large`，分割填 `seg-nano` 到 `seg-2xlarge`。各尺寸的输入大小和耗时见
  [prepare-models.md](prepare-models.md) 第 2 节。先用最小的把流程走通，不够再换大的。
- `--out`：输出目录。里面已经有模型时会报错，不会覆盖；每训练一次换一个名字，方便比较和退回。

第一次训练会从 Hugging Face 下载 DINOv2 骨干权重（约 88 MB，Apache-2.0），以后不再下载。**打不开 huggingface.co 时**，
在别的电脑上下载
[model.safetensors](https://huggingface.co/facebook/dinov2-small/blob/ed25f3a31f01632728cabb09d1542f84ab7b0056/model.safetensors)，
再加上 `--backbone-weights D:\下载\model.safetensors`。从镜像站下载也可以：工具会核对 SHA256，文件不对就报错。

开始时会打印数据的概况，先看一眼对不对，尤其是“without objects”（没有目标的图）的张数，比良品图多就是有图忘了标：

```text
training: 180 images (20 without objects); 孔 116, 划痕 129, 异物 128
validation: 48 images (8 without objects); 孔 30, 划痕 33, 异物 26
```

其它常用的参数：

| 参数 | 默认 | 什么时候改 |
|---|---|---|
| `--epochs` | 100 | 训练多少轮。图少就多几轮，图多可以少几轮 |
| `--batch-size` | 8 | 报显存不够（out of memory）时改成 4 或 2 |
| `--val-data` | 自动划分 | **同一个零件连拍了好几张时一定要用**，见下面 |
| `--val-ratio` | 0.2 | 自动划分时留多少图做验证 |
| `--no-flip` | 会左右翻转 | 零件分左右、或者要认字时加上 |
| `--init` | `dinov2` | 补拍了图，想接着上次的模型训练时填上次的 `checkpoint.pth`，并加 `--license Apache-2.0`。尺寸要和上次一样，类别最好也一样 |
| `--device` | 自动 | 强制用 `cpu`、`cuda` 或 `mps` |

全部参数用 `--help` 查看。

**验证集必须是模型没见过的零件。** 工具默认随机留两成图做验证。如果同一个零件拍了好几张几乎一样的图，随机划分会把它们分到
两边，报告就会好得不真实。这时自己把图按零件分成两个目录，用 `--data` 和 `--val-data` 分别指定；两个目录的格式相同，
类别按名字对应。

训练中断时，`--out` 目录下会留着 `training` 目录，里面有已经训练出的检查点。

## 5. 看报告

训练结束时会打印摘要，详细内容在输出目录的 `train_report.json`：

```text
validation at threshold 0.38 (48 images):
  孔: found 28/30, missed 2, false alarms 2, AP50 0.963
  划痕: found 15/33, missed 18, false alarms 8, AP50 0.475
  异物: found 23/26, missed 3, false alarms 6, AP50 0.851
suggested score_threshold for the flow: 0.38
```

（用合成图只训练 12 轮得到的。孔已经学得不错；细划痕还差得远，要接着训练，不能上产线。）

- **found / missed / false alarms**：验证图上找到几个、漏了几个、误报了几个。框和标注重叠一半以上、类别也对，才算找到。
  分割模型的报告也是按外框算的，轮廓准不准要在试跑面板里看。
- **AP50**：0 到 1 的综合分，和阈值无关，适合比较两次训练哪个好。
- **suggested score_threshold**：漏检加误报最少的阈值，填到流程里算子的“最低置信度”。
- `threshold_table`：0.1 到 0.9 各个阈值下的漏检和误报。漏检的代价比误报大，就选低一点的阈值，反过来就选高一点的。
- `problem_images`：哪些图漏了、误报了。**一定要逐张打开看**，常常是标注漏了或标错了，改标注比加图有用。

这些数字是用导出的 `model.onnx`、按软件里同样的预处理算出来的。验证图少的时候它们很粗：只有 10 个划痕，漏 1 个就是一成。

## 6. 效果不好怎么办

按这个顺序查：

1. 看 `problem_images`，改掉漏标、错标的图。
2. 漏检集中在某种样子（很浅的划痕、靠边的孔）：补拍这种样子的图。
3. 良品上误报：把误报的良品图加进训练集，不画框。
4. 小目标漏检：换大一级的尺寸，或者把相机视野拍小。
5. 图少、摘要里 AP50 还很低：把 `--epochs` 加大一倍再试。
6. 验证很好、上产线不好：产线的光源、角度和训练图不一样，去产线上补拍。

训练从 DINOv2 骨干加随机的检测头开始，没有用在大量图片上训练过的检测头，所以图少时比用 RF-DETR 官方权重微调要差一些；
不用官方权重的原因见第 8 节。

## 7. 放到工控机上用

输出目录里有四个文件：

| 文件 | 用途 |
|---|---|
| `model.onnx`、`model.json` | 拷到工控机，两个要放在同一个目录 |
| `train_report.json` | 留着，记录了参数、版本和结果 |
| `checkpoint.pth` | 留着，以后接着训练用；工控机上用不到 |

拷贝、在流程里选用、测耗时，见 [prepare-models.md](prepare-models.md) 第 5、6 节。流程里要不要判 NG，用
`judge.detections` 按个数、面积设。

换了新模型，先用以前的图在试跑面板里跑一遍，确认没有变差，再上产线。

## 8. 许可证

- 训练默认从 Meta 的 DINOv2 ViT-S/14 骨干开始（Apache-2.0），RF-DETR 的代码也是 Apache-2.0。这样训练出来的模型默认声明为
  Apache-2.0，可以随产品发布和商用。交付时附上 Apache-2.0 的许可证文本。
- **不能用 RF-DETR 官方权重做起点。** 它很可能在 Objects365 上训练过，这个数据集只允许学术用途。工具能认出官方权重，会直接报错。
- 训练图片必须是自己有权使用的。网上下载的公开数据集多半只许非商用，不要用来训练要交付的模型。
- `--init` 填自己以前的检查点时，要用 `--license` 写明那个模型的许可证。
