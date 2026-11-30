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

#include "GLES3GPUMemoryTracker.h"

#if CC_USE_GLES3_GPU_MEM_DIAG

    #include <algorithm>
    #include <cerrno>
    #include <cstdio>
    #include <cstdlib>
    #include <cstring>
    #include <ctime>
    #include <mutex>
    #include <optional>
    #include <sstream>
    #include <unordered_map>
    #include <utility>
    #include <vector>

    #if CC_PLATFORM == CC_PLATFORM_ANDROID
        #include <cinttypes>
        #include <dlfcn.h>
        #include <sys/stat.h>
        #include <unistd.h>
    #endif

    #include "GLES3GPUObjects.h"
    #include "base/Log.h"
    #include "base/StringUtil.h"
    #include "base/memory/CPUMemDiag.h"
    #include "base/memory/MemoryDiagLog.h"
    #include "gfx-base/GFXGPUMemoryDiag.h"
    #include "platform/FileUtils.h"

    #ifndef GL_MAX_LABEL_LENGTH
        #define GL_MAX_LABEL_LENGTH 0x82E8
    #endif
    #ifndef GL_TEXTURE
        #define GL_TEXTURE 0x1702
    #endif
    #ifndef GL_RENDERBUFFER
        #define GL_RENDERBUFFER 0x8D41
    #endif
    #ifndef GL_BUFFER
        #define GL_BUFFER 0x82E0
    #endif
    #ifndef GL_FRAMEBUFFER
        #define GL_FRAMEBUFFER 0x8D40
    #endif
    #ifndef GL_PROGRAM
        #define GL_PROGRAM 0x82E2
    #endif
    #ifndef GL_COMPRESSED_RGBA_ASTC_4x4_KHR
        #define GL_COMPRESSED_RGBA_ASTC_4x4_KHR           0x93B0
        #define GL_COMPRESSED_RGBA_ASTC_5x4_KHR           0x93B1
        #define GL_COMPRESSED_RGBA_ASTC_5x5_KHR           0x93B2
        #define GL_COMPRESSED_RGBA_ASTC_6x5_KHR           0x93B3
        #define GL_COMPRESSED_RGBA_ASTC_6x6_KHR           0x93B4
        #define GL_COMPRESSED_RGBA_ASTC_8x5_KHR           0x93B5
        #define GL_COMPRESSED_RGBA_ASTC_8x6_KHR           0x93B6
        #define GL_COMPRESSED_RGBA_ASTC_8x8_KHR           0x93B7
        #define GL_COMPRESSED_RGBA_ASTC_10x5_KHR          0x93B8
        #define GL_COMPRESSED_RGBA_ASTC_10x6_KHR          0x93B9
        #define GL_COMPRESSED_RGBA_ASTC_10x8_KHR          0x93BA
        #define GL_COMPRESSED_RGBA_ASTC_10x10_KHR         0x93BB
        #define GL_COMPRESSED_RGBA_ASTC_12x10_KHR         0x93BC
        #define GL_COMPRESSED_RGBA_ASTC_12x12_KHR         0x93BD
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR   0x93D0
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_5x4_KHR   0x93D1
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_5x5_KHR   0x93D2
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_6x5_KHR   0x93D3
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_6x6_KHR   0x93D4
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x5_KHR   0x93D5
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x6_KHR   0x93D6
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x8_KHR   0x93D7
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x5_KHR  0x93D8
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x6_KHR  0x93D9
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x8_KHR  0x93DA
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x10_KHR 0x93DB
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_12x10_KHR 0x93DC
        #define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_12x12_KHR 0x93DD
    #endif

namespace cc {
namespace gfx {

namespace {

using memoryDiag::formatSize;

enum class GLNamespace : uint8_t {
    TEXTURE,
    RENDERBUFFER,
    BUFFER,
    FRAMEBUFFER,
    PROGRAM,
};

struct ATraceAPI {
    using IsEnabledFn = bool (*)();
    using BeginSectionFn = void (*)(const char *);
    using EndSectionFn = void (*)();
    using SetCounterFn = void (*)(const char *, int64_t);

    IsEnabledFn isEnabled{nullptr};
    BeginSectionFn beginSection{nullptr};
    EndSectionFn endSection{nullptr};
    SetCounterFn setCounter{nullptr};

    ATraceAPI() noexcept {
    #if CC_PLATFORM == CC_PLATFORM_ANDROID
        void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            return;
        }
        isEnabled = reinterpret_cast<IsEnabledFn>(dlsym(lib, "ATrace_isEnabled"));
        beginSection = reinterpret_cast<BeginSectionFn>(dlsym(lib, "ATrace_beginSection"));
        endSection = reinterpret_cast<EndSectionFn>(dlsym(lib, "ATrace_endSection"));
        setCounter = reinterpret_cast<SetCounterFn>(dlsym(lib, "ATrace_setCounter"));
    #endif
    }

    bool canTrace() const noexcept {
        return beginSection != nullptr && endSection != nullptr && (isEnabled == nullptr || isEnabled());
    }

