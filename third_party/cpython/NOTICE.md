# Python 算子的运行环境

安装包里可选的“Python 算子”组件带三个官方包，原样下载（`cmake/OiPythonRuntime.cmake` 写着地址和 SHA256），这里不放它们的代码，
只放漏带的许可证文本，OpenCV 漏带的在 `third_party/opencv-python-headless/`：

| 包 | 自己带的许可证 | 装到哪里 |
|---|---|---|
| CPython 3.12.16，python-build-standalone 的 `20261215` 版 | `LICENSE.txt`，pip 的在它的 `dist-info/licenses/` | `licenses/cpython/` |
| numpy 2.5.5 | `LICENSE.txt`（含 OpenBLAS、GCC 运行库） | `licenses/numpy/` |
| opencv-python-headless 5.1.0.95 | `LICENSE.txt`、`LICENSE-3RD-PARTY.txt` | `licenses/opencv-python-headless/` |

`LICENSES/` 里的：

- `cpython.txt`、`openssl-3.txt`、`sqlite.txt`、`libffi.txt`、`expat.txt`、`mpdecimal.txt`、`liblzma.txt`、`zlib.txt`、`zlib-ng.txt`：
  编进 Python 或者以 DLL 带着的库。来自同一版的完整包
  `cpython-3.12.16+20261215-x86_64-pc-windows-msvc-pgo-full.tar.zst`
  （SHA256 `87475d9bc1e8ede9fb01ccca6682302bc57ef2a8ea8e63cc489303a36b8f0e58`）的 `python/licenses/`，我们用的精简包里没有这个目录。
  `cpython.txt` 比精简包的 `LICENSE.txt` 多了 Python 源码里别人写的那几段的声明。只统一了换行，去掉了行尾空格。

许可证的结论和逐个包里带了什么，见 `third_party/dependencies.json` 的 `CPython (python-build-standalone)`、`numpy`、
`opencv-python-headless` 三条。升级版本时重新对一遍。
