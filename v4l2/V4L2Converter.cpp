// Copyright 2026 The Android Open Source Project
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define ATRACE_TAG ATRACE_TAG_VIDEO
#define LOG_TAG "V4L2Converter"

#include <v4l2_codec2/v4l2/V4L2Converter.h>

#include <string.h>

#include <base/bind.h>
#include <log/log.h>
#include <utils/Trace.h>

#include <v4l2_codec2/common/VideoPixelFormat.h>

namespace android {
namespace {

constexpr size_t kNumDstBuffers = 32;

}  // namespace

// static
bool V4L2Converter::IsSupported(uint32_t srcFourcc, uint32_t dstFourcc) {
    return V4L2Device::hasConverter(srcFourcc, dstFourcc);
}

// static
std::unique_ptr<V4L2Converter> V4L2Converter::Create(
        uint32_t debugStreamId, uint32_t srcFourcc, uint32_t dstFourcc,
        scoped_refptr<::base::SequencedTaskRunner> taskRunner, ErrorCB errorCb) {
    std::unique_ptr<V4L2Converter> converter(new V4L2Converter(
            debugStreamId, srcFourcc, dstFourcc, std::move(taskRunner), std::move(errorCb)));
    if (!converter->initialize()) return nullptr;
    return converter;
}

V4L2Converter::V4L2Converter(uint32_t debugStreamId, uint32_t srcFourcc, uint32_t dstFourcc,
                             scoped_refptr<::base::SequencedTaskRunner> taskRunner,
                             ErrorCB errorCb)
      : mSrcFourcc(srcFourcc),
        mDstFourcc(dstFourcc),
        mDebugStreamId(debugStreamId),
        mTaskRunner(std::move(taskRunner)),
        mErrorCb(std::move(errorCb)) {
    mWeakThis = mWeakThisFactory.GetWeakPtr();
}

V4L2Converter::~V4L2Converter() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    mWeakThisFactory.InvalidateWeakPtrs();
    if (mDevice) mDevice->stopPolling();
    for (auto* queue : {&mSrcQueue, &mDstQueue}) {
        if (!*queue) continue;
        (*queue)->streamoff();
        (*queue)->deallocateBuffers();
        *queue = nullptr;
    }
    mDevice = nullptr;
}