    void pushCounter(const char *name, int64_t value) const noexcept {
        setCounter(name, value);
    }
};

ccstd::string sanitizeATraceText(const ccstd::string &raw, size_t maxLen = 512) {
    ccstd::string out;
    const size_t limit = std::min(raw.size(), maxLen);
    out.reserve(limit);
    for (size_t i = 0; i < limit; ++i) {
        char ch = raw[i];
        if (ch == '|' || ch == '\n' || ch == '\r' || ch == '\0') {
            out.push_back('_');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

uint64_t nowMonotonicNs() noexcept {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ULL;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

int64_t currentPid() noexcept {
    #if CC_PLATFORM == CC_PLATFORM_ANDROID
    return static_cast<int64_t>(getpid());
    #else
    return 0;
    #endif
}

const char *objectTypeToStr(ObjectType type) noexcept {
    switch (type) {
        case ObjectType::SWAPCHAIN: return "SWAPCHAIN";
        case ObjectType::BUFFER: return "BUFFER";
        case ObjectType::TEXTURE: return "TEXTURE";
        case ObjectType::RENDER_PASS: return "RENDER_PASS";
        case ObjectType::FRAMEBUFFER: return "FRAMEBUFFER";
        case ObjectType::SHADER: return "SHADER";
        default: return "OTHER";
    }
}

const char *glNamespaceToStr(GLNamespace ns) noexcept {
    switch (ns) {
        case GLNamespace::TEXTURE: return "GL_TEXTURE";
        case GLNamespace::RENDERBUFFER: return "GL_RENDERBUFFER";
        case GLNamespace::BUFFER: return "GL_BUFFER";
        case GLNamespace::FRAMEBUFFER: return "GL_FRAMEBUFFER";
        case GLNamespace::PROGRAM: return "GL_PROGRAM";
    }
    return "UNKNOWN";
}

const char *textureTypeToStr(TextureType type) noexcept {
    switch (type) {
        case TextureType::TEX1D: return "TEX1D";
        case TextureType::TEX2D: return "TEX2D";
        case TextureType::TEX3D: return "TEX3D";
        case TextureType::CUBE: return "CUBE";
        case TextureType::TEX1D_ARRAY: return "TEX1D_ARRAY";
        case TextureType::TEX2D_ARRAY: return "TEX2D_ARRAY";
    }
    return "UNKNOWN";
}

ccstd::string formatUsageFlags(BufferUsage usage) {
    ccstd::string s;
    auto append = [&s](const char *flag) {
        if (!s.empty()) s.push_back('|');
        s += flag;
    };
    if (hasFlag(usage, BufferUsageBit::TRANSFER_SRC)) append("TRANSFER_SRC");
    if (hasFlag(usage, BufferUsageBit::TRANSFER_DST)) append("TRANSFER_DST");
    if (hasFlag(usage, BufferUsageBit::INDEX)) append("INDEX");
    if (hasFlag(usage, BufferUsageBit::VERTEX)) append("VERTEX");
    if (hasFlag(usage, BufferUsageBit::UNIFORM)) append("UNIFORM");
    if (hasFlag(usage, BufferUsageBit::STORAGE)) append("STORAGE");
    if (hasFlag(usage, BufferUsageBit::INDIRECT)) append("INDIRECT");
    return s.empty() ? "NONE" : s;
}

ccstd::string formatTextureUsageFlags(TextureUsage usage) {
    ccstd::string s;
    auto append = [&s](const char *flag) {
        if (!s.empty()) s.push_back('|');
        s += flag;
    };
    if (hasFlag(usage, TextureUsageBit::TRANSFER_SRC)) append("TRANSFER_SRC");
    if (hasFlag(usage, TextureUsageBit::TRANSFER_DST)) append("TRANSFER_DST");
    if (hasFlag(usage, TextureUsageBit::SAMPLED)) append("SAMPLED");
    if (hasFlag(usage, TextureUsageBit::STORAGE)) append("STORAGE");
    if (hasFlag(usage, TextureUsageBit::COLOR_ATTACHMENT)) append("COLOR_ATT");
    if (hasFlag(usage, TextureUsageBit::DEPTH_STENCIL_ATTACHMENT)) append("DS_ATT");
    if (hasFlag(usage, TextureUsageBit::INPUT_ATTACHMENT)) append("INPUT_ATT");
    return s.empty() ? "NONE" : s;
}

void appendJsonEscaped(std::ostringstream &oss, const ccstd::string &val) {
    oss.put('"');
    for (char c : val) {
        switch (c) {
            case '"': oss << "\\\""; break;
            case '\\': oss << "\\\\"; break;
            case '\b': oss << "\\b"; break;
            case '\f': oss << "\\f"; break;
            case '\n': oss << "\\n"; break;
            case '\r': oss << "\\r"; break;
            case '\t': oss << "\\t"; break;
            default: {
                const auto uc = static_cast<unsigned char>(c);
                if (uc < 0x20U) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", uc);
                    oss << buf;
                } else {
                    oss.put(c);
                }
                break;
            }
        }
    }
    oss.put('"');
}

bool astcBlockDims(GLenum internalFmt, uint32_t &bw, uint32_t &bh) noexcept {
    switch (internalFmt) {
        case GL_COMPRESSED_RGBA_ASTC_4x4_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR: bw = 4; bh = 4; return true;
        case GL_COMPRESSED_RGBA_ASTC_5x4_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_5x4_KHR: bw = 5; bh = 4; return true;
        case GL_COMPRESSED_RGBA_ASTC_5x5_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_5x5_KHR: bw = 5; bh = 5; return true;
        case GL_COMPRESSED_RGBA_ASTC_6x5_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_6x5_KHR: bw = 6; bh = 5; return true;
        case GL_COMPRESSED_RGBA_ASTC_6x6_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_6x6_KHR: bw = 6; bh = 6; return true;
        case GL_COMPRESSED_RGBA_ASTC_8x5_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x5_KHR: bw = 8; bh = 5; return true;
        case GL_COMPRESSED_RGBA_ASTC_8x6_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x6_KHR: bw = 8; bh = 6; return true;
        case GL_COMPRESSED_RGBA_ASTC_8x8_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x8_KHR: bw = 8; bh = 8; return true;
        case GL_COMPRESSED_RGBA_ASTC_10x5_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x5_KHR: bw = 10; bh = 5; return true;
        case GL_COMPRESSED_RGBA_ASTC_10x6_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x6_KHR: bw = 10; bh = 6; return true;
        case GL_COMPRESSED_RGBA_ASTC_10x8_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x8_KHR: bw = 10; bh = 8; return true;
        case GL_COMPRESSED_RGBA_ASTC_10x10_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_10x10_KHR: bw = 10; bh = 10; return true;
        case GL_COMPRESSED_RGBA_ASTC_12x10_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_12x10_KHR: bw = 12; bh = 10; return true;
        case GL_COMPRESSED_RGBA_ASTC_12x12_KHR:
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_12x12_KHR: bw = 12; bh = 12; return true;
        default: return false;
    }
}

uint32_t uncompressedBppByGLInternalFmt(GLenum fmt) noexcept {
    switch (fmt) {
        case GL_ALPHA:
        case GL_LUMINANCE:
        case GL_R8:
        case GL_R8_SNORM:
        case GL_R8UI:
        case GL_R8I:
            return 1;
        case GL_LUMINANCE_ALPHA:
        case GL_RG8:
        case GL_RG8_SNORM:
        case GL_RG8UI:
        case GL_RG8I:
        case GL_R16F:
        case GL_R16UI:
        case GL_R16I:
        case GL_RGB565:
        case GL_RGBA4:
        case GL_RGB5_A1:
            return 2;
        case GL_RGB8:
        case GL_SRGB8:
        case GL_RGB8_SNORM:
        case GL_RGB8UI:
        case GL_RGB8I:
            return 3;
        case GL_RGBA8:
        case GL_SRGB8_ALPHA8:
        case GL_RGBA8_SNORM:
        case GL_RGBA8UI:
        case GL_RGBA8I:
        case GL_RGB10_A2:
        case GL_RGB10_A2UI:
        case GL_R11F_G11F_B10F:
        case GL_RGB9_E5:
        case GL_RG16F:
        case GL_RG16UI:
        case GL_RG16I:
        case GL_R32F:
        case GL_R32UI:
        case GL_R32I:
        case GL_DEPTH_COMPONENT32F:
        case GL_DEPTH24_STENCIL8:
            return 4;
        case GL_RGB16F:
        case GL_RGB16UI:
        case GL_RGB16I:
            return 6;
        case GL_RGBA16F:
        case GL_RGBA16UI:
        case GL_RGBA16I:
        case GL_RG32F:
        case GL_RG32UI:
        case GL_RG32I:
            return 8;
        case GL_RGB32F:
        case GL_RGB32UI:
        case GL_RGB32I:
            return 12;
        case GL_RGBA32F:
        case GL_RGBA32UI:
        case GL_RGBA32I:
            return 16;
        default:
            return 0;
    }
}

uint64_t ceilDivU64(uint64_t a, uint64_t b) noexcept {
    return b == 0 ? 0 : (a + b - 1) / b;
}

uint64_t computeCompressedLevelBytes(GLenum internalFmt, uint32_t w, uint32_t h, uint32_t d) noexcept {
    uint32_t bw = 4;
    uint32_t bh = 4;
    uint64_t blockBytes = 0;
    if (astcBlockDims(internalFmt, bw, bh)) {
        blockBytes = 16;
    } else {
        switch (internalFmt) {
            case GL_ETC1_RGB8_OES:
            case GL_COMPRESSED_RGB8_ETC2:
            case GL_COMPRESSED_SRGB8_ETC2:
            case GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2:
            case GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2:
            case GL_COMPRESSED_R11_EAC:
            case GL_COMPRESSED_SIGNED_R11_EAC:
            case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
            case GL_COMPRESSED_SRGB_S3TC_DXT1_EXT:
            case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT:
                bw = 4; bh = 4; blockBytes = 8;
                break;
            case GL_COMPRESSED_RGBA8_ETC2_EAC:
            case GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC:
            case GL_COMPRESSED_RG11_EAC:
            case GL_COMPRESSED_SIGNED_RG11_EAC:
            case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
            case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
            case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT:
                bw = 4; bh = 4; blockBytes = 16;
                break;
            case GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG:
            case GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG: {
                const uint64_t bx = std::max<uint64_t>(2, ceilDivU64(w, 8));
                const uint64_t by = std::max<uint64_t>(2, ceilDivU64(h, 4));
                return bx * by * 8ULL * d;
            }
            case GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG:
            case GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG: {
                const uint64_t bx = std::max<uint64_t>(2, ceilDivU64(w, 4));
                const uint64_t by = std::max<uint64_t>(2, ceilDivU64(h, 4));
                return bx * by * 8ULL * d;
            }
            default:
                return 0;
        }
    }
    return ceilDivU64(w, bw) * ceilDivU64(h, bh) * blockBytes * d;
}

    #if CC_PLATFORM == CC_PLATFORM_ANDROID
ccstd::string readProcCmdlinePkg() {
    FILE *fp = std::fopen("/proc/self/cmdline", "rb");
    if (!fp) {
        return "";
    }
    char buf[256] = {0};
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    if (n == 0) {
        return "";
    }
    buf[n] = '\0';
    ccstd::string pkg(buf);
    const size_t colon = pkg.find(':');
    if (colon != ccstd::string::npos) {
        pkg.resize(colon);
    }
    return pkg;
}

void ensureDirExists(const ccstd::string &dirPath) {
    ccstd::string accum;
    accum.reserve(dirPath.size());
    for (size_t i = 0; i < dirPath.size(); ++i) {
        accum.push_back(dirPath[i]);
        if (dirPath[i] == '/' && accum.size() > 1) {
            mkdir(accum.c_str(), 0775);
        }
    }
    if (!accum.empty() && accum.back() != '/') {
        mkdir(accum.c_str(), 0775);
    }
}
    #endif

const char *glInternalFmtToName(GLenum fmt) noexcept {
    switch (fmt) {
        case GL_RGBA8: return "GL_RGBA8";
        case GL_SRGB8_ALPHA8: return "GL_SRGB8_ALPHA8";
        case GL_RGB8: return "GL_RGB8";
        case GL_SRGB8: return "GL_SRGB8";
        case GL_RGB565: return "GL_RGB565";
        case GL_RGBA4: return "GL_RGBA4";
        case GL_RGB5_A1: return "GL_RGB5_A1";
        case GL_R8: return "GL_R8";
        case GL_RG8: return "GL_RG8";
        case GL_RGBA16F: return "GL_RGBA16F";
        case GL_RGBA32F: return "GL_RGBA32F";
        case GL_DEPTH_COMPONENT16: return "GL_DEPTH_COMPONENT16";
        case GL_DEPTH_COMPONENT24: return "GL_DEPTH_COMPONENT24";
        case GL_DEPTH_COMPONENT32F: return "GL_DEPTH_COMPONENT32F";
        case GL_DEPTH24_STENCIL8: return "GL_DEPTH24_STENCIL8";
        case GL_COMPRESSED_RGB8_ETC2: return "ETC2_RGB8";
        case GL_COMPRESSED_SRGB8_ETC2: return "ETC2_SRGB8";
        case GL_COMPRESSED_RGBA8_ETC2_EAC: return "ETC2_RGBA8";
        case GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC: return "ETC2_SRGB8_ALPHA8";
        case GL_COMPRESSED_RGBA_ASTC_4x4_KHR: return "ASTC_4x4";
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR: return "ASTC_4x4_SRGB";
        case GL_COMPRESSED_RGBA_ASTC_5x4_KHR: return "ASTC_5x4";
        case GL_COMPRESSED_RGBA_ASTC_5x5_KHR: return "ASTC_5x5";
        case GL_COMPRESSED_RGBA_ASTC_6x5_KHR: return "ASTC_6x5";
        case GL_COMPRESSED_RGBA_ASTC_6x6_KHR: return "ASTC_6x6";
        case GL_COMPRESSED_RGBA_ASTC_8x5_KHR: return "ASTC_8x5";
        case GL_COMPRESSED_RGBA_ASTC_8x6_KHR: return "ASTC_8x6";
        case GL_COMPRESSED_RGBA_ASTC_8x8_KHR: return "ASTC_8x8";
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x8_KHR: return "ASTC_8x8_SRGB";
        case GL_COMPRESSED_RGBA_ASTC_10x5_KHR: return "ASTC_10x5";
        case GL_COMPRESSED_RGBA_ASTC_10x6_KHR: return "ASTC_10x6";
        case GL_COMPRESSED_RGBA_ASTC_10x8_KHR: return "ASTC_10x8";
        case GL_COMPRESSED_RGBA_ASTC_10x10_KHR: return "ASTC_10x10";
        case GL_COMPRESSED_RGBA_ASTC_12x10_KHR: return "ASTC_12x10";
        case GL_COMPRESSED_RGBA_ASTC_12x12_KHR: return "ASTC_12x12";
        default: return "GL_FMT";
    }
}

constexpr uint64_t objectKey(ObjectType type, uint32_t typedID) noexcept {
    return (static_cast<uint64_t>(type) << 32U) | typedID;
}

struct ObjectMetadata {
    ObjectType objectType{ObjectType::UNKNOWN};
    uint32_t typedID{0};
    ccstd::string category{"untagged"};
    ccstd::string uuid;
    ccstd::string name;
    ccstd::string usageDetail;
    uint32_t parentTypedID{0};
    uint32_t viewOffset{0};
    uint32_t viewRange{0};
    uint32_t lastStorageGen{0};
    bool destroyRequested{false};
    bool storageUnknown{false};
};

struct ActiveStorageRecord {
    uint32_t typedID{0};
    uint32_t shareGroupID{0};
    GLNamespace glNamespace{GLNamespace::TEXTURE};
    GLuint glName{0};
    uint32_t objGen{0};
    uint32_t storageGen{0};
    uint64_t allocatedLogicalBytes{0};
    bool isCpuTransfer{false};
    bool mipmapsReported{false};
    uint32_t width{0};
    uint32_t height{0};
    std::vector<uint64_t> generatedMipBytes;
    ccstd::string specJson{"{}"};
    ccstd::string specSummary;
    ccstd::string shortLabel;
};

struct ActiveSurfaceRecord {
    uint32_t swapchainTypedID{0};
    uint64_t estBytes{0};
};

using PFNObjectLabelFn = void(GL_APIENTRY *)(GLenum identifier, GLuint name, GLsizei length, const GLchar *label);

} // namespace

struct GLES3GPUMemoryTracker::Impl {
    std::mutex mutex;
    ATraceAPI atrace;

    ccstd::string runID;
    int64_t pid{0};
    uint64_t frameIndex{0};
    uint32_t shareGroupID{0};
    uint32_t glMinorVersion{0};
    ccstd::string stage{"init"};

    bool objectLabelAvailable{false};
    bool objectLabelUsesKHR{false};
    PFNObjectLabelFn objectLabelFn{nullptr};
    GLint maxLabelLength{256};

    FILE *logFile{nullptr};
    ccstd::string logFilePath;
    uint64_t eventSequence{0};
    uint64_t droppedEvents{0};
    bool sessionClosed{false};
    bool fileOpenAttempted{false};

    // Totals (64-bit)
    uint64_t textureLogicalBytes{0};
    uint64_t renderbufferLogicalBytes{0};
    uint64_t bufferLogicalBytes{0};
    uint64_t cpuTransferBytes{0};
    uint64_t swapchainEstSurfaceBytes{0};
    uint64_t liveTextures{0};
    uint64_t liveRenderbuffers{0};
    uint64_t liveBuffers{0};
    uint64_t unknownStorages{0};

    std::unordered_map<uint64_t, ObjectMetadata> objectsByKey;
    std::unordered_map<uint64_t, uint32_t> glNameGenCounters;
    std::unordered_map<const void *, ActiveStorageRecord> activeStorages;
    std::unordered_map<uint32_t, ActiveSurfaceRecord> activeSurfaces;

    ccstd::string resolveReadableNameLocked(const ObjectMetadata *meta) {
        if (meta == nullptr) {
            return "untagged";
        }
        if (!meta->name.empty()) {
            return meta->name;
        }
        if (!meta->uuid.empty()) {
            return meta->uuid;
        }
        if (meta->usageDetail == "main_tex") {
            return "dynamic_tex(UI/Canvas)";
        }
        if (!meta->category.empty() && meta->category != "raw") {
            return meta->category;
        }
        return "raw";
    }

    static uint64_t makeGLNameKey(uint32_t sg, GLNamespace ns, GLuint name) noexcept {
        return (static_cast<uint64_t>(sg) << 40U) |
               (static_cast<uint64_t>(static_cast<uint8_t>(ns)) << 32U) |
               static_cast<uint64_t>(name);
    }

    uint32_t nextGLObjectGen(GLNamespace ns, GLuint name) {
        if (name == 0U) {
            return 0U;
        }
        const uint64_t key = makeGLNameKey(shareGroupID, ns, name);
        return ++glNameGenCounters[key];
    }

    void ensureRunAndFileLocked() {
        if (runID.empty()) {
            pid = currentPid();
            char buf[64];
            std::snprintf(buf, sizeof(buf), "p%lld_%llu",
                          static_cast<long long>(pid),
                          static_cast<unsigned long long>(nowMonotonicNs()));
            runID = buf;
        }
        if (logFile != nullptr || fileOpenAttempted) {
            return;
        }

        ccstd::string dir;
        if (FileUtils::getInstance() != nullptr) {
            const ccstd::string writable = FileUtils::getInstance()->getWritablePath();
            if (!writable.empty()) {
                dir = writable;
                if (dir.back() != '/') {
                    dir.push_back('/');
                }
                dir += "gpu_mem_diag";
                fileOpenAttempted = true;
            }
        }

    #if CC_PLATFORM == CC_PLATFORM_ANDROID
        if (dir.empty()) {
            const ccstd::string pkg = readProcCmdlinePkg();
            if (!pkg.empty()) {
                dir = "/data/data/" + pkg + "/files/gpu_mem_diag";
            } else {
                dir = "/data/local/tmp/gpu_mem_diag";
            }
            // Wait for FileUtils if possible; only fall back once device is initializing.
            fileOpenAttempted = true;
        }
        if (!dir.empty()) {
            ensureDirExists(dir);
            logFilePath = dir + "/gles3_events_" + runID + ".jsonl";
            logFile = std::fopen(logFilePath.c_str(), "ab");
            if (!logFile && dir != "/data/local/tmp/gpu_mem_diag") {
                dir = "/data/local/tmp/gpu_mem_diag";
                ensureDirExists(dir);
                logFilePath = dir + "/gles3_events_" + runID + ".jsonl";
                logFile = std::fopen(logFilePath.c_str(), "ab");
            }
            if (logFile) {
                CC_LOG_INFO("[GPUMemDiag] JSONL event log opened: %s", logFilePath.c_str());
            } else {
                CC_LOG_WARNING("[GPUMemDiag] Failed to open JSONL event log at: %s (errno=%d)",
                               logFilePath.c_str(), errno);
            }
        }
    #else
        if (!dir.empty()) {
            logFilePath = dir + "/gles3_events_" + runID + ".jsonl";
            logFile = std::fopen(logFilePath.c_str(), "ab");
        }
    #endif
    }

    void confirmStorageLocked(ObjectType type, uint32_t typedID) {
        const auto it = objectsByKey.find(objectKey(type, typedID));
        if (it != objectsByKey.end() && it->second.storageUnknown) {
            it->second.storageUnknown = false;
            --unknownStorages;
        }
    }

    const ObjectMetadata *findMetaLocked(ObjectType type, uint32_t typedID) const {
        if (typedID == 0U) {
            return nullptr;
        }
        auto it = objectsByKey.find(objectKey(type, typedID));
        return it == objectsByKey.end() ? nullptr : &it->second;
    }

    ccstd::string buildLabelLocked(const char *prefix, ObjectType type,
                                   uint32_t typedID,
                                   uint32_t objGen,
                                   uint32_t storeGen) const {
        const ObjectMetadata *meta = findMetaLocked(type, typedID);
        ccstd::string cat = meta ? meta->category : "raw";
        ccstd::string name = meta ? meta->name : "";
        ccstd::string uuid = meta ? meta->uuid : "";
        if (name.size() > 48) {
            name = name.substr(name.size() - 48);
        }
        if (uuid.size() > 8) {
            uuid = uuid.substr(0, 8);
        }

        std::ostringstream oss;
        oss << prefix << "#" << typedID << ".g" << objGen << ".s" << storeGen << ":" << cat;
        if (!name.empty()) {
            oss << ":" << name;
        }
        if (!uuid.empty()) {
            oss << "[" << uuid << "]";
        }
        return oss.str();
    }

    void applyGLObjectLabelLocked(GLenum identifier, GLuint glName, const ccstd::string &label) const {
        if (!objectLabelAvailable || objectLabelFn == nullptr || glName == 0U || label.empty()) {
            return;
        }
        const GLint maxLen = std::max<GLint>(16, maxLabelLength - 1);
        const GLsizei len = static_cast<GLsizei>(std::min<size_t>(label.size(), static_cast<size_t>(maxLen)));
        objectLabelFn(identifier, glName, len, label.c_str());
        // A rejected diagnostic label must not be reported as an engine GL error.
        glGetError();
    }

    void pushATraceCountersLocked() noexcept {
        if (atrace.setCounter == nullptr || (atrace.isEnabled != nullptr && !atrace.isEnabled())) {
            return;
        }
        const int64_t gpuTotal = static_cast<int64_t>(textureLogicalBytes + renderbufferLogicalBytes + bufferLogicalBytes);
        atrace.pushCounter("CC_GPU_Logical_Total_B", gpuTotal);
        atrace.pushCounter("CC_GPU_Texture_Logical_B", static_cast<int64_t>(textureLogicalBytes));
        atrace.pushCounter("CC_GPU_Renderbuffer_Logical_B", static_cast<int64_t>(renderbufferLogicalBytes));
        atrace.pushCounter("CC_GPU_Buffer_Logical_B", static_cast<int64_t>(bufferLogicalBytes));
        atrace.pushCounter("CC_CPU_GfxTransfer_B", static_cast<int64_t>(cpuTransferBytes));
        atrace.pushCounter("CC_GPU_Swapchain_EstSurface_B", static_cast<int64_t>(swapchainEstSurfaceBytes));
        atrace.pushCounter("CC_GPU_Live_Textures", static_cast<int64_t>(liveTextures));
        atrace.pushCounter("CC_GPU_Live_Renderbuffers", static_cast<int64_t>(liveRenderbuffers));
        atrace.pushCounter("CC_GPU_Live_Buffers", static_cast<int64_t>(liveBuffers));
        atrace.pushCounter("CC_GPU_Frame_Index", static_cast<int64_t>(frameIndex));
        atrace.pushCounter("CC_GPU_Dropped_Events", static_cast<int64_t>(droppedEvents));
    }

    struct EventFields {
        const char *event{"UNKNOWN"};
        ObjectType objType{ObjectType::UNKNOWN};
        uint32_t typedID{0};
        const char *glType{"NONE"};
        GLuint glName{0};
        uint32_t objGen{0};
        uint32_t storageGen{0};
        uint64_t logicalBytes{0};
        uint64_t prevLogicalBytes{0};
        const ccstd::string *specJson{nullptr};
        const ccstd::string *extraJsonFields{nullptr};
        const ObjectMetadata *metaOverride{nullptr};
        const char *reason{nullptr};
    };

    void writeEventLocked(const EventFields &f, bool flushNow = false) {
        if (sessionClosed) {
            return;
        }
        const uint64_t sequence = ++eventSequence;
        ensureRunAndFileLocked();
        if (!logFile) {
            ++droppedEvents;
            return;
        }

        const ObjectMetadata *meta = f.metaOverride ? f.metaOverride : findMetaLocked(f.objType, f.typedID);
        std::ostringstream oss;
        oss << "{";
        oss << "\"run_id\":"; appendJsonEscaped(oss, runID);
        oss << ",\"event_seq\":" << sequence;
        oss << ",\"pid\":" << pid;
        oss << ",\"mono_ns\":" << nowMonotonicNs();
        oss << ",\"frame\":" << frameIndex;
        oss << ",\"stage\":"; appendJsonEscaped(oss, stage);
        oss << ",\"event\":"; appendJsonEscaped(oss, f.event);
        oss << ",\"share_group\":" << shareGroupID;
        oss << ",\"obj_type\":"; appendJsonEscaped(oss, objectTypeToStr(f.objType));
        oss << ",\"typed_id\":" << f.typedID;
        oss << ",\"category\":"; appendJsonEscaped(oss, meta ? meta->category : "raw");
        oss << ",\"uuid\":"; appendJsonEscaped(oss, meta ? meta->uuid : "");
        oss << ",\"name\":"; appendJsonEscaped(oss, meta ? meta->name : "");
        oss << ",\"usage\":"; appendJsonEscaped(oss, meta ? meta->usageDetail : "");
        oss << ",\"gl_type\":"; appendJsonEscaped(oss, f.glType);
        oss << ",\"gl_name\":" << f.glName;
        oss << ",\"obj_gen\":" << f.objGen;
        oss << ",\"storage_gen\":" << f.storageGen;
        oss << ",\"logical_bytes\":" << f.logicalBytes;
        if (meta && meta->storageUnknown) {
            oss << ",\"storage_known\":false";
        }
        oss << ",\"prev_logical_bytes\":" << f.prevLogicalBytes;
        oss << ",\"parent_typed_id\":" << (meta ? meta->parentTypedID : 0U);
        oss << ",\"view_offset\":" << (meta ? meta->viewOffset : 0U);
        oss << ",\"view_range\":" << (meta ? meta->viewRange : 0U);
        oss << ",\"spec\":" << (f.specJson && !f.specJson->empty() ? *f.specJson : "{}");
        if (f.reason != nullptr && f.reason[0] != '\0') {
            oss << ",\"reason\":"; appendJsonEscaped(oss, f.reason);
        }
        if (f.extraJsonFields != nullptr && !f.extraJsonFields->empty()) {
            oss << "," << *f.extraJsonFields;
        }
        const uint64_t gpuTotal = textureLogicalBytes + renderbufferLogicalBytes + bufferLogicalBytes;
        oss << ",\"totals\":{"
            << "\"gpu_logical_total_b\":" << gpuTotal
            << ",\"tex_b\":" << textureLogicalBytes
            << ",\"rb_b\":" << renderbufferLogicalBytes
            << ",\"buf_b\":" << bufferLogicalBytes
            << ",\"cpu_transfer_b\":" << cpuTransferBytes
            << ",\"swapchain_est_b\":" << swapchainEstSurfaceBytes
            << ",\"live_tex\":" << liveTextures
            << ",\"live_rb\":" << liveRenderbuffers
            << ",\"live_buf\":" << liveBuffers
            << ",\"unknown_storages\":" << unknownStorages
            << ",\"dropped\":" << droppedEvents
            << "}";
        oss << "}\n";

        const std::string line = oss.str();
        const size_t written = std::fwrite(line.data(), 1, line.size(), logFile);
        if (written != line.size()) {
            ++droppedEvents;
        } else if (flushNow) {
            if (std::fflush(logFile) != 0) {
                ++droppedEvents;
            }
        }
    }

    void subtractStorageFromTotalsLocked(const ActiveStorageRecord &rec) noexcept {
        if (rec.isCpuTransfer) {
            if (cpuTransferBytes >= rec.allocatedLogicalBytes) {
                cpuTransferBytes -= rec.allocatedLogicalBytes;
            } else {
                cpuTransferBytes = 0;
            }
            return;
        }
        switch (rec.glNamespace) {
            case GLNamespace::TEXTURE:
                textureLogicalBytes = textureLogicalBytes >= rec.allocatedLogicalBytes
                                            ? textureLogicalBytes - rec.allocatedLogicalBytes
                                            : 0;
                if (liveTextures > 0) --liveTextures;
                break;
            case GLNamespace::RENDERBUFFER:
                renderbufferLogicalBytes = renderbufferLogicalBytes >= rec.allocatedLogicalBytes
                                                 ? renderbufferLogicalBytes - rec.allocatedLogicalBytes
                                                 : 0;
                if (liveRenderbuffers > 0) --liveRenderbuffers;
                break;
            case GLNamespace::BUFFER:
                bufferLogicalBytes = bufferLogicalBytes >= rec.allocatedLogicalBytes
                                           ? bufferLogicalBytes - rec.allocatedLogicalBytes
                                           : 0;
                if (liveBuffers > 0) --liveBuffers;
                break;
            default:
                break;
        }
    }

    void addStorageToTotalsLocked(const ActiveStorageRecord &rec) noexcept {
        if (rec.isCpuTransfer) {
            cpuTransferBytes += rec.allocatedLogicalBytes;
            return;
        }
        switch (rec.glNamespace) {
            case GLNamespace::TEXTURE:
                textureLogicalBytes += rec.allocatedLogicalBytes;
                ++liveTextures;
                break;
            case GLNamespace::RENDERBUFFER:
                renderbufferLogicalBytes += rec.allocatedLogicalBytes;
                ++liveRenderbuffers;
                break;
            case GLNamespace::BUFFER:
                bufferLogicalBytes += rec.allocatedLogicalBytes;
                ++liveBuffers;
                break;
            default:
                break;
        }
    }
};

namespace {

GLES3GPUMemoryTracker::Impl &trackerImpl() {
    static GLES3GPUMemoryTracker::Impl *impl = []() {
        auto *instance = new GLES3GPUMemoryTracker::Impl();
        return instance;
    }();
    return *impl;
}

ccstd::string buildTextureSpecJson(const GLES3GPUTexture *tex, uint32_t width, uint32_t height) {
    std::ostringstream oss;
    oss << "{"
        << "\"type\":\"" << textureTypeToStr(tex->type) << "\""
        << ",\"gl_internal_fmt\":\"0x" << std::hex << tex->glInternalFmt << std::dec << "\""
        << ",\"w\":" << width
        << ",\"h\":" << height
        << ",\"d\":" << tex->depth
        << ",\"layers\":" << tex->arrayLayer
        << ",\"mips\":" << tex->mipLevel
        << ",\"defined_level\":" << (tex->type == TextureType::TEX2D && tex->glSamples <= 1 &&
                                          hasFlag(tex->flags, TextureFlagBit::MUTABLE_STORAGE)
                                      ? std::to_string(tex->mipLevel) : "null")
        << ",\"samples\":" << std::max<GLint>(1, tex->glSamples)
        << ",\"use_rb\":" << (tex->useRenderBuffer ? "true" : "false")
        << ",\"mutable\":" << (hasFlag(tex->flags, TextureFlagBit::MUTABLE_STORAGE) ? "true" : "false")
        << ",\"lazy\":" << (hasFlag(tex->flags, TextureFlagBit::LAZILY_ALLOCATED) ? "true" : "false")
        << ",\"usage\":\"" << formatTextureUsageFlags(tex->usage) << "\""
        << "}";
    return oss.str();
}

ccstd::string buildBufferSpecJson(const GLES3GPUBuffer *buf) {
    std::ostringstream oss;
    oss << "{"
        << "\"gl_target\":\"0x" << std::hex << buf->glTarget << std::dec << "\""
        << ",\"size\":" << buf->size
        << ",\"stride\":" << buf->stride
        << ",\"count\":" << buf->count
        << ",\"usage\":\"" << formatUsageFlags(buf->usage) << "\""
        << ",\"host_visible\":" << (hasFlag(buf->memUsage, MemoryUsageBit::HOST) ? "true" : "false")
        << "}";
    return oss.str();
}

} // namespace

GLES3GPUMemoryTracker::ScopedATraceSection::ScopedATraceSection(const char *name) noexcept {
    auto &st = trackerImpl();
    if (st.atrace.canTrace() && name != nullptr) {
        st.atrace.beginSection(sanitizeATraceText(name).c_str());
        _active = true;
    }
}

GLES3GPUMemoryTracker::ScopedATraceSection::~ScopedATraceSection() noexcept {
    if (_active) {
        trackerImpl().atrace.endSection();
    }
}

GLES3GPUMemoryTracker &GLES3GPUMemoryTracker::getInstance() noexcept {
    static GLES3GPUMemoryTracker instance;
    return instance;
}

uint64_t GLES3GPUMemoryTracker::computeGLTextureStorageBytes(const GLES3GPUTexture *gpuTexture) noexcept {
    if (gpuTexture == nullptr ||
        gpuTexture->swapchain != nullptr ||
        hasFlag(gpuTexture->flags, TextureFlagBit::EXTERNAL_OES) ||
        hasFlag(gpuTexture->flags, TextureFlagBit::EXTERNAL_NORMAL) ||
        gpuTexture->width == 0U || gpuTexture->height == 0U) {
        return 0ULL;
    }

    const uint32_t samples = static_cast<uint32_t>(std::max<GLint>(1, gpuTexture->glSamples));
    if (gpuTexture->useRenderBuffer || gpuTexture->glRenderbuffer != 0U) {
        const uint32_t bpp = uncompressedBppByGLInternalFmt(gpuTexture->glInternalFmt);
        if (bpp == 0U) {
            return 0ULL;
        }
        return static_cast<uint64_t>(gpuTexture->width) *
               static_cast<uint64_t>(gpuTexture->height) *
               static_cast<uint64_t>(bpp) *
               static_cast<uint64_t>(samples);
    }

    const uint32_t levels = gpuTexture->type == TextureType::TEX2D && samples == 1 &&
                                    hasFlag(gpuTexture->flags, TextureFlagBit::MUTABLE_STORAGE)
                                ? 1U
                                : std::max(1U, gpuTexture->mipLevel);
    uint32_t w = gpuTexture->width;
    uint32_t h = gpuTexture->height;
    uint32_t d = gpuTexture->type == TextureType::TEX3D ? std::max(1U, gpuTexture->depth) : 1U;
    uint64_t facesOrLayers = 1ULL;
    if (gpuTexture->type == TextureType::CUBE) {
        facesOrLayers = 6ULL;
    } else if (gpuTexture->type == TextureType::TEX2D_ARRAY) {
        facesOrLayers = static_cast<uint64_t>(std::max(1U, gpuTexture->arrayLayer));
    }

    const uint32_t bpp = uncompressedBppByGLInternalFmt(gpuTexture->glInternalFmt);
    uint64_t perSliceTotal = 0ULL;
    for (uint32_t lvl = 0; lvl < levels; ++lvl) {
        if (bpp > 0U) {
            perSliceTotal += static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * static_cast<uint64_t>(d) * bpp;
        } else {
            perSliceTotal += computeCompressedLevelBytes(gpuTexture->glInternalFmt, w, h, d);
        }
        w = std::max(1U, w >> 1U);
        h = std::max(1U, h >> 1U);
        if (gpuTexture->type == TextureType::TEX3D) {
            d = std::max(1U, d >> 1U);
        }
    }

    return perSliceTotal * facesOrLayers * static_cast<uint64_t>(samples);
}

void GLES3GPUMemoryTracker::onShareGroupCreate(void *eglContext, uint32_t glMinorVersion) noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.sessionClosed = false;
    ++st.shareGroupID;
    st.glMinorVersion = glMinorVersion;
    st.glNameGenCounters.clear();

    std::ostringstream extra;
    extra << "\"egl_context\":\"0x" << std::hex << reinterpret_cast<uintptr_t>(eglContext) << std::dec << "\""
          << ",\"gl_minor\":" << glMinorVersion;
    const ccstd::string extraStr = extra.str();

    Impl::EventFields f;
    f.event = "SHARE_GROUP_CREATE";
    f.extraJsonFields = &extraStr;
    st.writeEventLocked(f, true);
}

void GLES3GPUMemoryTracker::onSharedContextCreate(void *eglContext) noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    std::ostringstream extra;
    extra << "\"egl_shared_context\":\"0x" << std::hex << reinterpret_cast<uintptr_t>(eglContext) << std::dec << "\"";
    const ccstd::string extraStr = extra.str();

    Impl::EventFields f;
    f.event = "SHARED_CONTEXT_CREATE";
    f.extraJsonFields = &extraStr;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onShareGroupDestroy() noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    Impl::EventFields f;
    f.event = "SHARE_GROUP_DESTROY";
    if (!st.runID.empty()) {
        st.writeEventLocked(f, true);
    }
}

void GLES3GPUMemoryTracker::onDeviceInit(const ccstd::string &vendor,
                                         const ccstd::string &renderer,
                                         const ccstd::string &version,
                                         const ccstd::vector<ccstd::string> &extensions) noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);

