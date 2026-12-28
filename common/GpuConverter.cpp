// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "GpuConverter"

#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES

#include <v4l2_codec2/common/GpuConverter.h>

#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <log/log.h>

namespace android {
namespace {

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) |
           (static_cast<uint32_t>(c) << 16) | (static_cast<uint32_t>(d) << 24);
}

// Byte order R, G, B, A, which is what HAL_PIXEL_FORMAT_RGBA_8888 is.
constexpr uint32_t kDrmFormatAbgr8888 = fourcc('A', 'B', '2', '4');
constexpr uint32_t kDrmFormatR8 = fourcc('R', '8', ' ', ' ');
// Byte order R, G: U, V, as NV12 interleaves them.
constexpr uint32_t kDrmFormatGr88 = fourcc('G', 'R', '8', '8');

const char kVertexShader[] =
        "attribute vec2 position;\n"
        "uniform vec2 rows;\n"
        "varying vec2 texCoord;\n"
        "void main() {\n"
        "    texCoord = position * 0.5 + 0.5;\n"
        "    texCoord.y = texCoord.y * rows.x + rows.y;\n"
        "    gl_Position = vec4(position, 0.0, 1.0);\n"
        "}\n";

// BT.601, limited range, the same as libyuv's ABGRToI420().
const char kFragmentShaderY[] =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision highp float;\n"
        "uniform samplerExternalOES tex;\n"
        "varying vec2 texCoord;\n"
        "void main() {\n"
        "    vec3 c = texture2D(tex, texCoord).rgb;\n"
        "    float y = dot(c, vec3(0.2578125, 0.50390625, 0.09765625)) + 0.0625;\n"
        "    gl_FragColor = vec4(y, 0.0, 0.0, 1.0);\n"
        "}\n";

// Drawn at half size: each fragment lands on the corner of four source pixels, which the linear
// filter averages.
const char kFragmentShaderUV[] =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision highp float;\n"
        "uniform samplerExternalOES tex;\n"
        "varying vec2 texCoord;\n"
        "void main() {\n"
        "    vec3 c = texture2D(tex, texCoord).rgb;\n"
        "    float u = dot(c, vec3(-0.1484375, -0.2890625, 0.4375)) + 0.5;\n"
        "    float v = dot(c, vec3(0.4375, -0.3671875, -0.0703125)) + 0.5;\n"
        "    gl_FragColor = vec4(u, v, 0.0, 1.0);\n"
        "}\n";

// Copies the bytes of tiles of 64x32 of them, four at a time: a pixel is four bytes, and each row
// of the texture has the 32 lines of one tile behind each other. In memory, the tiles follow a
// path that goes through two rows of them at once: two tiles of the upper row, four of the lower
// one, four of the upper one and so on. The last row, if there is an odd number, is in order.
const char kFragmentShaderTiles[] =
        "precision highp float;\n"
        "uniform sampler2D tex;\n"
        "uniform vec3 tiles;\n"  // in a row, rows, in the texture
        "void main() {\n"
        "    vec2 p = floor(gl_FragCoord.xy);\n"
        "    vec2 t = floor(p / vec2(16.0, 32.0));\n"
        "    vec2 q = p - t * vec2(16.0, 32.0);\n"
        "    float lower = mod(t.y, 2.0);\n"
        "    float upper = t.y + 1.0 < tiles.y ? floor((t.x + 2.0) / 4.0) * 4.0 : 0.0;\n"
        "    float jump = lower > 0.5 ? floor(t.x / 4.0) * 4.0 + 2.0 : upper;\n"
        "    float tile = t.x + (t.y - lower) * tiles.x + jump;\n"
        "    gl_FragColor = texture2D(tex, vec2((q.y * 16.0 + q.x + 0.5) / 512.0,\n"
        "                                       (tile + 0.5) / tiles.z));\n"
        "}\n";

GLuint compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        ALOGE("Failed to compile shader: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint linkProgram(const char* fragmentSource) {
    GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, fragmentSource);
    if (!vs || !fs) return 0;
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "position");
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        ALOGE("Failed to link program");
        glDeleteProgram(program);
        return 0;
    }
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "tex"), 0);
    return program;
}

}  // namespace

// static
std::unique_ptr<GpuConverter> GpuConverter::create() {
    std::unique_ptr<GpuConverter> converter(new GpuConverter());
    if (!converter->initialize()) return nullptr;
    return converter;
}

