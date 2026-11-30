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
    #ifndef GL_BUFFER
        #define GL_BUFFER 0x82E0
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

} // namespace gfx
} // namespace cc

#endif
