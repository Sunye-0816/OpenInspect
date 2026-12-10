# Monocypher

- 上游：<https://monocypher.org/>，版本 4.0.3
- 发布包 <https://monocypher.org/download/monocypher-4.0.3.tar.gz>，
  SHA256 `8cc9bc341a66249016db9bd70e9142d8d0aef9945973744b1ac05dbc55d8ee66`（SHA-512 和官网公布的一致）
- 只取了其中三个文件，原样复制，没有改动：
  - `src/monocypher.c`，SHA256 `57eb914fc88136119bd41655cccb8c250048bf54d470540625186f8ab16f64be`
  - `src/monocypher.h`，SHA256 `c494da712122da7ff679fdcf318a5317e84972b6c950fe9d896212947797facd`
  - `LICENCE.md`
- 许可证：BSD-2-Clause 或 CC0-1.0 二选一，本项目按 BSD-2-Clause 用（见 `LICENCE.md`）。

只给 `apps/oi_station` 算账号文件里的 Argon2id 密码哈希（`crypto_argon2`）和擦除内存（`crypto_wipe`），
按 C++ 编译并放进命名空间（`MONOCYPHER_CPP_NAMESPACE`，上游支持的用法）。随机数用操作系统的。