bool V4L2Converter::initialize() {
    mDevice = V4L2Device::create(mDebugStreamId);
    if (!mDevice->openConverter(mSrcFourcc, mDstFourcc)) {
        ALOGE("No %s -> %s converter", fourccToString(mSrcFourcc).c_str(),
              fourccToString(mDstFourcc).c_str());
        return false;
    }

    mSrcQueue = mDevice->getQueue(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    mDstQueue = mDevice->getQueue(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
    if (!mSrcQueue || !mDstQueue) return false;

    return mDevice->startPolling(
            mTaskRunner, ::base::BindRepeating(&V4L2Converter::serviceDeviceTask, mWeakThis),
            ::base::BindRepeating(&V4L2Converter::onError, mWeakThis));
}

bool V4L2Converter::setSource(const ui::Size& size, size_t numBuffers) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (!mJobs.empty()) {
        ALOGE("%s(): %zu jobs in flight", __func__, mJobs.size());
        return false;
    }

    mSrcQueue->streamoff();
    mSrcQueue->deallocateBuffers();

    const auto format = mSrcQueue->setFormat(mSrcFourcc, size, 0);
    if (!format || format->fmt.pix_mp.width != static_cast<uint32_t>(size.width) ||
        format->fmt.pix_mp.height != static_cast<uint32_t>(size.height)) {
        ALOGE("Source %s %dx%d rejected", fourccToString(mSrcFourcc).c_str(), size.width,
              size.height);
        return false;
    }
    if (mSrcQueue->allocateBuffers(numBuffers, V4L2_MEMORY_DMABUF) < numBuffers) {
        ALOGE("Failed to allocate %zu source buffers", numBuffers);
        return false;
    }
    if (!mSrcQueue->streamon()) return false;

    mSrcSize = size;
    ALOGI("Source %s %dx%d, %zu buffers", fourccToString(mSrcFourcc).c_str(), size.width,
          size.height, numBuffers);
    return true;
}

bool V4L2Converter::setDestination(const ui::Size& size, uint32_t stride) {
    mDstQueue->streamoff();
    mDstQueue->deallocateBuffers();
    mDstKeyToId.clear();
    mDstSize = ui::Size();
    mDstStride = 0;

    const auto format =
            mDstQueue->setFormat(mDstFourcc, ui::Size(static_cast<int32_t>(stride), size.height), 0);
    if (!format || format->fmt.pix_mp.width != stride ||
        format->fmt.pix_mp.height != static_cast<uint32_t>(size.height) ||
        format->fmt.pix_mp.plane_fmt[0].bytesperline != stride) {
        ALOGE("Destination %s %ux%d rejected", fourccToString(mDstFourcc).c_str(), stride,
              size.height);
        return false;
    }

    if (stride != static_cast<uint32_t>(size.width)) {
        struct v4l2_selection sel;
        memset(&sel, 0, sizeof(sel));
        sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sel.target = V4L2_SEL_TGT_COMPOSE;
        sel.r.width = size.width;
        sel.r.height = size.height;
        if (mDevice->ioctl(VIDIOC_S_SELECTION, &sel) != 0 ||
            sel.r.width != static_cast<uint32_t>(size.width) ||
            sel.r.height != static_cast<uint32_t>(size.height)) {
            ALOGE("Compose %dx%d in %u stride rejected", size.width, size.height, stride);
            return false;
        }
    }

    if (mDstQueue->allocateBuffers(kNumDstBuffers, V4L2_MEMORY_DMABUF) == 0) {
        ALOGE("Failed to allocate destination buffers");
        return false;
    }
    if (!mDstQueue->streamon()) return false;

    mDstSize = size;
    mDstStride = stride;
    ALOGI("Destination %s %dx%d stride %u", fourccToString(mDstFourcc).c_str(), size.width,
          size.height, stride);
    return true;
}

bool V4L2Converter::process(size_t srcId, const std::vector<int>& srcFds, uint32_t dstKey,
                            const ui::Size& dstSize, uint32_t dstStride,
                            const std::vector<int>& dstFds, DoneCB doneCb) {
    ATRACE_CALL();
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mError) return false;

    if (dstSize != mDstSize || dstStride != mDstStride) {
        if (!mJobs.empty()) {
            ALOGE("Destination geometry changed with %zu jobs in flight", mJobs.size());
            return false;
        }
        if (!setDestination(dstSize, dstStride)) return false;
    }

    std::optional<V4L2WritableBufferRef> src = mSrcQueue->getFreeBuffer(srcId);
    if (!src) {
        ALOGE("Source buffer %zu busy", srcId);
        return false;
    }

    std::optional<V4L2WritableBufferRef> dst;
    auto it = mDstKeyToId.find(dstKey);
    if (it != mDstKeyToId.end()) {
        dst = mDstQueue->getFreeBuffer(it->second);
    } else if (mDstKeyToId.size() < mDstQueue->allocatedBuffersCount()) {
        const size_t id = mDstKeyToId.size();
        dst = mDstQueue->getFreeBuffer(id);
        if (dst) mDstKeyToId.emplace(dstKey, id);
    }
    if (!dst) dst = mDstQueue->getFreeBuffer();
    if (!dst) {
        ALOGE("No free destination buffer");
        return false;
    }

    const uint32_t seq = mNextSeq++;
    src->setTimeStamp({.tv_sec = static_cast<time_t>(seq), .tv_usec = 0});
    for (size_t i = 0; i < src->planesCount(); i++) {
        src->setPlaneBytesUsed(i, src->getPlaneSize(i));
    }

    if (!std::move(*src).queueDMABuf(srcFds) || !std::move(*dst).queueDMABuf(dstFds)) {
        ALOGE("Failed to queue job %u", seq);
        onError();
        return false;
    }

    mJobs.push_back({seq, std::move(doneCb)});
    return true;
}

void V4L2Converter::reset() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    mDevice->stopPolling();
    mSrcQueue->streamoff();
    mDstQueue->streamoff();
    mJobs.clear();

    if (mSrcQueue->allocatedBuffersCount() > 0) mSrcQueue->streamon();
    if (mDstQueue->allocatedBuffersCount() > 0) mDstQueue->streamon();

    if (!mDevice->startPolling(mTaskRunner,
                               ::base::BindRepeating(&V4L2Converter::serviceDeviceTask, mWeakThis),
                               ::base::BindRepeating(&V4L2Converter::onError, mWeakThis))) {
        onError();
    }
}

void V4L2Converter::serviceDeviceTask(bool /*event*/) {
    ATRACE_CALL();
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mError) return;

    while (mSrcQueue->queuedBuffersCount() > 0) {
        auto [ok, buffer] = mSrcQueue->dequeueBuffer();
        if (!ok) {
            onError();
            return;
        }
        if (!buffer) break;
    }

    std::vector<std::pair<DoneCB, bool>> done;
    while (mDstQueue->queuedBuffersCount() > 0) {
        auto [ok, buffer] = mDstQueue->dequeueBuffer();
        if (!ok) {
            onError();
            return;
        }
        if (!buffer) break;

        const uint32_t seq = static_cast<uint32_t>(buffer->getTimeStamp().tv_sec);
        while (!mJobs.empty() && mJobs.front().seq != seq) {
            ALOGW("Job %u lost, got %u", mJobs.front().seq, seq);
            done.emplace_back(std::move(mJobs.front().doneCb), false);
            mJobs.pop_front();
        }
        if (mJobs.empty()) continue;
        done.emplace_back(std::move(mJobs.front().doneCb), true);
        mJobs.pop_front();
    }

    for (auto& [cb, success] : done) std::move(cb).Run(success);
}

void V4L2Converter::onError() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    if (mError) return;
    mError = true;
    mErrorCb.Run();
}

}  // namespace android