    bool hasKHRDebug = false;
    for (const auto &ext : extensions) {
        if (ext == "GL_KHR_debug") {
            hasKHRDebug = true;
            break;
        }
    }

    st.objectLabelAvailable = false;
    st.objectLabelUsesKHR = false;
    st.objectLabelFn = nullptr;
    if (st.glMinorVersion >= 2U && glObjectLabel != nullptr) {
        st.objectLabelFn = reinterpret_cast<PFNObjectLabelFn>(glObjectLabel);
        st.objectLabelAvailable = true;
    } else if (hasKHRDebug) {
        auto *proc = pfnGLES3wLoadProc();
        if (proc != nullptr) {
            auto fn = reinterpret_cast<PFNObjectLabelFn>(proc("glObjectLabelKHR"));
            if (fn != nullptr) {
                st.objectLabelFn = fn;
                st.objectLabelAvailable = true;
                st.objectLabelUsesKHR = true;
            }
        }
        if (!st.objectLabelAvailable && glObjectLabel != nullptr) {
            st.objectLabelFn = reinterpret_cast<PFNObjectLabelFn>(glObjectLabel);
            st.objectLabelAvailable = true;
        }
    }

    if (st.objectLabelAvailable) {
        GLint maxLen = 0;
        glGetIntegerv(GL_MAX_LABEL_LENGTH, &maxLen);
        glGetError();
        st.maxLabelLength = maxLen >= 32 ? maxLen : 256;
    }

