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
#include <string>

#include "base/Log.h"

#if CC_PLATFORM == CC_PLATFORM_ANDROID
    #include <android/log.h>

    #define CC_MEM_DIAG_LOG_INFO(...)                                                             \
        do {                                                                                      \
            if (::cc::Log::slogLevel >= ::cc::LogLevel::INFO) {                                   \
                __android_log_print(ANDROID_LOG_INFO, ::cc::memoryDiag::LOGCAT_TAG, __VA_ARGS__); \
            }                                                                                     \
        } while (false)
    #define CC_MEM_DIAG_LOG_WARNING(...)                                                          \
        do {                                                                                      \
            if (::cc::Log::slogLevel >= ::cc::LogLevel::WARN) {                                   \
                __android_log_print(ANDROID_LOG_WARN, ::cc::memoryDiag::LOGCAT_TAG, __VA_ARGS__); \
            }                                                                                     \
        } while (false)
#else
    #define CC_MEM_DIAG_LOG_INFO(...) CC_LOG_INFO(__VA_ARGS__)
    #define CC_MEM_DIAG_LOG_WARNING(...) CC_LOG_WARNING(__VA_ARGS__)
#endif

namespace cc::memoryDiag {

#if CC_PLATFORM == CC_PLATFORM_ANDROID
inline constexpr char LOGCAT_TAG[] = "MemoryDiag";
#endif

inline std::string formatSize(std::optional<int64_t> bytes, bool delta = false) {
    if (!bytes) {
        return "n/a";
    }
    if (*bytes > -1024 && *bytes < 1024) {
        return (delta && *bytes > 0 ? "+" : "") + std::to_string(*bytes) + " B";
    }

    constexpr double bytesPerMiB = 1024.0 * 1024.0;
    const bool useMiB = *bytes >= bytesPerMiB || *bytes <= -bytesPerMiB;
    const double size = static_cast<double>(*bytes) / (useMiB ? bytesPerMiB : 1024.0);
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), delta ? "%+.2f %s" : "%.2f %s", size, useMiB ? "MiB" : "KiB");
    return buffer;
}

inline std::string formatKiB(std::optional<int64_t> kib, bool delta = false) {
    return formatSize(kib ? std::optional<int64_t>{*kib * 1024} : std::nullopt, delta);
}

} // namespace cc::memoryDiag
