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
#include <cstdio>
#include <optional>
#include "base/Macros.h"

namespace cc {

struct V8MemStatsSnapshot {
    uint64_t usedHeapBytes{0};
    uint64_t totalHeapBytes{0};
    uint64_t totalPhysicalBytes{0};
    uint64_t externalMemoryBytes{0};
    uint64_t mallocedMemoryBytes{0};
    uint64_t peakMallocedBytes{0};
    bool valid{false};
};

class CC_DLL CPUMemDiag final {
public:
#if CC_USE_GLES3_GPU_MEM_DIAG && CC_PLATFORM == CC_PLATFORM_ANDROID
    static void pushScope(const char *category, const char *uuid, const char *name, const char *usage) noexcept;
    static void popScope() noexcept;

    static void recordV8Stats(const V8MemStatsSnapshot &stats) noexcept;
    static V8MemStatsSnapshot getV8Stats() noexcept;

    static constexpr bool isHookEnabled() noexcept { return true; }
    static uint64_t getDroppedAllocations() noexcept;
    static int64_t getHookedLiveBytes() noexcept;
    static int64_t getHookedLiveCount() noexcept;
    static uint64_t getDiagOverheadBytes() noexcept;

    static void resetBaseline() noexcept;

    static void dumpDeltaAndSnapshot(const char *reason,
                                     std::optional<int64_t> deltaRssAnonKb,
                                     std::optional<uint64_t> rssAnonKb,
                                     std::optional<uint64_t> nativeHeapAllocBytes,
                                     std::FILE *jsonlFile,
                                     const char *runID,
                                     int32_t pid,
                                     uint64_t monoNs,
                                     uint64_t frame,
                                     const char *stage,
                                     bool forceFull,
                                     uint64_t &eventSequence,
                                     uint64_t &droppedEvents) noexcept;
#else
    static void pushScope(const char *, const char *, const char *, const char *) noexcept {}
    static void popScope() noexcept {}
    static void recordV8Stats(const V8MemStatsSnapshot &) noexcept {}
    static V8MemStatsSnapshot getV8Stats() noexcept { return {}; }
    static constexpr bool isHookEnabled() noexcept { return false; }
    static uint64_t getDroppedAllocations() noexcept { return 0; }
    static int64_t getHookedLiveBytes() noexcept { return 0; }
    static int64_t getHookedLiveCount() noexcept { return 0; }
    static uint64_t getDiagOverheadBytes() noexcept { return 0; }
    static void resetBaseline() noexcept {}
    static void dumpDeltaAndSnapshot(const char *,
                                     std::optional<int64_t>,
                                     std::optional<uint64_t>,
                                     std::optional<uint64_t>,
                                     std::FILE *,
                                     const char *,
                                     int32_t,
                                     uint64_t,
                                     uint64_t,
                                     const char *,
                                     bool,
                                     uint64_t &,
                                     uint64_t &) noexcept {}
#endif
};

} // namespace cc