    CC_LOG_INFO("[GPUMemDiag][START] vendor=\"%s\" renderer=\"%s\" GL=\"%s\" | object labels=%s | CPU allocation tracking=%s | changes compare with the previous sample in each report",
                vendor.c_str(), renderer.c_str(), version.c_str(),
                st.objectLabelAvailable ? (st.objectLabelUsesKHR ? "KHR_debug" : "core") : "unavailable",
                CPUMemDiag::isHookEnabled() ? "on" : "off");

    std::ostringstream extra;
    extra << "\"gl_vendor\":"; appendJsonEscaped(extra, vendor);
    extra << ",\"gl_renderer\":"; appendJsonEscaped(extra, renderer);
    extra << ",\"gl_version\":"; appendJsonEscaped(extra, version);
    extra << ",\"has_khr_debug\":" << (hasKHRDebug ? "true" : "false");
    extra << ",\"object_label_ready\":" << (st.objectLabelAvailable ? "true" : "false");
    extra << ",\"object_label_khr\":" << (st.objectLabelUsesKHR ? "true" : "false");
    extra << ",\"max_label_len\":" << st.maxLabelLength;
    const ccstd::string extraStr = extra.str();

    Impl::EventFields f;
    f.event = "DEVICE_INIT";
    f.extraJsonFields = &extraStr;
    st.writeEventLocked(f, true);
    st.pushATraceCountersLocked();
}

