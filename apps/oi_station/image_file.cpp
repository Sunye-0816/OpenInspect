// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "image_file.h"

#include <string>

#if defined(OI_STATION_WITH_OPENCV)
#include "oi/cv_bridge.h"
#include "oi/cv_imgio.h"
#endif

namespace oi {
namespace station {

bool canSaveImages() {
#if defined(OI_STATION_WITH_OPENCV)
    return true;
#else
    return false;
#endif
}

Status saveImageFile(const std::string& utf8_path, const Image& image) {
#if defined(OI_STATION_WITH_OPENCV)
    if (image.empty()) {
        return Status(StatusCode::kInvalidArgument, "cannot write an empty image: " + utf8_path);
    }
    return writeImageFile(utf8_path, toMat(image));
#else
    (void)image;
    return Status(StatusCode::kUnavailable,
                  "cannot write " + utf8_path +
                      ": saving images needs OpenCV; build oi_station with an -opencv or "
                      "-camera preset");
#endif
}

}  // namespace station
}  // namespace oi
