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
#include <string_view>
#include "GFXDef-common.h"
#include "base/Macros.h"
#include "base/std/container/string.h"

#ifndef CC_USE_GLES3_GPU_MEM_DIAG
    #define CC_USE_GLES3_GPU_MEM_DIAG 0
#endif

namespace cc {
namespace gfx {

#if CC_USE_GLES3_GPU_MEM_DIAG

struct CC_DLL GPUMemDiagOwnerTag {
    const char *category{nullptr};
    ccstd::string ownerUUID;
    ccstd::string name;
    ccstd::string usageDetail;
};

class CC_DLL ScopedGPUMemDiagTag final {
public:
    ScopedGPUMemDiagTag(const char *category,
                        std::string_view ownerUUID,
                        std::string_view name,
                        std::string_view usageDetail) noexcept;
    ~ScopedGPUMemDiagTag() noexcept;

    ScopedGPUMemDiagTag(const ScopedGPUMemDiagTag &) = delete;
    ScopedGPUMemDiagTag &operator=(const ScopedGPUMemDiagTag &) = delete;
    ScopedGPUMemDiagTag(ScopedGPUMemDiagTag &&) = delete;
    ScopedGPUMemDiagTag &operator=(ScopedGPUMemDiagTag &&) = delete;

    static const GPUMemDiagOwnerTag *currentTag() noexcept;

private:
    GPUMemDiagOwnerTag _tag;
    const GPUMemDiagOwnerTag *_prev{nullptr};
};

using GPUMemDiagAssetReleaseFn = void (*)(ObjectType type, uint32_t typedID, const char *reason);

class CC_DLL GPUMemDiagBridge final {
public:
    static void registerAssetReleaseHandler(GPUMemDiagAssetReleaseFn fn) noexcept;
    static void notifyAssetRelease(ObjectType type, uint32_t typedID, const char *reason) noexcept;
};

    #define CC_GFX_MEM_DIAG_CONCAT_IMPL(a, b) a##b
    #define CC_GFX_MEM_DIAG_CONCAT(a, b)      CC_GFX_MEM_DIAG_CONCAT_IMPL(a, b)
    #define CC_GFX_MEM_DIAG_SCOPE(category, uuid, name, usage) \
        ::cc::gfx::ScopedGPUMemDiagTag CC_GFX_MEM_DIAG_CONCAT(_ccGfxMemDiagScope_, __LINE__)(category, uuid, name, usage)
    #define CC_GFX_MEM_DIAG_ASSET_RELEASE(type, typedID, reason) \
        ::cc::gfx::GPUMemDiagBridge::notifyAssetRelease(type, typedID, reason)

#else

    #define CC_GFX_MEM_DIAG_SCOPE(category, uuid, name, usage) ((void)0)
    #define CC_GFX_MEM_DIAG_ASSET_RELEASE(type, typedID, reason) ((void)0)

#endif

} // namespace gfx
} // namespace cc
