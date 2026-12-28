// Copyright 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "VideoFrame"

#include <v4l2_codec2/components/VideoFrame.h>

#include <C2AllocatorGralloc.h>
#include <log/log.h>
#include <ui/GraphicBuffer.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/GraphicTypes.h>

namespace android {

// static
std::unique_ptr<VideoFrame> VideoFrame::Create(std::shared_ptr<C2GraphicBlock> block) {
    if (!block) return nullptr;

    std::vector<int> fds;
    const C2Handle* const handle = block->handle();
    for (int i = 0; i < handle->numFds; i++) {
        fds.emplace_back(handle->data[i]);
    }

    return std::unique_ptr<VideoFrame>(new VideoFrame(std::move(block), std::move(fds)));
}

VideoFrame::VideoFrame(std::shared_ptr<C2GraphicBlock> block, std::vector<int> fds)
      : mGraphicBlock(std::move(block)), mFds(fds) {}

VideoFrame::~VideoFrame() = default;

const std::vector<int>& VideoFrame::getFDs() const {
    return mFds;
}

std::optional<VideoFrame::Layout> VideoFrame::getLayout() const {
    uint32_t width, height, format, stride, igbpSlot, generation;
    uint64_t usage, igbpId;
    _UnwrapNativeCodec2GrallocMetadata(mGraphicBlock->handle(), &width, &height, &format, &usage,
                                       &stride, &generation, &igbpId, &igbpSlot);

    native_handle_t* const handle = UnwrapNativeCodec2GrallocHandle(mGraphicBlock->handle());
    sp<GraphicBuffer> buffer = new GraphicBuffer(handle, GraphicBuffer::CLONE_HANDLE, width, height,
                                                 format, 1, usage, stride);
    native_handle_delete(handle);
    if (buffer->initCheck() != NO_ERROR) {
        ALOGE("Failed to import a buffer");
        return std::nullopt;
    }

    std::vector<ui::PlaneLayout> planes;
    if (GraphicBufferMapper::get().getPlaneLayouts(buffer->handle, &planes) != NO_ERROR ||
        planes.size() != 2 || planes[0].offsetInBytes != 0 ||
        planes[0].strideInBytes != planes[1].strideInBytes) {
        ALOGE("The buffer is not NV12");
        return std::nullopt;
    }

    return Layout{static_cast<uint32_t>(planes[0].strideInBytes),
                  static_cast<uint32_t>(planes[1].offsetInBytes)};
}

void VideoFrame::setVisibleRect(const Rect& visibleRect) {
    mVisibleRect = visibleRect;
}

const Rect& VideoFrame::getVisibleRect() const {
    return mVisibleRect;
}

void VideoFrame::setBitstreamId(int32_t bitstreamId) {
    mBitstreamId = bitstreamId;
}

int32_t VideoFrame::getBitstreamId() const {
    return mBitstreamId;
}

C2ConstGraphicBlock VideoFrame::getGraphicBlock() {
    return mGraphicBlock->share(C2Rect(mVisibleRect.width(), mVisibleRect.height()), C2Fence());
}

}  // namespace android
