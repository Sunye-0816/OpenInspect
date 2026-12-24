# open62541 1.4.23

OPC UA 的 C 实现，只给检测服务 `oi_station` 当 OPC UA 服务器用。

- 上游：<https://github.com/open62541/open62541>，标签 `v1.4.23`（提交 `215db5e58e964909607050b7b5ce051da64e6255`，2026-12-11）。
- 许可证：MPL-2.0（`LICENSE`），部分插件 CC0-1.0（`LICENSE-CC0`），合并进来的小段第三方代码见 `LICENSE-deps.txt`。
- `open62541.c`、`open62541.h` 是用上游自带的“合并成单个文件”功能生成的，**生成以后没有改动，也不要改**：MPL-2.0 按文件算，
  改了就要公开改过的文件。源码就在本仓库里，也可以按下面的命令重新生成。

| 文件 | SHA256 |
|---|---|
| `open62541.c` | `ebd83aab6a1409f005cdb686c8a1c796e951fbaffa3c75c11f57eab124144477` |
| `open62541.h` | `f8ff3780fe05a940f95ef0256a6f5dbcee4ca10e94b4810428cce65c70b1d784` |

## 重新生成

需要 CMake、Ninja、C 编译器和 Python 3。编译目录要放在源码里的 `build/`，因为文件里的注释带着相对路径，放在别处 SHA256 会不一样。

```sh
git clone --depth 1 --branch v1.4.23 https://github.com/open62541/open62541
cmake -S open62541 -B open62541/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DOPEN62541_VERSION=v1.4.23 -DUA_ENABLE_AMALGAMATION=ON -DUA_AMALGAMATION_MULTIARCH=ON \
  -DUA_ENABLE_ENCRYPTION=OFF -DUA_ENABLE_PUBSUB=OFF -DUA_ENABLE_PUBSUB_INFORMATIONMODEL=OFF \
  -DUA_ENABLE_HISTORIZING=OFF -DUA_ENABLE_DISCOVERY=OFF -DUA_ENABLE_JSON_ENCODING=OFF \
  -DUA_ENABLE_DIAGNOSTICS=OFF -DUA_ENABLE_SUBSCRIPTIONS_EVENTS=OFF -DUA_ENABLE_NODEMANAGEMENT=OFF
ninja -C open62541/build open62541-amalgamation-source open62541-amalgamation-header
sha256sum open62541/build/open62541.c open62541/build/open62541.h
```

- `UA_AMALGAMATION_MULTIARCH`：同一份文件在 Windows、macOS、Linux 上都能编译。
- 用不到的功能都关掉，少编译代码，也少受漏洞影响：发布订阅、历史数据、发现服务、JSON 编码、诊断、事件、远程增删节点。
- 加密的插件总是在合并好的文件里，生成时开不开都一样，由编译宏 `UA_ENABLE_ENCRYPTION_OPENSSL` 决定编不编。`OI_WITH_OPENSSL=ON` 时编
  `apps/oi_station/open62541_openssl.c`，它包含 `open62541.c`，并按行号给两个重名的常量改名（上游合并文件时留下的问题），所以升级以后要核对里面的行号。

## 升级

2026 年公开过多个漏洞，1.4.x 出新的补丁版本就跟着升级：改标签重新生成，更新本文件和 `third_party/dependencies.json` 里的
版本、提交和 SHA256，核对 `apps/oi_station/open62541_openssl.c` 里的行号，再跑一遍 `ctest`（`OI_WITH_OPENSSL` 开、关各一次）。
