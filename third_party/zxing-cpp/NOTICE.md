# ZXing-C++ 3.2.2

一维码和二维码的解码库，给读码算子 `read.code` 用。

- 上游：<https://github.com/zxing-cpp/zxing-cpp>，标签 `v3.2.2`（提交 `16f1d281f280700abb73ea14b16f6af197a98a09`）。
- 许可证：Apache-2.0（`LICENSE`）。`src/libzueci/` 是 libzueci（字符集转换，BSD-3-Clause）。它的源文件只写了版权和 SPDX 编号，
  许可证全文按 SPDX 的 BSD-3-Clause 文本写在 `LICENSE-libzueci`。
- `src/` 照上游 `core/src/` 原样复制，**没有改动，也不要改**。只取读码要用的文件：写码的部分（libzint 和各种 Writer、Encoder）和
  C、Qt 接口没有带。
- `generated/Version.h` 是上游的 CMake 按 `core/Version.h.in` 生成的，里面定了编哪些码制。

`src/` 里全部文件的校验值（在本目录运行下面的命令）：`a4c27a6e571928a56ac74a479fe7400b9e0ad06ee998a39d08cf15b95129d7bb`

```sh
find src -type f | LC_ALL=C sort | xargs sha256sum | sha256sum
```

## 重新取一份

需要 CMake、Ninja 和支持 C++20 的编译器。编一遍只读码的库，编译时用到的文件就是要带的文件：

```sh
git clone --depth 1 --branch v3.2.2 https://github.com/zxing-cpp/zxing-cpp
cmake -S zxing-cpp/core -B zxing-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DZXING_READERS=ON -DZXING_WRITERS=OFF -DZXING_DISABLE_PCH=ON
ninja -C zxing-build
ninja -C zxing-build -t deps | grep -o '[^ ]*/core/src/[^ ]*' | sort -u   # 要带的文件，另加 src/libzueci/README.md
cp zxing-build/Version.h generated/Version.h
```

## 编译

- 库要用 C++20 编译，公开的头文件（`ReadBarcode.h`、`ReaderOptions.h` 等）是 C++17。只有这个第三方库按 C++20 编。
- 要定义 `ZXING_INTERNAL`，头文件目录是 `src/` 和 `generated/`。
- 图上噪声多时它可能抛异常（例如 `std::invalid_argument`），调用的地方都要接住。
