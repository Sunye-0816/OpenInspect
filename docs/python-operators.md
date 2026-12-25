# 用 Python 写自己的检测算子

软件自带的算子不够用时，可以用 Python 写一个：写好以后和自带的一样，在流程里拖进去、填参数、试跑、运行。脚本里能用 numpy 和 OpenCV，
别的包可以自己装。

- 这台电脑安装 OpenInspect 时要勾上“Python 算子”（默认不勾），见 [Windows 安装与运维指南](install-windows.md)。
- 存、删脚本和装包要管理员账号；工程师能看脚本和日志，能在流程里用。
- 脚本存成 UTF-8 编码，VS Code 默认就是。
- 脚本就是在这台电脑上运行的程序，来路不明的不要放进来。在 Windows 上它用系统自带的低权限账号跑，改不了程序和设置，但是能联网、能读普通文件。

## 1. 第一个算子

1. 管理员登录界面，打开“模型”页的“Python 算子”，点“新建”，起个名字（小写字母、数字、下划线），选一个最接近的模板：找缺陷、量尺寸、处理图像。
2. 改成要的样子，点“保存”。存以前软件先运行一遍脚本最外层的代码，写错了不存，跳到出错的那一行。
3. 打开“流程”页，左边算子列表的“自己写的（Python）”一组里就有它。拖进去、连上线，用一张图试跑。
4. 试跑没问题就保存流程，开始运行。

一个文件写一个算子，文件名就是算子的名字。最短的一个是这样，存成 `brightness.py`，流程里就是 `python.brightness`：

```python
import openinspect as oi


class Brightness(oi.Operator):
    label = "平均亮度"
    inputs = [oi.Port("image", oi.Image, "图像")]
    outputs = [oi.Port("measurements", list[oi.Measurement], "亮度")]
    params = [
        oi.Param("lower", 40.0, "最暗", min=0, max=255),
        oi.Param("upper", 220.0, "最亮", min=0, max=255),
    ]

    def run(self, image):
        mean = float(image.mean())
        return [oi.Measurement("平均亮度", mean, lower=self.lower, upper=self.upper)]
```

- 名字、端口和参数写在类里，界面照着它们显示。改了端口或参数的名字以后，用着它的流程要打开看一眼。
- `run()` 每张图运行一次，参数就是输入端口。`init()` 可以不写，写了就在开始运行前运行一次，用来加载模型、模板。

## 2. 端口：拿到什么，返回什么

| 脚本里写 | 是什么 |
|---|---|
| `oi.Image` | 图像，就是 numpy 数组：`高×宽`，或者 `高×宽×通道`；`uint8`、`uint16` 或 `float32`；彩色按 B、G、R，和 OpenCV 一样 |
| `list[oi.Detection]` | 找到的目标：缺陷、零件、条码、一行字 |
| `list[oi.Measurement]` | 测量值，带上下限和合不合格 |
| `oi.Pose2D`、`list[oi.Pose2D]` | 位置和角度，定位算子给的就是这种 |
| `oi.Region` | 一块区域：正矩形、旋转矩形、多边形或掩膜 |
| `list[oi.Line2D]`、`list[oi.Circle2D]` | 直线、圆 |
| `oi.AnomalyResult` | 缺陷检测的分数和热力图 |
| `bool`、`int`、`float`、`str` | 一个值 |

两个算子的线能不能连，看类型是不是一样，和自带的算子也是这样连。

- 输入的图只能读，要改先 `image = image.copy()`。
- 几个输出时返回字典：`{"detections": [...], "measurements": [...]}`，每个输出都要有；只有一个输出时可以直接返回它的值。
- 输出的图和第一张输入图一样大时，自动带上它的标定，后面的测量照样能换算成毫米。

### 结果怎么写

```text
oi.Measurement(名字, 值, 单位="", lower=下限, upper=上限)
    写了上下限就自动判合格不合格；都不写就只报数，不影响总判定。也可以自己写 verdict=True 或 False。

oi.Detection(类别, 框, 把握=1.0, contours=[轮廓], mask=掩膜, mask_x=…, mask_y=…, text=读出来的字)
    框是一个 oi.Region。contours 可以直接放 cv2.findContours 给的轮廓。

oi.Region.from_xywh(*cv2.boundingRect(轮廓))          正矩形
oi.Region.from_rotated_rect(cv2.minAreaRect(轮廓))    旋转矩形
oi.Region.from_polygon(轮廓)                          多边形
oi.Region.from_mask(掩膜)                             和图一样大，不是 0 的算里面
区域.crop(image)                                      图上包住它的那一块
区域.to_xywh()                                        包住它的正矩形：左上角和宽高，整数

oi.Pose2D(x, y, 角度)    oi.Line2D((x1, y1), (x2, y2))    oi.Circle2D((x, y), 半径)
```