void GLES3GPUMemoryTracker::onDeviceDestroy() noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.sessionClosed || st.runID.empty()) {
        return;
    }
    const ccstd::string extra = "\"unmatched_objects\":" + std::to_string(st.objectsByKey.size()) +
                                ",\"unmatched_storages\":" + std::to_string(st.activeStorages.size()) +
                                ",\"unmatched_surfaces\":" + std::to_string(st.activeSurfaces.size());
    Impl::EventFields f;
    f.event = "DEVICE_DESTROY";
    f.extraJsonFields = &extra;
    st.writeEventLocked(f, true);
    if (st.logFile != nullptr) {
        std::fclose(st.logFile);
        st.logFile = nullptr;
    }
    st.sessionClosed = true;
    st.fileOpenAttempted = false;
    st.runID.clear();
    st.eventSequence = st.droppedEvents = 0;
    st.frameIndex = 0;
    st.stage = "init";
    st.objectsByKey.clear();
    st.glNameGenCounters.clear();
    st.activeStorages.clear();
    st.activeSurfaces.clear();
    st.textureLogicalBytes = st.renderbufferLogicalBytes = st.bufferLogicalBytes = 0;
    st.cpuTransferBytes = st.swapchainEstSurfaceBytes = 0;
    st.liveTextures = st.liveRenderbuffers = st.liveBuffers = st.unknownStorages = 0;
}

void GLES3GPUMemoryTracker::onFrameAcquire() noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    ++st.frameIndex;
    st.pushATraceCountersLocked();
}

void GLES3GPUMemoryTracker::onObjectConstruct(ObjectType type, uint32_t typedID) noexcept {
    if (typedID == 0U) {
        return;
    }
    const GPUMemDiagOwnerTag *tag = ScopedGPUMemDiagTag::currentTag();
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto &meta = st.objectsByKey[objectKey(type, typedID)];
    meta.objectType = type;
    meta.typedID = typedID;
    if (tag != nullptr) {
        meta.category = tag->category ? tag->category : "untagged";
        meta.uuid = tag->ownerUUID;
        meta.name = tag->name;
        meta.usageDetail = tag->usageDetail;
    }
}

void GLES3GPUMemoryTracker::onGfxDestroyRequest(ObjectType type, uint32_t typedID) noexcept {
    if (typedID == 0U) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto metaIt = st.objectsByKey.find(objectKey(type, typedID));
    if (metaIt == st.objectsByKey.end() || metaIt->second.destroyRequested) {
        return;
    }
    metaIt->second.destroyRequested = true;

    Impl::EventFields f;
    f.event = "GFX_DESTROY_REQUEST";
    f.objType = type;
    f.typedID = typedID;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onObjectDestroyed(ObjectType type, uint32_t typedID) noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.confirmStorageLocked(type, typedID);
    st.objectsByKey.erase(objectKey(type, typedID));
}

void GLES3GPUMemoryTracker::onTextureViewInit(uint32_t viewTypedID, const GLES3GPUTextureView *view) noexcept {
    if (viewTypedID == 0U || view == nullptr || view->gpuTexture == nullptr) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto &meta = st.objectsByKey[objectKey(ObjectType::TEXTURE, viewTypedID)];
    meta.objectType = ObjectType::TEXTURE;
    meta.typedID = viewTypedID;
    meta.parentTypedID = view->gpuTexture->diagTypedID;
    meta.viewOffset = view->baseLevel;
    meta.viewRange = view->levelCount;

    Impl::EventFields f;
    f.event = "TEXTURE_VIEW_INIT";
    f.objType = ObjectType::TEXTURE;
    f.typedID = viewTypedID;
    f.logicalBytes = 0;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onSwapchainTextureInit(uint32_t typedID, const GLES3GPUTexture *gpuTexture) noexcept {
    if (typedID == 0U || gpuTexture == nullptr) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto &meta = st.objectsByKey[objectKey(ObjectType::TEXTURE, typedID)];
    meta.objectType = ObjectType::TEXTURE;
    meta.typedID = typedID;
    if (meta.category == "untagged") {
        meta.category = "swapchain_tex";
    }

    const ccstd::string spec = buildTextureSpecJson(gpuTexture, gpuTexture->width, gpuTexture->height);
    Impl::EventFields f;
    f.event = "SWAPCHAIN_TEXTURE_INIT";
    f.objType = ObjectType::TEXTURE;
    f.typedID = typedID;
    f.specJson = &spec;
    f.logicalBytes = 0;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onBufferViewInit(uint32_t viewTypedID, uint32_t parentTypedID, uint32_t offset, uint32_t range) noexcept {
    if (viewTypedID == 0U) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto &meta = st.objectsByKey[objectKey(ObjectType::BUFFER, viewTypedID)];
    meta.objectType = ObjectType::BUFFER;
    meta.typedID = viewTypedID;
    meta.parentTypedID = parentTypedID;
    meta.viewOffset = offset;
    meta.viewRange = range;

    Impl::EventFields f;
    f.event = "BUFFER_VIEW_INIT";
    f.objType = ObjectType::BUFFER;
    f.typedID = viewTypedID;
    f.logicalBytes = 0;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onSwapchainSurfaceChange(uint32_t swapchainTypedID,
                                                     const char *eventName,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     void *eglSurface) noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);

    auto prevIt = st.activeSurfaces.find(swapchainTypedID);
    const uint64_t prevBytes = prevIt != st.activeSurfaces.end() ? prevIt->second.estBytes : 0ULL;
    uint64_t nextBytes = 0ULL;
    if (eglSurface != nullptr && eglSurface != EGL_NO_SURFACE && width > 0U && height > 0U) {
        nextBytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4ULL;
        st.activeSurfaces[swapchainTypedID] = {swapchainTypedID, nextBytes};
    } else {
        st.activeSurfaces.erase(swapchainTypedID);
    }

    if (st.swapchainEstSurfaceBytes >= prevBytes) {
        st.swapchainEstSurfaceBytes -= prevBytes;
    } else {
        st.swapchainEstSurfaceBytes = 0;
    }
    st.swapchainEstSurfaceBytes += nextBytes;

    std::ostringstream spec;
    spec << "{\"w\":" << width << ",\"h\":" << height
         << ",\"egl_surface\":\"0x" << std::hex << reinterpret_cast<uintptr_t>(eglSurface) << std::dec << "\"}";
    const ccstd::string specStr = spec.str();

    Impl::EventFields f;
    f.event = eventName;
    f.objType = ObjectType::SWAPCHAIN;
    f.typedID = swapchainTypedID;
    f.logicalBytes = nextBytes;
    f.prevLogicalBytes = prevBytes;
    f.specJson = &specStr;
    st.writeEventLocked(f, true);
    st.pushATraceCountersLocked();
}

void GLES3GPUMemoryTracker::onStorageFailure(ObjectType type, uint32_t typedID, uint64_t requestedBytes,
                                            GLenum error, const char *operation) noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto it = st.objectsByKey.find(objectKey(type, typedID));
    if (it != st.objectsByKey.end() && !it->second.storageUnknown) {
        it->second.storageUnknown = true;
        ++st.unknownStorages;
    }
    const ccstd::string extra = "\"requested_bytes\":" + std::to_string(requestedBytes) +
                               ",\"gl_error\":" + (error == GL_NO_ERROR ? "null" : std::to_string(error));
    Impl::EventFields f;
    f.event = "STORAGE_FAILED";
    f.objType = type;
    f.typedID = typedID;
    f.reason = operation;
    f.extraJsonFields = &extra;
    st.writeEventLocked(f, true);
}