bool GpuConverter::initialize() {
    // The shaders are tiny, and the service may not create the cache directory.
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);

    mDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (mDisplay == EGL_NO_DISPLAY || !eglInitialize(mDisplay, nullptr, nullptr)) {
        ALOGE("Failed to initialize EGL");
        mDisplay = EGL_NO_DISPLAY;
        return false;
    }
    // Android's EGL loader leaves EGL_EXT_image_dma_buf_import out of the extensions it lists,
    // but passes the images on to the driver: the first import tells whether it works.

    const EGLint configAttribs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                    EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig config;
    EGLint numConfigs = 0;
    if (!eglChooseConfig(mDisplay, configAttribs, &config, 1, &numConfigs) || !numConfigs) {
        ALOGE("No EGL config");
        return false;
    }
    const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    mContext = eglCreateContext(mDisplay, config, EGL_NO_CONTEXT, contextAttribs);
    const EGLint surfaceAttribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    mSurface = eglCreatePbufferSurface(mDisplay, config, surfaceAttribs);
    if (mContext == EGL_NO_CONTEXT || mSurface == EGL_NO_SURFACE ||
        !eglMakeCurrent(mDisplay, mSurface, mSurface, mContext)) {
        ALOGE("Failed to make an EGL context current");
        return false;
    }

    mProgramY = linkProgram(kFragmentShaderY);
    mProgramUV = linkProgram(kFragmentShaderUV);
    if (!mProgramY || !mProgramUV) return false;
    mRowsY = glGetUniformLocation(mProgramY, "rows");
    mRowsUV = glGetUniformLocation(mProgramUV, "rows");

    glGenTextures(1, &mSrcTexture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, mSrcTexture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenTextures(1, &mDstTexture);
    glGenFramebuffers(1, &mFramebuffer);

    static const GLfloat kQuad[] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);

    ALOGI("Converting to NV12 on the GPU (%s)", glGetString(GL_RENDERER));
    return true;
}

GpuConverter::~GpuConverter() {
    if (mDisplay == EGL_NO_DISPLAY) return;
    if (mContext != EGL_NO_CONTEXT) {
        glDeleteFramebuffers(1, &mFramebuffer);
        glDeleteTextures(1, &mDstTexture);
        glDeleteTextures(1, &mSrcTexture);
        if (mProgramY) glDeleteProgram(mProgramY);
        if (mProgramUV) glDeleteProgram(mProgramUV);
        if (mProgramTiles) glDeleteProgram(mProgramTiles);
        if (mTilesTexture) glDeleteTextures(1, &mTilesTexture);
        eglMakeCurrent(mDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(mDisplay, mContext);
    }
    if (mSurface != EGL_NO_SURFACE) eglDestroySurface(mDisplay, mSurface);
    eglTerminate(mDisplay);
}

void* GpuConverter::importImage(const Plane& plane, uint32_t format, uint32_t width,
                                      uint32_t height) {
    const EGLint attribs[] = {EGL_WIDTH,
                              static_cast<EGLint>(width),
                              EGL_HEIGHT,
                              static_cast<EGLint>(height),
                              EGL_LINUX_DRM_FOURCC_EXT,
                              static_cast<EGLint>(format),
                              EGL_DMA_BUF_PLANE0_FD_EXT,
                              plane.fd,
                              EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                              static_cast<EGLint>(plane.offset),
                              EGL_DMA_BUF_PLANE0_PITCH_EXT,
                              static_cast<EGLint>(plane.stride),
                              EGL_NONE};
    EGLImageKHR image = eglCreateImageKHR(mDisplay, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                          nullptr, attribs);
    if (image == EGL_NO_IMAGE_KHR) {
        ALOGE("Failed to import a %ux%u dma-buf (format %#x): %#x", width, height, format,
              eglGetError());
    }
    return image;
}

bool GpuConverter::drawPlane(const Plane& plane, uint32_t fourcc, uint32_t pixelSize,
                             uint32_t program, int32_t rowsLocation, uint32_t width,
                             uint32_t height) {
    constexpr uint32_t kPitchAlignment = 64;
    uint32_t rows = 1;
    while (plane.stride * rows % kPitchAlignment && rows < kPitchAlignment) rows *= 2;
    const uint32_t pitch = plane.stride / pixelSize;
    const uint32_t imageHeight = (height + rows - 1) / rows;
    const Plane target = {plane.fd, plane.offset, plane.stride * rows};

    void* image = importImage(target, fourcc, rows > 1 ? pitch * rows : width, imageHeight);
    if (image == EGL_NO_IMAGE_KHR) return false;

    glBindTexture(GL_TEXTURE_2D, mDstTexture);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, static_cast<GLeglImageOES>(image));
    glBindFramebuffer(GL_FRAMEBUFFER, mFramebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mDstTexture, 0);
    const bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        // The draws cover all of the plane: clearing first spares loading the old contents in.
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(program);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, mSrcTexture);
        for (uint32_t row = 0; row < rows; row++) {
            // Each |rows|th row of the picture, from |row| on, side by side with the others.
            glViewport(row * pitch, 0, width, imageHeight);
            glUniform2f(rowsLocation, static_cast<float>(rows * imageHeight) / height,
                        (row + 0.5f - rows * 0.5f) / height);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    } else {
        ALOGE("Cannot render into the %ux%u output plane", width, height);
    }
    eglDestroyImageKHR(mDisplay, image);
    return ok;
}

