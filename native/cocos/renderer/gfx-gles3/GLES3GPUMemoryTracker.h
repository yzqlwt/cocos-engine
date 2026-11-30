/****************************************************************************
 Copyright (c) 2026 Xiamen Yaji Software Co., Ltd.

 http://www.cocos.com

 Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights to
 use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
 of the Software, and to permit persons to whom the Software is furnished to do so,
 subject to the following conditions:

 The above copyright notice and this permission notice shall be included in
 all copies or substantial portions of the Software.

 THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 THE SOFTWARE.
****************************************************************************/

#pragma once

#include <cstdint>
#include "GLES3Std.h"
#include "GLES3Wrangler.h"
#include "base/std/container/string.h"
#include "base/std/container/vector.h"
#include "gfx-base/GFXDef-common.h"

#ifndef CC_USE_GLES3_GPU_MEM_DIAG
    #define CC_USE_GLES3_GPU_MEM_DIAG 0
#endif

namespace cc {
namespace gfx {

class GLES3Device;
struct GLES3GPUBuffer;
struct GLES3GPUTexture;
struct GLES3GPUTextureView;
struct GLES3GPUFramebuffer;
struct GLES3GPUShader;
struct GLES3GPUSwapchain;

#if CC_USE_GLES3_GPU_MEM_DIAG

class CC_GLES3_API GLES3GPUMemoryTracker final {
public:
    class ScopedATraceSection final {
    public:
        explicit ScopedATraceSection(const char *name) noexcept;
        ~ScopedATraceSection() noexcept;

        ScopedATraceSection(const ScopedATraceSection &) = delete;
        ScopedATraceSection &operator=(const ScopedATraceSection &) = delete;
        ScopedATraceSection(ScopedATraceSection &&) = delete;
        ScopedATraceSection &operator=(ScopedATraceSection &&) = delete;

    private:
        bool _active{false};
    };

    static GLES3GPUMemoryTracker &getInstance() noexcept;

    // Context & device lifecycle
    void onShareGroupCreate(void *eglContext, uint32_t glMinorVersion) noexcept;
    void onSharedContextCreate(void *eglContext) noexcept;
    void onShareGroupDestroy() noexcept;
    void onDeviceInit(const ccstd::string &vendor,
                      const ccstd::string &renderer,
                      const ccstd::string &version,
                      const ccstd::vector<ccstd::string> &extensions) noexcept;
    void onDeviceDestroy() noexcept;

    // Frame & ADB stage / glFenceSync checkpoint
    void onFrameAcquire() noexcept;
    void onFramePresent() noexcept;

    // Business construction / destruction hooks
    void onObjectConstruct(ObjectType type, uint32_t typedID) noexcept;
    void onGfxDestroyRequest(ObjectType type, uint32_t typedID) noexcept;
    void onObjectDestroyed(ObjectType type, uint32_t typedID) noexcept;

    // View & swapchain topology hooks (0 logical bytes)
    void onTextureViewInit(uint32_t viewTypedID, const GLES3GPUTextureView *view) noexcept;
    void onSwapchainTextureInit(uint32_t typedID, const GLES3GPUTexture *gpuTexture) noexcept;
    void onBufferViewInit(uint32_t viewTypedID, uint32_t parentTypedID, uint32_t offset, uint32_t range) noexcept;
    void onSwapchainSurfaceChange(uint32_t swapchainTypedID, const char *eventName, uint32_t width, uint32_t height, void *eglSurface) noexcept;

    // Texture & Renderbuffer storage hooks
    void onTextureDeferredMSAA(GLES3GPUTexture *gpuTexture) noexcept;
    void onStorageFailure(ObjectType type, uint32_t typedID, uint64_t requestedBytes, GLenum error, const char *operation) noexcept;
    void onTextureStorageAlloc(GLES3GPUTexture *gpuTexture, const char *eventOverride = nullptr,
                               uint32_t imageWidth = 0, uint32_t imageHeight = 0, uint32_t samples = 0) noexcept;
    void onRenderbufferStorageAlloc(GLES3GPUTexture *gpuTexture, bool fromFramebufferFinalize) noexcept;
    void onTextureDestroyGL(GLES3GPUTexture *gpuTexture) noexcept;
    void onTextureMipmapsGenerated(GLES3GPUTexture *gpuTexture, GLenum target) noexcept;
    void onFirstTextureUpload(GLES3GPUTexture *gpuTexture) noexcept;

    // Buffer storage hooks
    void onBufferStorageAlloc(GLES3GPUBuffer *gpuBuffer, bool isResize) noexcept;
    void onBufferDestroyGL(GLES3GPUBuffer *gpuBuffer) noexcept;
    void onFirstBufferUpload(GLES3GPUBuffer *gpuBuffer) noexcept;

    // Framebuffer & Shader hooks
    void onFramebufferFinalize(GLES3GPUFramebuffer *gpuFBO, GLuint fboHandle, bool isResolveFBO, bool isSwapchain, GLenum status = GL_FRAMEBUFFER_COMPLETE) noexcept;
    void onImplicitMSAAAttachment(const GLES3GPUFramebuffer *gpuFBO, GLuint fboHandle, GLenum attachment,
                                  const GLES3GPUTextureView *view, GLint samples) noexcept;
    void onFramebufferDestroyGL(GLES3GPUFramebuffer *gpuFBO, GLuint fboHandle, bool isResolveFBO) noexcept;
    void onInternalCacheFBOChange(const char *eventName, GLuint fboHandle, GLuint targetResource, bool isTexture, uint32_t mipLevel) noexcept;
    void onShaderProgramLinked(GLES3GPUShader *gpuShader, bool fromBinary, uint32_t binaryBytes) noexcept;
    void onShaderProgramDestroyGL(GLES3GPUShader *gpuShader) noexcept;

    // Utility exposed for testing/inspection
    static uint64_t computeGLTextureStorageBytes(const GLES3GPUTexture *gpuTexture) noexcept;

    struct Impl;

private:
    GLES3GPUMemoryTracker() = default;
    ~GLES3GPUMemoryTracker() = default;
};

    #define CC_GLES3_MEM_ATRACE_SCOPE(name) \
        ::cc::gfx::GLES3GPUMemoryTracker::ScopedATraceSection _ccGles3ATraceScope##__LINE__(name)
    #define CC_GLES3_MEM_TRACK(call) \
        ::cc::gfx::GLES3GPUMemoryTracker::getInstance().call

#else

    #define CC_GLES3_MEM_ATRACE_SCOPE(name) ((void)0)
    #define CC_GLES3_MEM_TRACK(call)        ((void)0)

#endif

} // namespace gfx
} // namespace cc