void GLES3GPUMemoryTracker::onTextureDeferredMSAA(GLES3GPUTexture *gpuTexture) noexcept {
    if (gpuTexture == nullptr) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    const ccstd::string spec = buildTextureSpecJson(gpuTexture, gpuTexture->width, gpuTexture->height);

    Impl::EventFields f;
    f.event = "GFX_INIT_DEFERRED_MSAA";
    f.objType = ObjectType::TEXTURE;
    f.typedID = gpuTexture->diagTypedID;
    f.specJson = &spec;
    f.logicalBytes = 0;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onTextureStorageAlloc(GLES3GPUTexture *gpuTexture, const char *eventOverride, uint32_t imageWidth, uint32_t imageHeight, uint32_t samples) noexcept {
    if (gpuTexture == nullptr || gpuTexture->glTexture == 0U) {
        return;
    }
    const bool isExternal = hasFlag(gpuTexture->flags, TextureFlagBit::EXTERNAL_OES) ||
                            hasFlag(gpuTexture->flags, TextureFlagBit::EXTERNAL_NORMAL);
    const bool imageRedefined = eventOverride && std::strcmp(eventOverride, "GL_TEXTURE_IMAGE_REDEFINED") == 0;
    const uint32_t width = imageRedefined ? imageWidth : gpuTexture->width;
    const uint32_t height = imageRedefined ? imageHeight : gpuTexture->height;
    GLES3GPUTexture storage = *gpuTexture;
    storage.width = width;
    storage.height = height;
    if (samples > 0) {
        storage.glSamples = static_cast<GLint>(samples);
    }
    if (storage.glSamples > 1) {
        storage.mipLevel = 1;
    }
    const uint64_t newBytes = computeGLTextureStorageBytes(&storage);
    const ccstd::string spec = buildTextureSpecJson(&storage, width, height);

    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    gpuTexture->diagFirstUploaded = false;
    st.confirmStorageLocked(ObjectType::TEXTURE, gpuTexture->diagTypedID);

    auto it = st.activeStorages.find(gpuTexture);
    const bool hadExisting = (it != st.activeStorages.end());
    uint64_t prevBytes = 0;
    uint32_t objGen = 0;
    uint32_t storageGen = 1;
    bool isRealloc = hadExisting;
    if (hadExisting) {
        prevBytes = it->second.allocatedLogicalBytes;
        storageGen = it->second.storageGen + 1U;
        if (it->second.glName == gpuTexture->glTexture && it->second.glNamespace == GLNamespace::TEXTURE) {
            objGen = it->second.objGen;
        } else {
            objGen = st.nextGLObjectGen(GLNamespace::TEXTURE, gpuTexture->glTexture);
        }
        st.subtractStorageFromTotalsLocked(it->second);
    } else {
        objGen = st.nextGLObjectGen(GLNamespace::TEXTURE, gpuTexture->glTexture);
        if (auto metaIt = st.objectsByKey.find(objectKey(ObjectType::TEXTURE, gpuTexture->diagTypedID));
            metaIt != st.objectsByKey.end() && metaIt->second.lastStorageGen > 0U) {
            storageGen = metaIt->second.lastStorageGen + 1U;
            isRealloc = true;
        }
    }

    ActiveStorageRecord rec;
    rec.typedID = gpuTexture->diagTypedID;
    rec.shareGroupID = st.shareGroupID;
    rec.glNamespace = GLNamespace::TEXTURE;
    rec.glName = gpuTexture->glTexture;
    rec.objGen = objGen;
    rec.storageGen = storageGen;
    if (imageRedefined && hadExisting) {
        rec.generatedMipBytes = std::move(it->second.generatedMipBytes);
    }
    rec.allocatedLogicalBytes = newBytes;
    for (const uint64_t mipBytes : rec.generatedMipBytes) {
        rec.allocatedLogicalBytes += mipBytes;
    }
    rec.isCpuTransfer = false;
    rec.width = width;
    rec.height = height;
    rec.specJson = spec;
    {
        char sbuf[160];
        std::snprintf(sbuf, sizeof(sbuf), "%ux%u %s(0x%x) mips=%u",
                      width, height,
                      glInternalFmtToName(gpuTexture->glInternalFmt),
                      static_cast<unsigned>(gpuTexture->glInternalFmt),
                      std::max<uint32_t>(1U, gpuTexture->mipLevel));
        rec.specSummary = sbuf;
    }
    rec.shortLabel = st.buildLabelLocked("T", ObjectType::TEXTURE, rec.typedID, objGen, storageGen);

    st.activeStorages[gpuTexture] = rec;
    if (!isExternal) {
        st.addStorageToTotalsLocked(rec);
        st.applyGLObjectLabelLocked(GL_TEXTURE, gpuTexture->glTexture, rec.shortLabel);
    }

    const char *evt = eventOverride ? eventOverride
                                    : (isExternal ? "EXTERNAL_TEXTURE_ATTACH"
                                                  : (isRealloc ? "GL_STORAGE_REALLOC" : "GL_STORAGE_ALLOC"));
    Impl::EventFields f;
    f.event = evt;
    f.objType = ObjectType::TEXTURE;
    f.typedID = rec.typedID;
    f.glType = "GL_TEXTURE";
    f.glName = rec.glName;
    f.objGen = rec.objGen;
    f.storageGen = rec.storageGen;
    f.logicalBytes = rec.allocatedLogicalBytes;
    f.prevLogicalBytes = prevBytes;
    f.specJson = &rec.specJson;
    st.writeEventLocked(f, false);
    st.pushATraceCountersLocked();

    if (st.atrace.canTrace()) {
        st.atrace.beginSection(sanitizeATraceText(rec.shortLabel).c_str());
        st.atrace.endSection();
    }
}

void GLES3GPUMemoryTracker::onRenderbufferStorageAlloc(GLES3GPUTexture *gpuTexture, bool fromFramebufferFinalize) noexcept {
    if (gpuTexture == nullptr || gpuTexture->glRenderbuffer == 0U) {
        return;
    }
    const uint64_t newBytes = computeGLTextureStorageBytes(gpuTexture);
    const ccstd::string spec = buildTextureSpecJson(gpuTexture, gpuTexture->width, gpuTexture->height);

    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.confirmStorageLocked(ObjectType::TEXTURE, gpuTexture->diagTypedID);

    auto it = st.activeStorages.find(gpuTexture);
    const bool hadExisting = (it != st.activeStorages.end());
    uint64_t prevBytes = 0;
    uint32_t objGen = 0;
    uint32_t storageGen = 1;
    bool isRealloc = hadExisting;
    if (hadExisting) {
        prevBytes = it->second.allocatedLogicalBytes;
        storageGen = it->second.storageGen + 1U;
        if (it->second.glName == gpuTexture->glRenderbuffer && it->second.glNamespace == GLNamespace::RENDERBUFFER) {
            objGen = it->second.objGen;
        } else {
            objGen = st.nextGLObjectGen(GLNamespace::RENDERBUFFER, gpuTexture->glRenderbuffer);
        }
        st.subtractStorageFromTotalsLocked(it->second);
    } else {
        objGen = st.nextGLObjectGen(GLNamespace::RENDERBUFFER, gpuTexture->glRenderbuffer);
        if (auto metaIt = st.objectsByKey.find(objectKey(ObjectType::TEXTURE, gpuTexture->diagTypedID));
            metaIt != st.objectsByKey.end() && metaIt->second.lastStorageGen > 0U) {
            storageGen = metaIt->second.lastStorageGen + 1U;
            isRealloc = true;
        }
    }

    ActiveStorageRecord rec;
    rec.typedID = gpuTexture->diagTypedID;
    rec.shareGroupID = st.shareGroupID;
    rec.glNamespace = GLNamespace::RENDERBUFFER;
    rec.glName = gpuTexture->glRenderbuffer;
    rec.objGen = objGen;
    rec.storageGen = storageGen;
    rec.allocatedLogicalBytes = newBytes;
    rec.isCpuTransfer = false;
    rec.specJson = spec;
    {
        char sbuf[160];
        std::snprintf(sbuf, sizeof(sbuf), "%ux%u %s(0x%x) samples=%d",
                      gpuTexture->width, gpuTexture->height,
                      glInternalFmtToName(gpuTexture->glInternalFmt),
                      static_cast<unsigned>(gpuTexture->glInternalFmt),
                      std::max<GLint>(1, gpuTexture->glSamples));
        rec.specSummary = sbuf;
    }
    rec.shortLabel = st.buildLabelLocked("RB", ObjectType::TEXTURE, rec.typedID, objGen, storageGen);

    st.activeStorages[gpuTexture] = rec;
    st.addStorageToTotalsLocked(rec);
    st.applyGLObjectLabelLocked(GL_RENDERBUFFER, gpuTexture->glRenderbuffer, rec.shortLabel);

    const char *evt = fromFramebufferFinalize ? "GL_RB_LAZY_MSAA_ALLOC"
                                              : (isRealloc ? "GL_RB_STORAGE_REALLOC" : "GL_RB_STORAGE_ALLOC");
    Impl::EventFields f;
    f.event = evt;
    f.objType = ObjectType::TEXTURE;
    f.typedID = rec.typedID;
    f.glType = "GL_RENDERBUFFER";
    f.glName = rec.glName;
    f.objGen = rec.objGen;
    f.storageGen = rec.storageGen;
    f.logicalBytes = newBytes;
    f.prevLogicalBytes = prevBytes;
    f.specJson = &rec.specJson;
    st.writeEventLocked(f, false);
    st.pushATraceCountersLocked();

    if (st.atrace.canTrace()) {
        st.atrace.beginSection(sanitizeATraceText(rec.shortLabel).c_str());
        st.atrace.endSection();
    }
}

void GLES3GPUMemoryTracker::onTextureDestroyGL(GLES3GPUTexture *gpuTexture) noexcept {
    if (gpuTexture == nullptr) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);

    auto it = st.activeStorages.find(gpuTexture);
    const bool isExternal = hasFlag(gpuTexture->flags, TextureFlagBit::EXTERNAL_OES) ||
                            hasFlag(gpuTexture->flags, TextureFlagBit::EXTERNAL_NORMAL);
    if (it != st.activeStorages.end()) {
        const ActiveStorageRecord rec = it->second;
        if (!isExternal) {
            st.subtractStorageFromTotalsLocked(rec);
        }
        Impl::EventFields f;
        f.event = isExternal ? "EXTERNAL_TEXTURE_DETACH" : "GL_DELETE_SUBMIT";
        f.objType = ObjectType::TEXTURE;
        f.typedID = rec.typedID;
        f.glType = glNamespaceToStr(rec.glNamespace);
        f.glName = rec.glName;
        f.objGen = rec.objGen;
        f.storageGen = rec.storageGen;
        f.logicalBytes = 0;
        f.prevLogicalBytes = rec.allocatedLogicalBytes;
        f.specJson = &rec.specJson;
        st.writeEventLocked(f, false);

        st.activeStorages.erase(it);
        st.confirmStorageLocked(ObjectType::TEXTURE, gpuTexture->diagTypedID);
        auto metaIt = st.objectsByKey.find(objectKey(ObjectType::TEXTURE, gpuTexture->diagTypedID));
        if (metaIt != st.objectsByKey.end() && !metaIt->second.destroyRequested) {
            metaIt->second.lastStorageGen = rec.storageGen;
        }
        st.pushATraceCountersLocked();
    }
}

