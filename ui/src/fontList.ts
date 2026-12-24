// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模库的列表。App 收到 fonts_changed、config_changed 和 welcome 时调用 fontsChanged。

import { api } from "./api/client";
import { makeLibrary } from "./libraryList";

const library = makeLibrary(async () => (await api.fonts()).fonts, "读字模库出错");

export const fontsChanged = library.changed;
export const useFonts = library.useList;