bool GpuConverter::convertRgbaToNv12(const Plane& src, uint32_t srcWidth, uint32_t srcHeight,
                                     const Plane& dstY, const Plane& dstUV, uint32_t width,
                                     uint32_t height, int* fenceFd) {
    if (fenceFd) *fenceFd = -1;
    void* srcImage = importImage(src, kDrmFormatAbgr8888, srcWidth, srcHeight);
    bool ok = srcImage != EGL_NO_IMAGE_KHR;
    if (ok) {
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, mSrcTexture);
        glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, static_cast<GLeglImageOES>(srcImage));
        ok = drawPlane(dstY, kDrmFormatR8, 1, mProgramY, mRowsY, width, height) &&
             drawPlane(dstUV, kDrmFormatGr88, 2, mProgramUV, mRowsUV, width / 2, height / 2);
        // The encoder must not read the planes before the GPU is done: hand out a fence for that,
        // or wait here.
        bool waited = false;
        if (fenceFd) {
            const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
                                      EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
            EGLSyncKHR sync = eglCreateSyncKHR(mDisplay, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
            if (sync != EGL_NO_SYNC_KHR) {
                glFlush();
                *fenceFd = eglDupNativeFenceFDANDROID(mDisplay, sync);
                eglDestroySyncKHR(mDisplay, sync);
                waited = *fenceFd >= 0;
            }
        }
        if (!waited) glFinish();
        // Detach the images before they go.
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (glGetError() != GL_NO_ERROR) ok = false;
    }
    if (srcImage != EGL_NO_IMAGE_KHR) eglDestroyImageKHR(mDisplay, srcImage);
    return ok;
}

bool GpuConverter::drawTiles(int fd, uint32_t size, const Plane& plane, uint32_t width,
                             uint32_t height) {
    constexpr uint32_t kTileWidth = 64;
    constexpr uint32_t kTileHeight = 32;
    constexpr uint32_t kTileSize = kTileWidth * kTileHeight;
    const uint32_t tilesInRow = width / kTileWidth;
    const uint32_t rows = (height + kTileHeight - 1) / kTileHeight;
    const uint32_t tiles = tilesInRow * rows;

    if (width % (2 * kTileWidth) || size < tiles * kTileSize) {
        ALOGE("%u bytes are not the tiles of %ux%u", size, width, height);
        return false;
    }

    void* source = importImage({fd, 0, kTileSize}, kDrmFormatAbgr8888, kTileSize / 4, tiles);
    if (source == EGL_NO_IMAGE_KHR) return false;
    void* target = importImage(plane, kDrmFormatAbgr8888, width / 4, height);
    if (target == EGL_NO_IMAGE_KHR) {
        eglDestroyImageKHR(mDisplay, source);
        return false;
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, mDstTexture);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, static_cast<GLeglImageOES>(target));
    glBindFramebuffer(GL_FRAMEBUFFER, mFramebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mDstTexture, 0);
    const bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        glBindTexture(GL_TEXTURE_2D, mTilesTexture);
        glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, static_cast<GLeglImageOES>(source));
        glViewport(0, 0, width / 4, height);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(mProgramTiles);
        glUniform3f(mTilesLocation, tilesInRow, rows, tiles);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    } else {
        ALOGE("Cannot render into the %ux%u output plane", width, height);
    }
    eglDestroyImageKHR(mDisplay, target);
    eglDestroyImageKHR(mDisplay, source);
    return ok;
}

bool GpuConverter::convertTilesToNv12(int tiledYFd, uint32_t tiledYSize, int tiledUVFd,
                                      uint32_t tiledUVSize, const Plane& dstY, const Plane& dstUV,
                                      uint32_t width, uint32_t height) {
    if (!mProgramTiles) {
        mProgramTiles = linkProgram(kFragmentShaderTiles);
        if (!mProgramTiles) return false;
        mTilesLocation = glGetUniformLocation(mProgramTiles, "tiles");

        glGenTextures(1, &mTilesTexture);
        glBindTexture(GL_TEXTURE_2D, mTilesTexture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    const bool ok = drawTiles(tiledYFd, tiledYSize, dstY, width, height) &&
                    drawTiles(tiledUVFd, tiledUVSize, dstUV, width, height / 2);
    // The decoder writes to the tiles again as soon as it gets them back.
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return glGetError() == GL_NO_ERROR && ok;
}

}  // namespace android