void GLES3GPUMemoryTracker::onFirstTextureUpload(GLES3GPUTexture *gpuTexture) noexcept {
    if (gpuTexture == nullptr || gpuTexture->glTexture == 0U || gpuTexture->diagFirstUploaded) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto *meta = st.findMetaLocked(ObjectType::TEXTURE, gpuTexture->diagTypedID);
    auto it = st.activeStorages.find(gpuTexture);
    if (it == st.activeStorages.end() || (meta && meta->storageUnknown) || glGetError() != GL_NO_ERROR) {
        return;
    }
    gpuTexture->diagFirstUploaded = true;
    Impl::EventFields f;
    f.event = "FIRST_TEXTURE_UPLOAD";
    f.objType = ObjectType::TEXTURE;
    f.typedID = it->second.typedID;
    f.glType = glNamespaceToStr(it->second.glNamespace);
    f.glName = it->second.glName;
    f.objGen = it->second.objGen;
    f.storageGen = it->second.storageGen;
    f.logicalBytes = it->second.allocatedLogicalBytes;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onTextureMipmapsGenerated(GLES3GPUTexture *gpuTexture, GLenum target) noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto it = st.activeStorages.find(gpuTexture);
    if (it == st.activeStorages.end() || it->second.mipmapsReported) {
        return;
    }
    auto &rec = it->second;
    rec.mipmapsReported = true;
    GLint baseLevel = 0;
    GLint maxLevel = 0;
    glGetTexParameteriv(target, GL_TEXTURE_BASE_LEVEL, &baseLevel);
    glGetTexParameteriv(target, GL_TEXTURE_MAX_LEVEL, &maxLevel);

    const bool mutableStorage = gpuTexture->type == TextureType::TEX2D &&
                                hasFlag(gpuTexture->flags, TextureFlagBit::MUTABLE_STORAGE);
    const bool known = baseLevel >= 0 && maxLevel >= baseLevel &&
                       (!mutableStorage || static_cast<uint32_t>(baseLevel) == gpuTexture->mipLevel);
    uint32_t generatedLevels = 0;
    const uint64_t previousBytes = rec.allocatedLogicalBytes;
    if (known) {
        const auto base = static_cast<uint32_t>(baseLevel);
        const uint32_t depth = gpuTexture->type == TextureType::TEX3D ? gpuTexture->depth : 1U;
        uint32_t extent = std::max({rec.width, rec.height, depth});
        for (uint32_t i = 0; !mutableStorage && i < base && extent > 1U; ++i) {
            extent >>= 1U;
        }
        uint32_t last = static_cast<uint32_t>(maxLevel);
        if (!mutableStorage) {
            last = std::min(last, std::max(1U, gpuTexture->mipLevel) - 1U);
        }
        for (; extent > 1U && base + generatedLevels < last; extent >>= 1U) {
            ++generatedLevels;
        }
        if (mutableStorage) {
            st.subtractStorageFromTotalsLocked(rec);
            const uint32_t bpp = uncompressedBppByGLInternalFmt(gpuTexture->glInternalFmt);
            rec.allocatedLogicalBytes = static_cast<uint64_t>(rec.width) * rec.height * bpp;
            rec.generatedMipBytes.resize(std::max<size_t>(generatedLevels, rec.generatedMipBytes.size()));
            uint32_t width = rec.width;
            uint32_t height = rec.height;
            for (uint32_t i = 0; i < generatedLevels; ++i) {
                width = std::max(1U, width >> 1U);
                height = std::max(1U, height >> 1U);
                rec.generatedMipBytes[i] = static_cast<uint64_t>(width) * height * bpp;
            }
            for (const uint64_t mipBytes : rec.generatedMipBytes) {
                rec.allocatedLogicalBytes += mipBytes;
            }
            st.addStorageToTotalsLocked(rec);
        }
    }

    const ccstd::string extra = "\"base_level\":" + std::to_string(baseLevel) +
                                ",\"generated_levels\":" + (known ? std::to_string(generatedLevels) : "null");
    Impl::EventFields f;
    f.event = "TEXTURE_MIPMAPS_GENERATED";
    f.objType = ObjectType::TEXTURE;
    f.typedID = rec.typedID;
    f.glType = "GL_TEXTURE";
    f.glName = rec.glName;
    f.objGen = rec.objGen;
    f.storageGen = rec.storageGen;
    f.logicalBytes = rec.allocatedLogicalBytes;
    f.prevLogicalBytes = previousBytes;
    f.specJson = &rec.specJson;
    f.extraJsonFields = &extra;
    st.writeEventLocked(f);
}

void GLES3GPUMemoryTracker::onBufferStorageAlloc(GLES3GPUBuffer *gpuBuffer, bool isResize) noexcept {
    if (gpuBuffer == nullptr) {
        return;
    }
    const bool isCpuOnly = (gpuBuffer->glBuffer == 0U);
    const uint64_t newBytes = static_cast<uint64_t>(gpuBuffer->size);
    const ccstd::string spec = buildBufferSpecJson(gpuBuffer);

    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    gpuBuffer->diagFirstUploaded = false;
    st.confirmStorageLocked(ObjectType::BUFFER, gpuBuffer->diagTypedID);

    auto it = st.activeStorages.find(gpuBuffer);
    const bool hadExisting = (it != st.activeStorages.end());
    uint64_t prevBytes = 0;
    uint32_t objGen = 0;
    uint32_t storageGen = 1;
    bool isRealloc = hadExisting;
    if (hadExisting) {
        prevBytes = it->second.allocatedLogicalBytes;
        storageGen = it->second.storageGen + 1U;
        if (!isCpuOnly && it->second.glName == gpuBuffer->glBuffer) {
            objGen = it->second.objGen;
        } else if (!isCpuOnly) {
            objGen = st.nextGLObjectGen(GLNamespace::BUFFER, gpuBuffer->glBuffer);
        }
        st.subtractStorageFromTotalsLocked(it->second);
    } else {
        if (!isCpuOnly) {
            objGen = st.nextGLObjectGen(GLNamespace::BUFFER, gpuBuffer->glBuffer);
        }
        if (auto metaIt = st.objectsByKey.find(objectKey(ObjectType::BUFFER, gpuBuffer->diagTypedID));
            metaIt != st.objectsByKey.end() && metaIt->second.lastStorageGen > 0U) {
            storageGen = metaIt->second.lastStorageGen + 1U;
            isRealloc = true;
        }
    }

    ActiveStorageRecord rec;
    rec.typedID = gpuBuffer->diagTypedID;
    rec.shareGroupID = st.shareGroupID;
    rec.glNamespace = GLNamespace::BUFFER;
    rec.glName = gpuBuffer->glBuffer;
    rec.objGen = objGen;
    rec.storageGen = storageGen;
    rec.allocatedLogicalBytes = newBytes;
    rec.isCpuTransfer = isCpuOnly;
    rec.specJson = spec;
    {
        char sbuf[128];
        std::snprintf(sbuf, sizeof(sbuf), "size=%u (%s)", gpuBuffer->size, formatUsageFlags(gpuBuffer->usage).c_str());
        rec.specSummary = sbuf;
    }
    rec.shortLabel = st.buildLabelLocked(isCpuOnly ? "CPU_B" : "B", ObjectType::BUFFER, rec.typedID, objGen, storageGen);

    st.activeStorages[gpuBuffer] = rec;
    st.addStorageToTotalsLocked(rec);
    if (!isCpuOnly && gpuBuffer->glBuffer != 0U) {
        st.applyGLObjectLabelLocked(GL_BUFFER, gpuBuffer->glBuffer, rec.shortLabel);
    }

    const char *evt = isCpuOnly ? ((isResize || isRealloc) ? "CPU_BUFFER_REALLOC" : "CPU_BUFFER_ALLOC")
                                : ((isResize || isRealloc) ? "GL_BUFFER_REALLOC" : "GL_BUFFER_ALLOC");
    Impl::EventFields f;
    f.event = evt;
    f.objType = ObjectType::BUFFER;
    f.typedID = rec.typedID;
    f.glType = isCpuOnly ? "CPU_MALLOC" : "GL_BUFFER";
    f.glName = rec.glName;
    f.objGen = rec.objGen;
    f.storageGen = rec.storageGen;
    f.logicalBytes = newBytes;
    f.prevLogicalBytes = prevBytes;
    f.specJson = &rec.specJson;
    st.writeEventLocked(f, false);
    st.pushATraceCountersLocked();

    if (!isCpuOnly && st.atrace.canTrace()) {
        st.atrace.beginSection(sanitizeATraceText(rec.shortLabel).c_str());
        st.atrace.endSection();
    }
}