- 坐标是原图的像素，左上角那个像素的中心是 (0, 0)，和 OpenCV 一样。
- 角度逆时针为正，和 `cv2.getRotationMatrix2D` 一样，和 `cv2.minAreaRect` 相反。`from_rotated_rect` 已经换算好了。
- 做不下去就抛异常，如 `raise ValueError("图里没有零件")`：这一件算出错，原因显示在界面上，下一件接着做。

## 3. 参数

```text
oi.Param(名字, 默认值, 界面上的名字, min=…, max=…, unit="px", description="…",
         choices=[("bright", "亮"), ("dark", "暗")], advanced=True, needs_stop=True)
```

- 脚本里用 `self.名字` 取值。类型看默认值：`True`、`3`、`0.5`、`"abc"` 分别是开关、整数、小数、文字。
- `min`、`max` 要写就两个都写。`choices` 只给文字用，界面上是下拉框。
- 名字以 `_path` 结尾的文字是文件路径，相对路径从流程文件所在的文件夹算起。
- `advanced=True` 的平时收起来。运行中能改参数，改的时候会重新做一次 `init()`；很慢的（加载大模型）写上 `needs_stop=True`，要停止运行才能改。
- 每个 Python 算子都多一个“最长时间”，默认 2000 毫秒。一次超过这么久就停掉它，这一件算出错，报错里写着停在哪一行。跑得慢的脚本把它调大。

类里还能写：`summary` 一句话说明；`version` 版本；`side_effects = True` 表示会写 PLC、发网络消息、写文件，试跑时不运行它；`license` 许可证，
不写就是自己的脚本，不随软件发布。

## 4. 例子

### 跟着定位走

定位算子（如“形状匹配定位”）找到的每个零件，看它中间一块够不够亮：

```python
import cv2
import openinspect as oi


class BrightCenter(oi.Operator):
    label = "零件中间的亮度"
    inputs = [oi.Port("image", oi.Image, "图像"), oi.Port("poses", list[oi.Pose2D], "位置")]
    outputs = [oi.Port("measurements", list[oi.Measurement], "亮度")]
    params = [
        oi.Param("size", 40, "看多大一块", unit="px", min=3, max=2000),
        oi.Param("lower", 100.0, "最暗", min=0, max=255),
    ]

    def run(self, image, poses):
        results = []
        for number, pose in enumerate(poses, 1):
            # 以零件为中心、转正了取一块，零件歪着放也一样
            turn = cv2.getRotationMatrix2D((pose.x_px, pose.y_px), -pose.angle_deg, 1.0)
            turn[0, 2] += self.size / 2 - pose.x_px
            turn[1, 2] += self.size / 2 - pose.y_px
            patch = cv2.warpAffine(image, turn, (self.size, self.size))
            mean = float(patch.mean())
            results.append(oi.Measurement(f"零件 {number} 的亮度", mean, lower=self.lower))
        return results
```

### 和标准件的照片比

照片放在流程文件旁边。`init()` 只读一次照片，不是每张图都读：

```python
import cv2
import numpy as np
import openinspect as oi


class CompareWithGood(oi.Operator):
    label = "和标准件比"
    inputs = [oi.Port("image", oi.Image, "图像")]
    outputs = [
        oi.Port("detections", list[oi.Detection], "不一样的地方"),
        oi.Port("difference", oi.Image, "差多少"),
    ]
    params = [
        oi.Param("good_path", "good.png", "标准件的照片"),
        oi.Param("threshold", 40, "差多少才算", min=1, max=255),
        oi.Param("min_area", 30.0, "最小面积", unit="px²", min=0, max=1e6),
    ]

    def init(self):
        # 路径里有中文时 cv2.imread 打不开，要这样读
        data = np.fromfile(self.good_path, np.uint8)
        good = cv2.imdecode(data, cv2.IMREAD_GRAYSCALE)
        if good is None:
            raise ValueError(f"{self.good_path} 不是图片")
        self.good = cv2.GaussianBlur(good, (5, 5), 0)  # 去掉一点噪声

    def run(self, image):
        gray = image if image.ndim == 2 else cv2.cvtColor(image, cv2.COLOR_BGR2GRAY)
        if gray.shape != self.good.shape:
            raise ValueError("图和标准件的照片不一样大")
        difference = cv2.absdiff(cv2.GaussianBlur(gray, (5, 5), 0), self.good)
        mask = cv2.inRange(difference, self.threshold, 255)
        contours, _ = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
        found = []
        for contour in contours:
            if cv2.contourArea(contour) >= self.min_area:
                box = oi.Region.from_xywh(*cv2.boundingRect(contour))
                found.append(oi.Detection("不一样", box, contours=[contour]))
        return {"detections": found, "difference": difference}
```

