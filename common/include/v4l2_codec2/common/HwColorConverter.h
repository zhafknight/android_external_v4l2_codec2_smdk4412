// Copyright 2026 The Android Open Source Project
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMMON_HW_COLOR_CONVERTER_H
#define ANDROID_V4L2_CODEC2_COMMON_HW_COLOR_CONVERTER_H

#include <stdint.h>

#include <sys/types.h>

#include <array>
#include <memory>

#include <android-base/unique_fd.h>

namespace android {

// RGBA/BGRA -> NV12 on Exynos4: G2D reorders channels to BGRX, FIMC does the CSC.
class HwColorConverter {
public:
    static std::unique_ptr<HwColorConverter> create(uint32_t width, uint32_t height,
                                                    uint32_t dstStride, uint32_t dstHeight,
                                                    uint32_t dstCount);
    ~HwColorConverter();

    bool convert(int srcFd, uint32_t srcStride, bool srcIsBgra, int dstFd, uint32_t dstIndex);

private:
    HwColorConverter(uint32_t width, uint32_t height, uint32_t dstStride, uint32_t dstHeight);
    bool initialize(uint32_t dstCount);
    bool setupG2d(uint32_t srcStride, bool srcIsBgra);
    bool runG2d(int srcFd);
    uint32_t srcIndex(int srcFd);
    bool runFimc(int dstFd, uint32_t dstIndex);

    const uint32_t mWidth;
    const uint32_t mHeight;
    const uint32_t mDstStride;
    const uint32_t mDstHeight;

    base::unique_fd mG2d;
    base::unique_fd mFimc;
    base::unique_fd mMidFd;
    uint32_t mMidSize = 0;
    uint32_t mSrcStride = 0;
    bool mSrcIsBgra = false;
    bool mG2dStreaming = false;

    static constexpr uint32_t kSrcSlots = 8;
    std::array<ino_t, kSrcSlots> mSrcIno{};
    uint32_t mSrcNext = 0;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMMON_HW_COLOR_CONVERTER_H