void GLES3GPUMemoryTracker::onBufferDestroyGL(GLES3GPUBuffer *gpuBuffer) noexcept {
    if (gpuBuffer == nullptr) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);

    auto it = st.activeStorages.find(gpuBuffer);
    if (it != st.activeStorages.end()) {
        const ActiveStorageRecord rec = it->second;
        st.subtractStorageFromTotalsLocked(rec);

        Impl::EventFields f;
        f.event = rec.isCpuTransfer ? "CPU_BUFFER_FREE" : "GL_DELETE_SUBMIT";
        f.objType = ObjectType::BUFFER;
        f.typedID = rec.typedID;
        f.glType = rec.isCpuTransfer ? "CPU_MALLOC" : "GL_BUFFER";
        f.glName = rec.glName;
        f.objGen = rec.objGen;
        f.storageGen = rec.storageGen;
        f.logicalBytes = 0;
        f.prevLogicalBytes = rec.allocatedLogicalBytes;
        f.specJson = &rec.specJson;
        st.writeEventLocked(f, false);

        st.activeStorages.erase(it);
        st.confirmStorageLocked(ObjectType::BUFFER, gpuBuffer->diagTypedID);
        auto metaIt = st.objectsByKey.find(objectKey(ObjectType::BUFFER, gpuBuffer->diagTypedID));
        if (metaIt != st.objectsByKey.end() && !metaIt->second.destroyRequested) {
            metaIt->second.lastStorageGen = rec.storageGen;
        }
        st.pushATraceCountersLocked();
    }
}

void GLES3GPUMemoryTracker::onFirstBufferUpload(GLES3GPUBuffer *gpuBuffer) noexcept {
    if (gpuBuffer == nullptr || gpuBuffer->glBuffer == 0U || gpuBuffer->diagFirstUploaded) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto *meta = st.findMetaLocked(ObjectType::BUFFER, gpuBuffer->diagTypedID);
    auto it = st.activeStorages.find(gpuBuffer);
    if (it == st.activeStorages.end() || (meta && meta->storageUnknown) || glGetError() != GL_NO_ERROR) {
        return;
    }
    gpuBuffer->diagFirstUploaded = true;
    Impl::EventFields f;
    f.event = "FIRST_BUFFER_UPLOAD";
    f.objType = ObjectType::BUFFER;
    f.typedID = it->second.typedID;
    f.glType = "GL_BUFFER";
    f.glName = it->second.glName;
    f.objGen = it->second.objGen;
    f.storageGen = it->second.storageGen;
    f.logicalBytes = it->second.allocatedLogicalBytes;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onFramebufferFinalize(GLES3GPUFramebuffer *gpuFBO,
                                                  GLuint fboHandle,
                                                  bool isResolveFBO,
                                                  bool isSwapchain, GLenum status) noexcept {
    if (gpuFBO == nullptr) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);

    const uint32_t objGen = isSwapchain ? 0U : st.nextGLObjectGen(GLNamespace::FRAMEBUFFER, fboHandle);
    if (!isSwapchain && fboHandle != 0U && status == GL_FRAMEBUFFER_COMPLETE) {
        const ccstd::string label = st.buildLabelLocked(isResolveFBO ? "FBO_RES" : "FBO", ObjectType::FRAMEBUFFER, gpuFBO->diagTypedID, objGen, 1U);
        st.applyGLObjectLabelLocked(GL_FRAMEBUFFER, fboHandle, label);
    }

    std::ostringstream spec;
    spec << "{\"w\":" << gpuFBO->width
         << ",\"h\":" << gpuFBO->height
         << ",\"is_resolve\":" << (isResolveFBO ? "true" : "false")
         << ",\"is_swapchain\":" << (isSwapchain ? "true" : "false")
         << ",\"status\":" << status
         << ",\"color_att_ids\":[";
    for (size_t i = 0; i < gpuFBO->gpuColorViews.size(); ++i) {
        if (i > 0) spec << ",";
        const auto *v = gpuFBO->gpuColorViews[i];
        spec << (v && v->gpuTexture ? v->gpuTexture->diagTypedID : 0U);
    }
    spec << "],\"ds_att_id\":"
         << (gpuFBO->gpuDepthStencilView && gpuFBO->gpuDepthStencilView->gpuTexture
                 ? gpuFBO->gpuDepthStencilView->gpuTexture->diagTypedID
                 : 0U)
         << ",\"ds_resolve_att_id\":"
         << (gpuFBO->gpuDepthStencilResolveView && gpuFBO->gpuDepthStencilResolveView->gpuTexture
                 ? gpuFBO->gpuDepthStencilResolveView->gpuTexture->diagTypedID
                 : 0U)
         << "}";
    const ccstd::string specStr = spec.str();

    Impl::EventFields f;
    f.event = status == GL_FRAMEBUFFER_COMPLETE ? "FBO_FINALIZE" : "FBO_INCOMPLETE";
    f.objType = ObjectType::FRAMEBUFFER;
    f.typedID = gpuFBO->diagTypedID;
    f.glType = "GL_FRAMEBUFFER";
    f.glName = fboHandle;
    f.objGen = objGen;
    f.storageGen = 1;
    f.logicalBytes = 0;
    f.specJson = &specStr;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onImplicitMSAAAttachment(const GLES3GPUFramebuffer *gpuFBO, GLuint fboHandle,
                                                     GLenum attachment, const GLES3GPUTextureView *view,
                                                     GLint samples) noexcept {
    if (gpuFBO == nullptr) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    const ccstd::string extra = "\"attachment\":" + std::to_string(attachment) +
                                ",\"texture_typed_id\":" + std::to_string(view->gpuTexture->diagTypedID) +
                                ",\"mip_level\":" + std::to_string(view->baseLevel) +
                                ",\"requested_samples\":" + std::to_string(samples) +
                                ",\"driver_storage_bytes\":null";
    Impl::EventFields f;
    f.event = "FBO_IMPLICIT_MSAA_ATTACHMENT";
    f.objType = ObjectType::FRAMEBUFFER;
    f.typedID = gpuFBO->diagTypedID;
    f.glType = "GL_FRAMEBUFFER";
    f.glName = fboHandle;
    f.extraJsonFields = &extra;
    st.writeEventLocked(f);
}

void GLES3GPUMemoryTracker::onFramebufferDestroyGL(GLES3GPUFramebuffer *gpuFBO,
                                                   GLuint fboHandle,
                                                   bool isResolveFBO) noexcept {
    if (gpuFBO == nullptr) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    std::ostringstream spec;
    spec << "{\"is_resolve\":" << (isResolveFBO ? "true" : "false") << "}";
    const ccstd::string specStr = spec.str();

    Impl::EventFields f;
    f.event = "FBO_DELETE_SUBMIT";
    f.objType = ObjectType::FRAMEBUFFER;
    f.typedID = gpuFBO->diagTypedID;
    f.glType = "GL_FRAMEBUFFER";
    f.glName = fboHandle;
    f.specJson = &specStr;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onInternalCacheFBOChange(const char *eventName,
                                                     GLuint fboHandle,
                                                     GLuint targetResource,
                                                     bool isTexture,
                                                     uint32_t mipLevel) noexcept {
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    std::ostringstream spec;
    spec << "{\"target_gl_res\":" << targetResource
         << ",\"target_is_tex\":" << (isTexture ? "true" : "false")
         << ",\"mip\":" << mipLevel << "}";
    const ccstd::string specStr = spec.str();

    Impl::EventFields f;
    f.event = eventName;
    f.objType = ObjectType::FRAMEBUFFER;
    f.glType = "GL_FRAMEBUFFER";
    f.glName = fboHandle;
    f.specJson = &specStr;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onShaderProgramLinked(GLES3GPUShader *gpuShader, bool fromBinary, uint32_t binaryBytes) noexcept {
    if (gpuShader == nullptr || gpuShader->glProgram == 0U) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);

    const uint32_t objGen = st.nextGLObjectGen(GLNamespace::PROGRAM, gpuShader->glProgram);
    ccstd::string shortName = gpuShader->name;
    if (shortName.size() > 48) {
        shortName = shortName.substr(0, 48);
    }
    std::ostringstream label;
    label << "P#" << gpuShader->diagTypedID << ".g" << objGen << ":" << shortName;
    st.applyGLObjectLabelLocked(GL_PROGRAM, gpuShader->glProgram, label.str());

    std::ostringstream spec;
    spec << "{\"shader_name\":"; appendJsonEscaped(spec, gpuShader->name);
    spec << ",\"from_binary\":" << (fromBinary ? "true" : "false");
    spec << ",\"program_binary_bytes\":" << binaryBytes << "}";
    const ccstd::string specStr = spec.str();

    Impl::EventFields f;
    f.event = "SHADER_PROGRAM_LINKED";
    f.objType = ObjectType::SHADER;
    f.typedID = gpuShader->diagTypedID;
    f.glType = "GL_PROGRAM";
    f.glName = gpuShader->glProgram;
    f.objGen = objGen;
    f.storageGen = 1;
    f.specJson = &specStr;
    st.writeEventLocked(f, false);
}

void GLES3GPUMemoryTracker::onShaderProgramDestroyGL(GLES3GPUShader *gpuShader) noexcept {
    if (gpuShader == nullptr || gpuShader->glProgram == 0U) {
        return;
    }
    auto &st = trackerImpl();
    std::lock_guard<std::mutex> lock(st.mutex);
    Impl::EventFields f;
    f.event = "SHADER_PROGRAM_DELETE";
    f.objType = ObjectType::SHADER;
    f.typedID = gpuShader->diagTypedID;
    f.glType = "GL_PROGRAM";
    f.glName = gpuShader->glProgram;
    st.writeEventLocked(f, false);
}

} // namespace gfx
} // namespace cc

#endif
