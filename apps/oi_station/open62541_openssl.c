// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 带上 OPC UA 加密时（OI_WITH_OPENSSL=ON）编这个文件，代替 third_party/open62541/open62541.c。
//
// 上游把源码合并成单个文件后，客户端和 OpenSSL 插件各有一个文件内的常量叫
// openssl_PEM_PRE，内容不一样，编不过。 第三方源码不能改（见它的
// NOTICE.md），所以在这里按行号给两个常量各起一个名字：前两行是客户端的定义和用处，后两行是插件的。
// 升级 open62541 后行号会变，那时编译会报 oi_pem_pre_<行号> 没有定义，照新的行号改。

#define OI_PASTE_AGAIN(a, b) a##b
#define OI_PASTE(a, b) OI_PASTE_AGAIN(a, b)
#define openssl_PEM_PRE OI_PASTE(oi_pem_pre_, __LINE__)

#define oi_pem_pre_61741 oi_pem_pre_client
#define oi_pem_pre_61777 oi_pem_pre_client
#define oi_pem_pre_91215 oi_pem_pre_plugin
#define oi_pem_pre_91242 oi_pem_pre_plugin

#include "open62541.c"
