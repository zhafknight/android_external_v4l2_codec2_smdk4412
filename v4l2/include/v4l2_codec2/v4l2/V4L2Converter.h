// Copyright 2026 The Android Open Source Project
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_V4L2_V4L2_CONVERTER_H
#define ANDROID_V4L2_CODEC2_V4L2_V4L2_CONVERTER_H

#include <deque>
#include <map>
#include <memory>
#include <vector>

#include <base/callback.h>
#include <base/memory/weak_ptr.h>
#include <base/sequenced_task_runner.h>
#include <ui/Size.h>

#include <v4l2_codec2/v4l2/V4L2Device.h>

namespace android {

// Hardware colour/layout converter backed by a V4L2 mem2mem node, e.g. the
// Exynos FIMC post-processor turning MFC v5 NV12MT tiles into linear NV12.
class V4L2Converter {
public:
    using DoneCB = ::base::OnceCallback<void(bool success)>;
    using ErrorCB = ::base::RepeatingClosure;

    static std::unique_ptr<V4L2Converter> Create(
            uint32_t debugStreamId, uint32_t srcFourcc, uint32_t dstFourcc,
            scoped_refptr<::base::SequencedTaskRunner> taskRunner, ErrorCB errorCb);
    static bool IsSupported(uint32_t srcFourcc, uint32_t dstFourcc);

    ~V4L2Converter();

    bool setSource(const ui::Size& size, size_t numBuffers);
    bool process(size_t srcId, const std::vector<int>& srcFds, uint32_t dstKey,
                 const ui::Size& dstSize, uint32_t dstStride, const std::vector<int>& dstFds,
                 DoneCB doneCb);
    void reset();

    size_t pending() const { return mJobs.size(); }

private:
    struct Job {
        uint32_t seq;
        DoneCB doneCb;
    };

    V4L2Converter(uint32_t debugStreamId, uint32_t srcFourcc, uint32_t dstFourcc,
                  scoped_refptr<::base::SequencedTaskRunner> taskRunner, ErrorCB errorCb);
    bool initialize();
    bool setDestination(const ui::Size& size, uint32_t stride);
    void serviceDeviceTask(bool event);
    void onError();

    const uint32_t mSrcFourcc;
    const uint32_t mDstFourcc;
    const uint32_t mDebugStreamId;

    scoped_refptr<V4L2Device> mDevice;
    scoped_refptr<V4L2Queue> mSrcQueue;
    scoped_refptr<V4L2Queue> mDstQueue;

    ui::Size mSrcSize;
    ui::Size mDstSize;
    uint32_t mDstStride = 0;
    std::map<uint32_t, size_t> mDstKeyToId;

    std::deque<Job> mJobs;
    uint32_t mNextSeq = 0;
    bool mError = false;

    scoped_refptr<::base::SequencedTaskRunner> mTaskRunner;
    ErrorCB mErrorCb;

    ::base::WeakPtr<V4L2Converter> mWeakThis;
    ::base::WeakPtrFactory<V4L2Converter> mWeakThisFactory{this};
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_V4L2_V4L2_CONVERTER_H
