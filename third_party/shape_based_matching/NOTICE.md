# Third-Party Notices for `shape_based_matching`

- 上游仓库：<https://github.com/meiqua/shape_based_matching>
- 分支：`subpixel`
- Commit：`ba9d2ccf8a29afa89ed1341859bad1b1830d23c8`
- 整体许可证：BSD-2-Clause（见本目录 `LICENSE`）

由于上游部分源文件未在文件头保留原始版权与许可证声明，本文件补充各部分的来源与许可证全文。

---

## 1. `line2Dup.h`、`line2Dup.cpp` — 改自 OpenCV `linemod`（BSD-3-Clause）

来源：<https://github.com/opencv/opencv_contrib/blob/3.4/modules/rgbd/src/linemod.cpp>

```text
/*M///////////////////////////////////////////////////////////////////////////////////////
//
//  IMPORTANT: READ BEFORE DOWNLOADING, COPYING, INSTALLING OR USING.
//
//  By downloading, copying, installing or using the software you agree to this license.
//  If you do not agree to this license, do not download, install,
//  copy or use the software.
//
//
//                           License Agreement
//                For Open Source Computer Vision Library
//
// Copyright (C) 2000-2008, Intel Corporation, all rights reserved.
// Copyright (C) 2009, Willow Garage Inc., all rights reserved.
// Third party copyrights are property of their respective owners.
//
// Redistribution and use in source and binary forms, with or without modification,
// are permitted provided that the following conditions are met:
//
//   * Redistribution's of source code must retain the above copyright notice,
//     this list of conditions and the following disclaimer.
//
//   * Redistribution's in binary form must reproduce the above copyright notice,
//     this list of conditions and the following disclaimer in the documentation
//     and/or other materials provided with the distribution.
//
//   * The name of the copyright holders may not be used to endorse or promote products
//     derived from this software without specific prior written permission.
//
// This software is provided by the copyright holders and contributors "as is" and
// any express or implied warranties, including, but not limited to, the implied
// warranties of merchantability and fitness for a particular purpose are disclaimed.
// In no event shall the Intel Corporation or contributors be liable for any direct,
// indirect, incidental, special, exemplary, or consequential damages
// (including, but not limited to, procurement of substitute goods or services;
// loss of use, data, or profits; or business interruption) however caused
// and on any theory of liability, whether in contract, strict liability,
// or tort (including negligence or otherwise) arising in any way out of
// the use of this software, even if advised of the possibility of such damage.
//
//M*/
```

---

## 2. `cuda_icp/geometry.h` — 改自 `tinyrenderer`（Zlib）

来源：<https://github.com/ssloy/tinyrenderer/blob/master/LICENSE.txt>

```text
Tiny Renderer, https://github.com/ssloy/tinyrenderer
Copyright Dmitry V. Sokolov

This software is provided 'as-is', without any express or implied warranty.
In no event will the authors be held liable for any damages arising from the use of this software.
Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it freely,
subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not claim that you wrote the original software. If you use this software in a product, an acknowledgment in the product documentation would be appreciated but is not required.
2. Altered source versions must be plainly marked as such, and must not be misrepresented as being the original software.
3. This notice may not be removed or altered from any source distribution.
```

---

## 3. `cuda_icp/icp.h`、`cuda_icp/icp.cpp` — 参考 Open3D（MIT）

来源：<https://github.com/isl-org/Open3D/blob/main/LICENSE>

```text
The MIT License (MIT)

Open3D: www.open3d.org
Copyright (c) 2018-2026 www.open3d.org

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.

SPDX-License-Identifier: MIT
```

---

## 4. `cuda_icp/scene/edge_scene/edge_scene.cpp` — 包含改自 `EdgesSubPix` 的亚像素边缘提取代码（BSD-3-Clause）

来源：<https://github.com/songyuncen/EdgesSubPix/blob/master/LICENSE>

```text
Copyright (c) 2015, songyuncen
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright notice, this
  list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright notice,
  this list of conditions and the following disclaimer in the documentation
  and/or other materials provided with the distribution.

* Neither the name of EdgesSubPix nor the names of its
  contributors may be used to endorse or promote products derived from
  this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

---

## 5. `MIPP/` — MIPP SIMD 封装库（MIT 与 Zlib）

来源：<https://github.com/aff3ct/MIPP>

`MIPP/mipp.h` 及相关实现文件采用 MIT 许可证（原文位于 `MIPP/mipp.h` 文件头）：

```text
The MIT License (MIT)
Copyright (c) 2016 MIPP
Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:
The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.
THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

`MIPP/math/avx512_mathfun.h`（Copyright (C) 2017 Adrien Cassagne）为 MIT 许可证。

`MIPP/math/sse_mathfun.h`（Copyright (C) 2007 Julien Pommier）、
`MIPP/math/neon_mathfun.h`（Copyright (C) 2011 Julien Pommier）、
`MIPP/math/avx_mathfun.h`（Copyright (C) 2012 Giovanni Garberoglio）文件头内自带 Zlib 许可证声明：

```text
This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not
   claim that you wrote the original software. If you use this software
   in a product, an acknowledgment in the product documentation would be
   appreciated but is not required.
2. Altered source versions must be plainly marked as such, and must not be
   misrepresented as being the original software.
3. This notice may not be removed or altered from any source distribution.

(this is the zlib license)
```

---

## 6. OpenInspect 跨平台编译修改记录

上游源码保持原样，仅做以下 5 处编译与运行必需的最小改动（每处源码中均标有 `// OpenInspect:` 注释）：

1. `line2Dup.h`：移除未使用的 `#include <opencv2/highgui/highgui.hpp>`（OpenInspect 的 OpenCV 构建不启用 `highgui`）。
2. `cuda_icp/scene/common.h`：移除未使用的 `#include <opencv2/highgui/highgui.hpp>`（同上）。
3. `cuda_icp/scene/edge_scene/edge_scene.cpp`：将已移除的 OpenCV 3 宏 `CV_BGR2GRAY` 替换为 `cv::COLOR_BGR2GRAY`。
4. `line2Dup.cpp`：在 `Timer::out` 中以 `#ifdef OI_SBM_TIMING` 控制计时日志输出，默认关闭每次 `match()` 往标准输出打印耗时。
5. `cuda_icp/scene/edge_scene/edge_scene.h`：在 `Scene_edge::query` 将坐标转为 `size_t` 前先在 `float` 上检查 `0 <= fx < width`、`0 <= fy < height`（取反形式同时过滤 `NaN`），避免越界负坐标在截断或 ARM64 饱和转换下被误当作第 0 行/列，以及负值/`NaN`/极大值转 `size_t` 的未定义行为。