### 用训练好的模型

检测、分割、缺陷模型用自带的“目标检测”“缺陷检测”等算子跑，它们会用显卡；把 `list[oi.Detection]` 接到自己的脚本里再判断。要在脚本里自己
跑模型，把要用的包（如 `onnxruntime`）按第 6 节装上，在 `init()` 里加载。

## 5. 在自己的电脑上写和调试

长一点的脚本用 VS Code 写更方便，还能断点：

1. 自己的电脑装 Python 3.12，再装 `python -m pip install numpy opencv-python`。
2. 把工控机上 `C:\Program Files\OpenInspect\bin\python\openinspect` 这个文件夹拷过来，和脚本放在一起。
3. 在脚本最后加几行，直接运行这个文件：

   ```python
   if __name__ == "__main__":
       print(oi.run_file(Brightness, "a.png", upper=200.0))
   ```

   `run_file` 的检查和在软件里一样，这几行在软件里不会运行，不用删。
4. 写好以后在“Python 算子”里点“上传 .py 文件”。

也可以把 `.py` 直接拷进工控机的 `C:\ProgramData\OpenInspect\python\`，重启服务以后就认，或者在界面里打开它存一次。

## 6. 装别的包

工控机多半不上网，所以在别的电脑上下载，拿过来装：

1. 在能上网、装了 Python 的电脑上运行下面的命令，把 `scikit-image` 换成要的包。它用到的别的包会一起下到 `wheels` 文件夹：

   ```bat
   python -m pip download scikit-image -d wheels --only-binary=:all: --platform win_amd64 --python-version 3.12
   ```

2. 管理员在“Python 算子”里点“装别的包”，把 `wheels` 里的文件全部选上，点“安装”。numpy 和 OpenCV 软件自带，会自动跳过。
3. 提示还缺别的包时，把缺的也下好，补选进来再点一次。

- 要么全部装上，要么都不装；换版本就把新的再装一遍。
- 正在运行的工位接着用原来的，停止再开始才用新的。
- 不能换掉软件自带的 numpy 和 OpenCV。要用别的版本的 numpy 的包，换一个配得上的版本装。
- 包的许可证让不让这样用，由装的人自己看清楚。

## 7. 出了问题

| 看到的 | 怎么办 |
|---|---|
| 存的时候“没存，脚本有错” | 照着写的行号改。完整的报错点开看 |
| 列表里标着“脚本有错” | 服务启动时没读成，流程里也用不了。点开看是第几行；说少了某个包的，按第 6 节装 |
| 列表里标着“还没用上” | 在界面外面改过、拷进来的，打开存一次 |
| 运行时说 `run() took longer than … ms` | 太慢或者死循环，报错里有停在哪一行。把“最长时间”调大，或者改快 |
| 运行时说进程退出了 | 脚本里的某个库崩了。这一件算出错，软件自己重新起，下一件照常；日志里写着崩在哪 |
| 想看中间的结果 | 脚本里用 `print()`，内容在“看日志”里；或者多加一个图像输出，试跑时直接看图 |

- 日志在 `C:\ProgramData\OpenInspect\python\.log\<名字>.txt`，界面里“看日志”看的就是它。
- 脚本用相对路径写的文件在 `C:\ProgramData\OpenInspect\python\.work\<名字>\`，别的地方它写不了。
- 每个用到 Python 算子的节点是一个单独的进程，载入 numpy 和 OpenCV 以后占约 42 MB 内存；500 万像素的黑白图来回一次约多花 0.5 毫秒。
- 换掉、删除脚本以前自动留一份在数据目录的 `backups` 里。
