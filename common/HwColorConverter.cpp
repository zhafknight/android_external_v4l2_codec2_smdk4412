// Copyright 2026 The Android Open Source Project
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "HwColorConverter"

#include <v4l2_codec2/common/HwColorConverter.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <string>

#include <linux/videodev2.h>
#include <log/log.h>
#include <utils/Trace.h>

namespace android {
namespace {

constexpr int kPollTimeoutMs = 200;

int xioctl(int fd, unsigned long req, void* arg) {
    int ret;
    do {
        ret = ioctl(fd, req, arg);
    } while (ret < 0 && errno == EINTR);
    return ret;
}

base::unique_fd openVideoNode(const char* name) {
    DIR* dir = opendir("/sys/class/video4linux");
    if (!dir) return {};
    base::unique_fd fd;
    while (dirent* ent = readdir(dir)) {
        if (strncmp(ent->d_name, "video", 5)) continue;
        std::ifstream f(std::string("/sys/class/video4linux/") + ent->d_name + "/name");
        std::string n;
        std::getline(f, n);
        if (n != name) continue;
        fd.reset(open((std::string("/dev/") + ent->d_name).c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
        break;
    }
    closedir(dir);
    return fd;
}

uint32_t dmabufSize(int fd) {
    off_t size = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    return size > 0 ? static_cast<uint32_t>(size) : 0;
}

bool waitDone(int fd) {
    pollfd p = {.fd = fd, .events = POLLIN};
    int ret;
    do {
        ret = poll(&p, 1, kPollTimeoutMs);
    } while (ret < 0 && errno == EINTR);
    return ret > 0 && !(p.revents & POLLERR);
}

bool streamOn(int fd, v4l2_buf_type type) {
    int t = type;
    return xioctl(fd, VIDIOC_STREAMON, &t) == 0;
}

void streamOff(int fd, v4l2_buf_type type) {
    int t = type;
    xioctl(fd, VIDIOC_STREAMOFF, &t);
}

bool reqBufs(int fd, v4l2_buf_type type, v4l2_memory mem, uint32_t count) {
    v4l2_requestbuffers req = {};
    req.count = count;
    req.type = type;
    req.memory = mem;
    return xioctl(fd, VIDIOC_REQBUFS, &req) == 0 && req.count >= count;
}

}  // namespace

std::unique_ptr<HwColorConverter> HwColorConverter::create(uint32_t width, uint32_t height,
                                                           uint32_t dstStride, uint32_t dstHeight,
                                                           uint32_t dstCount) {
    std::unique_ptr<HwColorConverter> conv(
            new HwColorConverter(width, height, dstStride, dstHeight));
    if (!conv->initialize(dstCount)) return nullptr;
    return conv;
}

HwColorConverter::HwColorConverter(uint32_t width, uint32_t height, uint32_t dstStride,
                                   uint32_t dstHeight)
      : mWidth(width), mHeight(height), mDstStride(dstStride), mDstHeight(dstHeight) {}

HwColorConverter::~HwColorConverter() {
    if (mFimc.ok()) {
        streamOff(mFimc.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
        streamOff(mFimc.get(), V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
    }
    if (mG2d.ok() && mG2dStreaming) {
        streamOff(mG2d.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT);
        streamOff(mG2d.get(), V4L2_BUF_TYPE_VIDEO_CAPTURE);
    }
}

bool HwColorConverter::initialize(uint32_t dstCount) {
    if ((mWidth | mHeight) & 1) return false;

    mG2d = openVideoNode("s5p-g2d");
    mFimc = openVideoNode("fimc.1.m2m");
    if (!mFimc.ok()) mFimc = openVideoNode("fimc.0.m2m");
    if (!mG2d.ok() || !mFimc.ok()) {
        ALOGW("G2D/FIMC m2m not available");
        return false;
    }

    v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_XRGB32;
    fmt.fmt.pix.width = mWidth;
    fmt.fmt.pix.height = mHeight;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(mG2d.get(), VIDIOC_S_FMT, &fmt) ||
        fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_XRGB32 || fmt.fmt.pix.width != mWidth ||
        fmt.fmt.pix.height != mHeight) {
        ALOGE("G2D does not take XRGB32 %ux%u", mWidth, mHeight);
        return false;
    }
    mMidSize = fmt.fmt.pix.sizeimage;

    if (!reqBufs(mG2d.get(), V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_MMAP, 1)) {
        ALOGE("G2D capture REQBUFS failed: %s", strerror(errno));
        return false;
    }
    v4l2_exportbuffer exp = {};
    exp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    exp.index = 0;
    exp.flags = O_RDWR | O_CLOEXEC;
    if (xioctl(mG2d.get(), VIDIOC_EXPBUF, &exp)) {
        ALOGE("G2D EXPBUF failed: %s", strerror(errno));
        return false;
    }
    mMidFd.reset(exp.fd);

    fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_BGR32;
    fmt.fmt.pix_mp.width = mWidth;
    fmt.fmt.pix_mp.height = mHeight;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    if (xioctl(mFimc.get(), VIDIOC_S_FMT, &fmt) || fmt.fmt.pix_mp.width != mWidth ||
        fmt.fmt.pix_mp.plane_fmt[0].bytesperline != mWidth * 4) {
        ALOGE("FIMC does not take BGR32 %ux%u", mWidth, mHeight);
        return false;
    }

    fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.width = mDstStride;
    fmt.fmt.pix_mp.height = mDstHeight;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.colorspace = V4L2_COLORSPACE_SMPTE170M;
    fmt.fmt.pix_mp.ycbcr_enc = V4L2_YCBCR_ENC_601;
    fmt.fmt.pix_mp.quantization = V4L2_QUANTIZATION_LIM_RANGE;
    if (xioctl(mFimc.get(), VIDIOC_S_FMT, &fmt) ||
        fmt.fmt.pix_mp.plane_fmt[0].bytesperline != mDstStride ||
        fmt.fmt.pix_mp.height != mDstHeight) {
        ALOGE("FIMC NV12 %ux%u layout mismatch (bpl %u)", mDstStride, mDstHeight,
              fmt.fmt.pix_mp.plane_fmt[0].bytesperline);
        return false;
    }

    if (mDstStride != mWidth || mDstHeight != mHeight) {
        v4l2_selection sel = {};
        sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sel.target = V4L2_SEL_TGT_COMPOSE;
        sel.r = {0, 0, mWidth, mHeight};
        if (xioctl(mFimc.get(), VIDIOC_S_SELECTION, &sel) || sel.r.width != mWidth ||
            sel.r.height != mHeight) {
            ALOGE("FIMC compose %ux%u failed", mWidth, mHeight);
            return false;
        }
    }

    if (!reqBufs(mFimc.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_MEMORY_DMABUF, 1) ||
        !reqBufs(mFimc.get(), V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_MEMORY_DMABUF, dstCount) ||
        !streamOn(mFimc.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) ||
        !streamOn(mFimc.get(), V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
        ALOGE("FIMC queue setup failed: %s", strerror(errno));
        return false;
    }

    ALOGI("G2D+FIMC RGB->NV12 %ux%u (dst %ux%u)", mWidth, mHeight, mDstStride, mDstHeight);
    return true;
}

bool HwColorConverter::setupG2d(uint32_t srcStride, bool srcIsBgra) {
    if (mG2dStreaming && srcStride == mSrcStride && srcIsBgra == mSrcIsBgra) return true;

    if (mG2dStreaming) {
        streamOff(mG2d.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT);
        streamOff(mG2d.get(), V4L2_BUF_TYPE_VIDEO_CAPTURE);
        reqBufs(mG2d.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_MEMORY_DMABUF, 0);
        mG2dStreaming = false;
        mSrcIno.fill(0);
    }

    v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.pixelformat = srcIsBgra ? V4L2_PIX_FMT_XRGB32 : V4L2_PIX_FMT_RGBX32;
    fmt.fmt.pix.width = srcStride;
    fmt.fmt.pix.height = mHeight;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(mG2d.get(), VIDIOC_S_FMT, &fmt) || fmt.fmt.pix.width != srcStride) {
        ALOGE("G2D source %ux%u not accepted", srcStride, mHeight);
        return false;
    }

    if (srcStride != mWidth) {
        v4l2_selection sel = {};
        sel.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        sel.target = V4L2_SEL_TGT_CROP;
        sel.r = {0, 0, mWidth, mHeight};
        if (xioctl(mG2d.get(), VIDIOC_S_SELECTION, &sel)) {
            ALOGE("G2D crop failed: %s", strerror(errno));
            return false;
        }
    }

    if (!reqBufs(mG2d.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_MEMORY_DMABUF, kSrcSlots) ||
        !streamOn(mG2d.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT) ||
        !streamOn(mG2d.get(), V4L2_BUF_TYPE_VIDEO_CAPTURE)) {
        ALOGE("G2D queue setup failed: %s", strerror(errno));
        return false;
    }

    mSrcStride = srcStride;
    mSrcIsBgra = srcIsBgra;
    mG2dStreaming = true;
    return true;
}

uint32_t HwColorConverter::srcIndex(int srcFd) {
    struct stat st;
    if (fstat(srcFd, &st)) return 0;
    for (uint32_t i = 0; i < kSrcSlots; i++) {
        if (mSrcIno[i] == st.st_ino) return i;
    }
    uint32_t i = mSrcNext;
    mSrcNext = (mSrcNext + 1) % kSrcSlots;
    mSrcIno[i] = st.st_ino;
    return i;
}

bool HwColorConverter::runG2d(int srcFd) {
    uint32_t srcSize = dmabufSize(srcFd);
    if (srcSize < mSrcStride * mHeight * 4) return false;

    v4l2_buffer buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.index = srcIndex(srcFd);
    buf.m.fd = srcFd;
    buf.length = srcSize;
    buf.bytesused = mSrcStride * mHeight * 4;
    if (xioctl(mG2d.get(), VIDIOC_QBUF, &buf)) return false;

    buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = 0;
    if (xioctl(mG2d.get(), VIDIOC_QBUF, &buf)) return false;

    bool ok = waitDone(mG2d.get());

    buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    ok &= xioctl(mG2d.get(), VIDIOC_DQBUF, &buf) == 0 && !(buf.flags & V4L2_BUF_FLAG_ERROR);
    buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    buf.memory = V4L2_MEMORY_DMABUF;
    ok &= xioctl(mG2d.get(), VIDIOC_DQBUF, &buf) == 0;
    return ok;
}

bool HwColorConverter::runFimc(int dstFd, uint32_t dstIndex) {
    uint32_t dstSize = dmabufSize(dstFd);
    if (dstSize < mDstStride * mDstHeight * 3 / 2) return false;

    v4l2_plane plane = {};
    v4l2_buffer buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.index = 0;
    buf.length = 1;
    buf.m.planes = &plane;
    plane.m.fd = mMidFd.get();
    plane.length = mMidSize;
    plane.bytesused = mMidSize;
    if (xioctl(mFimc.get(), VIDIOC_QBUF, &buf)) return false;

    plane = {};
    buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.index = dstIndex;
    buf.length = 1;
    buf.m.planes = &plane;
    plane.m.fd = dstFd;
    plane.length = dstSize;
    if (xioctl(mFimc.get(), VIDIOC_QBUF, &buf)) {
        streamOff(mFimc.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
        streamOn(mFimc.get(), V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
        return false;
    }

    bool ok = waitDone(mFimc.get());

    plane = {};
    buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.length = 1;
    buf.m.planes = &plane;
    ok &= xioctl(mFimc.get(), VIDIOC_DQBUF, &buf) == 0 && !(buf.flags & V4L2_BUF_FLAG_ERROR);
    plane = {};
    buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.length = 1;
    buf.m.planes = &plane;
    ok &= xioctl(mFimc.get(), VIDIOC_DQBUF, &buf) == 0;
    return ok;
}

bool HwColorConverter::convert(int srcFd, uint32_t srcStride, bool srcIsBgra, int dstFd,
                               uint32_t dstIndex) {
    ATRACE_CALL();
    if (srcStride < mWidth || !setupG2d(srcStride, srcIsBgra)) return false;
    if (!runG2d(srcFd)) {
        ALOGE("G2D blit failed");
        return false;
    }
    if (!runFimc(dstFd, dstIndex)) {
        ALOGE("FIMC CSC failed");
        return false;
    }
    return true;
}

}  // namespace android
