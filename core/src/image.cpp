// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/types.h"

namespace oi {

Image Image::allocate(int w, int h, int c, PixelDepth d) {
    Image img;
    img.width = w;
    img.height = h;
    img.channels = c;
    img.depth = d;
    img.stride = static_cast<std::size_t>(w) * c * bytesPerSample(d);
    img.data = std::shared_ptr<std::uint8_t[]>(new std::uint8_t[img.stride * h]());
    return img;
}

}  // namespace oi
