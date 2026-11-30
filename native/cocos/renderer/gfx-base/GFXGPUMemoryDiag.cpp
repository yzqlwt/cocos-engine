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

#include "GFXGPUMemoryDiag.h"

#if CC_USE_GLES3_GPU_MEM_DIAG

    #include "base/memory/CPUMemDiag.h"
    #include <atomic>
    #include <utility>

namespace cc {
namespace gfx {

namespace {
thread_local const GPUMemDiagOwnerTag *gCurrentDiagTag = nullptr;
std::atomic<GPUMemDiagAssetReleaseFn> gAssetReleaseHandler{nullptr};
} // namespace

ScopedGPUMemDiagTag::ScopedGPUMemDiagTag(const char *category,
                                         std::string_view ownerUUID,
                                         std::string_view name,
                                         std::string_view usageDetail) noexcept
: _prev(gCurrentDiagTag) {
    _tag.category = category;
    _tag.ownerUUID.assign(ownerUUID.data(), ownerUUID.size());
    _tag.name.assign(name.data(), name.size());
    _tag.usageDetail.assign(usageDetail.data(), usageDetail.size());
    gCurrentDiagTag = &_tag;
    CPUMemDiag::pushScope(_tag.category, _tag.ownerUUID.c_str(), _tag.name.c_str(), _tag.usageDetail.c_str());
}

ScopedGPUMemDiagTag::~ScopedGPUMemDiagTag() noexcept {
    CPUMemDiag::popScope();
    gCurrentDiagTag = _prev;
}

const GPUMemDiagOwnerTag *ScopedGPUMemDiagTag::currentTag() noexcept {
    return gCurrentDiagTag;
}

void GPUMemDiagBridge::registerAssetReleaseHandler(GPUMemDiagAssetReleaseFn fn) noexcept {
    gAssetReleaseHandler.store(fn, std::memory_order_release);
}

void GPUMemDiagBridge::notifyAssetRelease(ObjectType type, uint32_t typedID, const char *reason) noexcept {
    if (typedID == 0U) {
        return;
    }
    auto handler = gAssetReleaseHandler.load(std::memory_order_acquire);
    if (handler != nullptr) {
        handler(type, typedID, reason);
    }
}

} // namespace gfx
} // namespace cc

#endif
