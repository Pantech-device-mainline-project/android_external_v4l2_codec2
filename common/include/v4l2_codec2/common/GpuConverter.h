// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMMON_GPU_CONVERTER_H
#define ANDROID_V4L2_CODEC2_COMMON_GPU_CONVERTER_H

#include <stdint.h>

#include <memory>

namespace android {

// Converts frames to NV12 on the GPU, from one dma-buf into another: RGBA for devices whose encoder
// only takes YUV, and the tiles of a decoder that has no other output. Reading the write-combined
// buffers of these back with the CPU is far too slow for video.
//
// An instance keeps an EGL context current on the thread that created it, and must only be used
// on that thread.
class GpuConverter {
public:
    struct Plane {
        int fd;
        uint32_t offset;
        uint32_t stride;  // in bytes
    };

    static std::unique_ptr<GpuConverter> create();
    ~GpuConverter();

    // Converts the |width|x|height| RGBA (R, G, B, A bytes) image in |src| into the NV12 planes
    // |dstY| and |dstUV|. Returns once the GPU is done, or, given |fenceFd|, as soon as the work is
    // submitted, with |*fenceFd| a sync file that signals when the GPU is done, or -1 if it is
    // already.
    bool convertRgbaToNv12(const Plane& src, uint32_t srcWidth, uint32_t srcHeight,
                           const Plane& dstY, const Plane& dstUV, uint32_t width,
                           uint32_t height, int* fenceFd = nullptr);

    // Copies a |width|x|height| picture in the tiles of 64x32 bytes of the Samsung MFC v5
    // (V4L2_PIX_FMT_NV12MT), of |tiledYSize| and |tiledUVSize| bytes, to the NV12 planes |dstY|
    // and |dstUV|. The width is a multiple of 128, and the strides are one of 64. Returns once the
    // GPU is done.
    bool convertTilesToNv12(int tiledYFd, uint32_t tiledYSize, int tiledUVFd, uint32_t tiledUVSize,
                            const Plane& dstY, const Plane& dstUV, uint32_t width, uint32_t height);

private:
    GpuConverter() = default;
    bool initialize();
    // EGL and GL objects, kept opaque here so users need no EGL headers.
    void* importImage(const Plane& plane, uint32_t fourcc, uint32_t width, uint32_t height);
    // Draws the |width|x|height| pixels of |pixelSize| bytes of |plane|. The GPU renders to strides
    // that are a multiple of 64 bytes only: for others, a number of rows is taken for a single one.
    bool drawPlane(const Plane& plane, uint32_t fourcc, uint32_t pixelSize, uint32_t program,
                   int32_t rowsLocation, uint32_t width, uint32_t height);
    bool drawTiles(int fd, uint32_t size, const Plane& plane, uint32_t width, uint32_t height);

    void* mDisplay = nullptr;
    void* mContext = nullptr;
    void* mSurface = nullptr;
    uint32_t mProgramY = 0;
    uint32_t mProgramUV = 0;
    uint32_t mProgramTiles = 0;
    int32_t mTilesLocation = -1;
    int32_t mRowsY = -1;
    int32_t mRowsUV = -1;
    uint32_t mSrcTexture = 0;
    uint32_t mDstTexture = 0;
    uint32_t mTilesTexture = 0;
    uint32_t mFramebuffer = 0;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMMON_GPU_CONVERTER_H
