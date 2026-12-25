// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Python 算子的状态和列表。App 收到 python_changed、config_changed、run_state 和 welcome 时调用 pythonChanged。

import { api } from "./api/client";
import { makeLibrary } from "./libraryList";

const library = makeLibrary(api.python, "读 Python 算子出错");

export const pythonChanged = library.changed;
export const usePython = library.useList;
