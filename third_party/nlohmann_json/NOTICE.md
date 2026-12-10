# nlohmann/json

- 上游：<https://github.com/nlohmann/json>，版本 3.12.0
- `nlohmann/json.hpp`：发布页的单头文件 <https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp>，
  SHA256 `aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63`
- `LICENSE.MIT`、`LICENSES/Apache-2.0.txt`：标签 `v3.12.0` 里的同名文件
- 原样复制，没有改动。

许可证：库本身是 MIT（`LICENSE.MIT`）。头文件里还带着几段别人的代码，文件里各自有说明：
Bjoern Hoehrmann 的 UTF-8 解码器和 Florian Loitsch 的 Grisu2（都是 MIT）、Evan Nemerson 的 Hedley
（上游是 CC0-1.0）、几行 Google Abseil 的代码（Apache-2.0，全文见 `LICENSES/Apache-2.0.txt`，
只在 C++14 以前编译）。所以登记的许可证是 `MIT AND Apache-2.0 AND CC0-1.0`。

只给 `apps/` 下的程序和它们的测试用，核心和插件不用（见 `third_party/dependencies.json`）。
