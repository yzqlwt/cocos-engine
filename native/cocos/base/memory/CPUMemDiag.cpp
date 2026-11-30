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

#include "base/memory/CPUMemDiag.h"

#if CC_USE_GLES3_GPU_MEM_DIAG && CC_PLATFORM == CC_PLATFORM_ANDROID

#include "base/memory/MemoryDiagLog.h"

#include <android/log.h>
#include <cxxabi.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
void *__real_malloc(size_t size);
void *__real_calloc(size_t nmemb, size_t size);
void *__real_realloc(void *ptr, size_t size);
void __real_free(void *ptr);
void *__real_memalign(size_t alignment, size_t size);
int __real_posix_memalign(void **memptr, size_t alignment, size_t size);
}

namespace cc {
namespace {

constexpr uint32_t kNumPtrShards = 32;
constexpr uint32_t kMaxCallstackDepth = 20;
constexpr uint32_t kSmallAllocMaxDepth = 12;
constexpr size_t kSmallAllocThreshold = 16384;
constexpr size_t kBucketChunkShift = 12; // 4096 buckets per chunk
constexpr size_t kBucketChunkSize = 1ULL << kBucketChunkShift;
constexpr size_t kBucketChunkMask = kBucketChunkSize - 1;
constexpr size_t kMaxChunks = 256; // up to 1,048,576 unique callstack+tag buckets
constexpr int kMaxTagDepth = 16;
constexpr size_t kTagTextCap = 96;

std::atomic<uint64_t> gDiagOverheadBytes{0};
std::atomic<int64_t> gHookedLiveBytes{0};
std::atomic<int64_t> gHookedLiveCount{0};
std::atomic<uint64_t> gDroppedAllocations{0};

pthread_mutex_t gV8Lock = PTHREAD_MUTEX_INITIALIZER;
V8MemStatsSnapshot gV8Stats{};

inline void *mmapAlloc(size_t bytes) noexcept {
    const size_t pageAligned = (bytes + 4095ULL) & ~4095ULL;
    void *p = mmap(nullptr, pageAligned, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return nullptr;
    }
    gDiagOverheadBytes.fetch_add(pageAligned, std::memory_order_relaxed);
    return p;
}

inline void mmapFree(void *p, size_t bytes) noexcept {
    if (!p || bytes == 0) {
        return;
    }
    const size_t pageAligned = (bytes + 4095ULL) & ~4095ULL;
    munmap(p, pageAligned);
    gDiagOverheadBytes.fetch_sub(pageAligned, std::memory_order_relaxed);
}

inline uint64_t hashMix64(uint64_t x) noexcept {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

inline uint32_t fnv1a32(const char *s) noexcept {
    uint32_t h = 2166136261U;
    if (!s) {
        return h;
    }
    for (; *s != '\0'; ++s) {
        h ^= static_cast<uint8_t>(*s);
        h *= 16777619U;
    }
    return h;
}

struct ThreadTagFrame {
    char text[kTagTextCap];
    uint32_t hash;
};

struct ThreadDiagState {
    int hookDepth;
    uint64_t stackLow;
    uint64_t stackHigh;
    bool stackBoundsInit;
    bool threadNameInit;
    char threadName[16];
    uint32_t threadTagHash;
    int tagDepth;
    uint32_t overflowTagDepth;
    ThreadTagFrame tagFrames[kMaxTagDepth];
};

std::atomic<int> gTlsKeyState{0}; // 0=uninit, 1=initing, 2=ready
pthread_key_t gDiagTlsKey{};

void destroyThreadDiagState(void *ptr) noexcept {
    if (ptr) {
        mmapFree(ptr, sizeof(ThreadDiagState));
    }
}

inline ThreadDiagState *getThreadState() noexcept {
    const int state = gTlsKeyState.load(std::memory_order_acquire);
    if (state == 0) {
        int expected = 0;
        if (gTlsKeyState.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            if (pthread_key_create(&gDiagTlsKey, destroyThreadDiagState) == 0) {
                gTlsKeyState.store(2, std::memory_order_release);
            } else {
                gTlsKeyState.store(0, std::memory_order_release);
                return nullptr;
            }
        } else {
            return nullptr;
        }
    } else if (state == 1) {
        return nullptr;
    }

    auto *st = static_cast<ThreadDiagState *>(pthread_getspecific(gDiagTlsKey));
    if (!st) {
        st = static_cast<ThreadDiagState *>(mmapAlloc(sizeof(ThreadDiagState)));
        if (!st) {
            return nullptr;
        }
        if (pthread_setspecific(gDiagTlsKey, st) != 0) {
            mmapFree(st, sizeof(ThreadDiagState));
            return nullptr;
        }
    }
    return st;
}

struct HookGuard {
    ThreadDiagState *state{nullptr};
    explicit HookGuard(ThreadDiagState *st) noexcept : state(st) {
        if (state) {
            ++state->hookDepth;
        }
    }
    ~HookGuard() noexcept {
        if (state) {
            --state->hookDepth;
        }
    }
};

inline void ensureThreadMeta(ThreadDiagState *st) noexcept {
    if (!st) {
        return;
    }
    if (!st->stackBoundsInit) {
        st->stackBoundsInit = true;
        pthread_attr_t attr;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            void *stackAddr = nullptr;
            size_t stackSize = 0;
            if (pthread_attr_getstack(&attr, &stackAddr, &stackSize) == 0 && stackAddr && stackSize > 0) {
                st->stackLow = reinterpret_cast<uint64_t>(stackAddr);
                st->stackHigh = st->stackLow + static_cast<uint64_t>(stackSize);
            }
            pthread_attr_destroy(&attr);
        }
    }
    if (!st->threadNameInit) {
        st->threadNameInit = true;
        char rawName[16] = {0};
        if (prctl(PR_GET_NAME, rawName, 0, 0, 0) != 0 || rawName[0] == '\0') {
            std::snprintf(st->threadName, sizeof(st->threadName), "tid_%lld",
                          static_cast<long long>(gettid()));
        } else {
            rawName[sizeof(rawName) - 1] = '\0';
            std::snprintf(st->threadName, sizeof(st->threadName), "%s", rawName);
        }
        st->threadTagHash = fnv1a32(st->threadName);
    }
}

inline void getCurrentTag(const ThreadDiagState *st, const char **outText, uint32_t *outHash) noexcept {
    if (st && st->tagDepth > 0) {
        const ThreadTagFrame &f = st->tagFrames[st->tagDepth - 1];
        *outText = f.text;
        *outHash = f.hash;
        return;
    }
    *outText = (st && st->threadName[0]) ? st->threadName : "untagged";
    *outHash = st ? st->threadTagHash : 0U;
}

uint8_t captureCallstack(const ThreadDiagState *st, uintptr_t *outFrames, uint8_t maxFrames) noexcept {
#if defined(__aarch64__)
    uint64_t fp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
    const uint64_t low = st ? st->stackLow : 0;
    const uint64_t high = st ? st->stackHigh : 0;
    uint8_t count = 0;
    uint8_t skipped = 0;
    while (count < maxFrames && fp != 0) {
        if ((fp & 0x7ULL) != 0) {
            break;
        }
        if (high > low && (fp < low || fp + 16 > high)) {
            break;
        }
        const uint64_t nextFp = *reinterpret_cast<const uint64_t *>(fp);
        const uint64_t lr = *reinterpret_cast<const uint64_t *>(fp + 8);
        if (lr < 0x10000ULL) {
            break;
        }
        // Skip frame 0 (captureCallstack itself); symbolizer filters internal wrapper frames
        if (skipped < 1) {
            ++skipped;
        } else {
            outFrames[count++] = static_cast<uintptr_t>(lr - 4);
        }
        if (nextFp <= fp || (nextFp - fp) > (2ULL * 1024ULL * 1024ULL)) {
            break;
        }
        fp = nextFp;
    }
    return count;
#else
    (void)outFrames;
    (void)maxFrames;
    return 0;
#endif
}

struct AggBucket {
    uint64_t keyHash;
    uint32_t tagHash;
    uint8_t depth;
    uint8_t _pad[3];
    uintptr_t frames[kMaxCallstackDepth];
    char tag[kTagTextCap];
    std::atomic<int64_t> liveBytes;
    std::atomic<int64_t> liveCount;
    std::atomic<uint64_t> totalAllocBytes;
    std::atomic<uint64_t> peakLiveBytes;
    int64_t baselineBytes;
};

struct AggTable {
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    AggBucket *chunks[kMaxChunks]{};
    uint32_t nextIdx{1}; // 0 means invalid/untracked
    uint32_t *hashSlots{nullptr};
    size_t hashCapacity{0};

    bool ensureHashCapacityLocked() noexcept {
        if (hashCapacity == 0) {
            const size_t initCap = 65536;
            hashSlots = static_cast<uint32_t *>(mmapAlloc(initCap * sizeof(uint32_t)));
            if (!hashSlots) {
                return false;
            }
            hashCapacity = initCap;
            return true;
        }
        if (static_cast<size_t>(nextIdx) * 10ULL < hashCapacity * 7ULL) {
            return true;
        }
        const size_t newCap = hashCapacity * 2;
        uint32_t *newSlots = static_cast<uint32_t *>(mmapAlloc(newCap * sizeof(uint32_t)));
        if (!newSlots) {
            return false;
        }
        const size_t mask = newCap - 1;
        for (uint32_t idx = 1; idx < nextIdx; ++idx) {
            const AggBucket *b = getBucket(idx);
            size_t pos = static_cast<size_t>(b->keyHash) & mask;
            while (newSlots[pos] != 0) {
                pos = (pos + 1) & mask;
            }
            newSlots[pos] = idx;
        }
        mmapFree(hashSlots, hashCapacity * sizeof(uint32_t));
        hashSlots = newSlots;
        hashCapacity = newCap;
        return true;
    }

    inline AggBucket *getBucket(uint32_t idx) const noexcept {
        if (idx == 0) {
            return nullptr;
        }
        const size_t chunkIdx = idx >> kBucketChunkShift;
        if (chunkIdx >= kMaxChunks || !chunks[chunkIdx]) {
            return nullptr;
        }
        return &chunks[chunkIdx][idx & kBucketChunkMask];
    }

    uint32_t getOrCreateBucket(const uintptr_t *frames, uint8_t depth, const char *tagText, uint32_t tagHash) noexcept {
        uint64_t h = hashMix64(static_cast<uint64_t>(tagHash) | (static_cast<uint64_t>(depth) << 32));
        for (uint8_t i = 0; i < depth; ++i) {
            h = hashMix64(h ^ static_cast<uint64_t>(frames[i]));
        }

        pthread_mutex_lock(&lock);
        if (!ensureHashCapacityLocked()) {
            pthread_mutex_unlock(&lock);
            return 0;
        }
        const size_t mask = hashCapacity - 1;
        size_t pos = static_cast<size_t>(h) & mask;
        while (hashSlots[pos] != 0) {
            const uint32_t idx = hashSlots[pos];
            const AggBucket *b = getBucket(idx);
            if (b && b->keyHash == h && b->depth == depth && b->tagHash == tagHash &&
                std::memcmp(b->frames, frames, depth * sizeof(uintptr_t)) == 0 &&
                std::strncmp(b->tag, tagText, kTagTextCap - 1) == 0) {
                pthread_mutex_unlock(&lock);
                return idx;
            }
            pos = (pos + 1) & mask;
        }

        const uint32_t newIdx = nextIdx;
        const size_t chunkIdx = newIdx >> kBucketChunkShift;
        if (chunkIdx >= kMaxChunks) {
            pthread_mutex_unlock(&lock);
            return 0;
        }
        if (!chunks[chunkIdx]) {
            void *mem = mmapAlloc(kBucketChunkSize * sizeof(AggBucket));
            if (!mem) {
                pthread_mutex_unlock(&lock);
                return 0;
            }
            chunks[chunkIdx] = static_cast<AggBucket *>(mem);
        }
        AggBucket *nb = &chunks[chunkIdx][newIdx & kBucketChunkMask];
        nb->keyHash = h;
        nb->tagHash = tagHash;
        nb->depth = depth;
        if (depth > 0) {
            std::memcpy(nb->frames, frames, depth * sizeof(uintptr_t));
        }
        std::snprintf(nb->tag, kTagTextCap, "%s", tagText ? tagText : "untagged");
        nb->liveBytes.store(0, std::memory_order_relaxed);
        nb->liveCount.store(0, std::memory_order_relaxed);
        nb->totalAllocBytes.store(0, std::memory_order_relaxed);
        nb->peakLiveBytes.store(0, std::memory_order_relaxed);
        nb->baselineBytes = 0;

        hashSlots[pos] = newIdx;
        ++nextIdx;
        pthread_mutex_unlock(&lock);
        return newIdx;
    }
};

AggTable gAggTable;

struct PtrSlot {
    uintptr_t ptr; // 0 = empty, 1 = tombstone
    uint64_t size;
    uint32_t aggIdx;
    uint32_t _pad;
};

struct alignas(64) PtrShard {
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    PtrSlot *slots{nullptr};
    size_t capacity{0};
    size_t count{0};
    size_t tombstones{0};

    bool rehashLocked(size_t newCap) noexcept {
        PtrSlot *newSlots = static_cast<PtrSlot *>(mmapAlloc(newCap * sizeof(PtrSlot)));
        if (!newSlots) {
            return false;
        }
        const size_t mask = newCap - 1;
        for (size_t i = 0; i < capacity; ++i) {
            const PtrSlot &s = slots[i];
            if (s.ptr > 1) {
                size_t pos = static_cast<size_t>(hashMix64(s.ptr)) & mask;
                while (newSlots[pos].ptr != 0) {
                    pos = (pos + 1) & mask;
                }
                newSlots[pos] = s;
            }
        }
        if (slots) {
            mmapFree(slots, capacity * sizeof(PtrSlot));
        }
        slots = newSlots;
        capacity = newCap;
        tombstones = 0;
        return true;
    }

    bool insertOrReplace(uintptr_t ptr, uint64_t size, uint32_t aggIdx, PtrSlot &replaced) noexcept {
        pthread_mutex_lock(&lock);
        if (capacity == 0) {
            if (!rehashLocked(4096)) {
                pthread_mutex_unlock(&lock);
                return false;
            }
        } else if ((count + tombstones) * 10ULL >= capacity * 7ULL) {
            const size_t nextCap = (count * 2ULL >= capacity) ? (capacity * 2ULL) : capacity;
            rehashLocked(nextCap);
        }

        const size_t mask = capacity - 1;
        size_t pos = static_cast<size_t>(hashMix64(ptr)) & mask;
        size_t target = capacity;
        for (size_t probes = 0; probes < capacity; ++probes) {
            PtrSlot &slot = slots[pos];
            if (slot.ptr == ptr) {
                replaced = slot;
                slot = {ptr, size, aggIdx, 0};
                pthread_mutex_unlock(&lock);
                return true;
            }
            if (slot.ptr <= 1 && target == capacity) {
                target = pos;
            }
            if (slot.ptr == 0) {
                break;
            }
            pos = (pos + 1) & mask;
        }
        if (target != capacity) {
            if (slots[target].ptr == 1) {
                --tombstones;
            }
            slots[target] = {ptr, size, aggIdx, 0};
            ++count;
        }
        pthread_mutex_unlock(&lock);
        return target != capacity;
    }

    PtrSlot remove(uintptr_t ptr) noexcept {
        pthread_mutex_lock(&lock);
        const size_t mask = capacity - 1;
        size_t pos = static_cast<size_t>(hashMix64(ptr)) & mask;
        for (size_t probes = 0; probes < capacity; ++probes) {
            PtrSlot &slot = slots[pos];
            if (slot.ptr == 0) {
                break;
            }
            if (slot.ptr == ptr) {
                const PtrSlot removed = slot;
                slot = {1, 0, 0, 0};
                --count;
                ++tombstones;
                pthread_mutex_unlock(&lock);
                return removed;
            }
            pos = (pos + 1) & mask;
        }
        pthread_mutex_unlock(&lock);
        return {};
    }
};

PtrShard gPtrShards[kNumPtrShards];

inline PtrShard &shardForPtr(uintptr_t ptr) noexcept {
    return gPtrShards[hashMix64(ptr) & (kNumPtrShards - 1)];
}

inline void addBucketStats(uint32_t aggIdx, uint64_t size, bool newAllocation) noexcept {
    if (aggIdx != 0) {
        AggBucket *b = gAggTable.getBucket(aggIdx);
        if (b) {
            const int64_t cur = b->liveBytes.fetch_add(static_cast<int64_t>(size), std::memory_order_relaxed) + static_cast<int64_t>(size);
            b->liveCount.fetch_add(1, std::memory_order_relaxed);
            if (newAllocation) {
                b->totalAllocBytes.fetch_add(size, std::memory_order_relaxed);
            }
            uint64_t prevPeak = b->peakLiveBytes.load(std::memory_order_relaxed);
            while (cur > 0 && static_cast<uint64_t>(cur) > prevPeak &&
                   !b->peakLiveBytes.compare_exchange_weak(prevPeak, static_cast<uint64_t>(cur), std::memory_order_relaxed)) {
            }
        }
    }
    gHookedLiveBytes.fetch_add(static_cast<int64_t>(size), std::memory_order_relaxed);
    gHookedLiveCount.fetch_add(1, std::memory_order_relaxed);
}

inline void subBucketStats(uint32_t aggIdx, uint64_t size) noexcept {
    if (aggIdx != 0) {
        AggBucket *b = gAggTable.getBucket(aggIdx);
        if (b) {
            b->liveBytes.fetch_sub(static_cast<int64_t>(size), std::memory_order_relaxed);
            b->liveCount.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    gHookedLiveBytes.fetch_sub(static_cast<int64_t>(size), std::memory_order_relaxed);
    gHookedLiveCount.fetch_sub(1, std::memory_order_relaxed);
}

void recordPointer(uintptr_t addr, uint64_t size, uint32_t aggIdx, bool newAllocation) noexcept {
    PtrSlot replaced{};
    if (!shardForPtr(addr).insertOrReplace(addr, size, aggIdx, replaced)) {
        gDroppedAllocations.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (replaced.ptr != 0) {
        subBucketStats(replaced.aggIdx, replaced.size);
    }
    addBucketStats(aggIdx, size, newAllocation);
}

__attribute__((noinline)) void recordAlloc(ThreadDiagState *st, void *p, size_t size) noexcept {
    if (!p) {
        return;
    }
    ensureThreadMeta(st);
    const uint8_t maxD = size >= kSmallAllocThreshold ? static_cast<uint8_t>(kMaxCallstackDepth) : static_cast<uint8_t>(kSmallAllocMaxDepth);
    uintptr_t frames[kMaxCallstackDepth]{};
    const uint8_t depth = captureCallstack(st, frames, maxD);

    const char *tagText = nullptr;
    uint32_t tagHash = 0;
    getCurrentTag(st, &tagText, &tagHash);
    const uint32_t aggIdx = gAggTable.getOrCreateBucket(frames, depth, tagText, tagHash);

    if (aggIdx == 0) {
        gDroppedAllocations.fetch_add(1, std::memory_order_relaxed);
    }
    recordPointer(reinterpret_cast<uintptr_t>(p), size, aggIdx, true);
}

inline PtrSlot recordFree(void *p) noexcept {
    if (!p) {
        return {};
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    const PtrSlot removed = shardForPtr(addr).remove(addr);
    if (removed.ptr != 0) {
        subBucketStats(removed.aggIdx, removed.size);
    }
    return removed;
}

const char *baseName(const char *path) noexcept {
    if (!path) {
        return "?";
    }
    const char *slash = std::strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

std::string shortenSymbol(const char *rawName) {
    if (!rawName || !rawName[0]) {
        return "?";
    }
    int status = -1;
    char *demangled = abi::__cxa_demangle(rawName, nullptr, nullptr, &status);
    std::string out = (status == 0 && demangled != nullptr) ? demangled : rawName;
    if (demangled != nullptr) {
        __real_free(demangled);
    }
    if (out.size() > 96) {
        out.resize(93);
        out += "...";
    }
    return out;
}

bool isInternalDiagSymbol(const std::string &sym) noexcept {
    return sym.find("CPUMemDiag") != std::string::npos ||
           sym.find("__wrap_") != std::string::npos ||
           sym.find("recordAlloc") != std::string::npos;
}

std::string formatStack(const AggBucket &b, std::unordered_map<uintptr_t, std::string> &symCache) {
    if (b.depth == 0) {
        return "<no_frames>";
    }
    std::ostringstream oss;
    int emitted = 0;
    for (uint8_t i = 0; i < b.depth; ++i) {
        const uintptr_t pc = b.frames[i];
        auto it = symCache.find(pc);
        if (it == symCache.end()) {
            Dl_info info{};
            std::string formatted;
            if (dladdr(reinterpret_cast<const void *>(pc), &info) != 0) {
                const char *mod = baseName(info.dli_fname);
                if (info.dli_sname != nullptr) {
                    const std::string sym = shortenSymbol(info.dli_sname);
                    if (isInternalDiagSymbol(sym)) {
                        symCache.emplace(pc, std::string());
                        continue;
                    }
                    const uintptr_t saddr = reinterpret_cast<uintptr_t>(info.dli_saddr);
                    const uintptr_t off = (pc >= saddr) ? (pc - saddr) : 0;
                    char buf[240];
                    std::snprintf(buf, sizeof(buf), "%s!%s+0x%llx",
                                  mod, sym.c_str(), static_cast<unsigned long long>(off));
                    formatted = buf;
                } else {
                    const uintptr_t fbase = reinterpret_cast<uintptr_t>(info.dli_fbase);
                    const uintptr_t rel = (pc >= fbase) ? (pc - fbase) : pc;
                    char buf[96];
                    std::snprintf(buf, sizeof(buf), "%s+0x%llx", mod, static_cast<unsigned long long>(rel));
                    formatted = buf;
                }
            } else {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(pc));
                formatted = buf;
            }
            it = symCache.emplace(pc, std::move(formatted)).first;
        }
        if (it->second.empty()) {
            continue;
        }
        if (emitted > 0) {
            oss << " <- ";
        }
        oss << it->second;
        ++emitted;
        if (emitted >= 10) {
            break;
        }
    }
    return emitted > 0 ? oss.str() : "<internal>";
}

void appendJsonEscaped(std::ostringstream &oss, const std::string &str) {
    oss << "\"";
    for (char c : str) {
        switch (c) {
            case '\"': oss << "\\\""; break;
            case '\\': oss << "\\\\"; break;
            case '\n': oss << "\\n"; break;
            case '\r': oss << "\\r"; break;
            case '\t': oss << "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20U) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    oss << buf;
                } else {
                    oss << c;
                }
                break;
        }
    }
    oss << "\"";
}

} // namespace

void CPUMemDiag::pushScope(const char *category, const char *uuid, const char *name, const char *usage) noexcept {
    ThreadDiagState *st = getThreadState();
    if (!st) {
        return;
    }
    if (st->tagDepth >= kMaxTagDepth) {
        ++st->overflowTagDepth;
        return;
    }
    ThreadTagFrame &f = st->tagFrames[st->tagDepth++];
    const char *cat = (category && category[0]) ? category : "scope";
    const char *nm = (name && name[0]) ? name : "";
    const size_t nmLen = std::strlen(nm);
    if (nmLen > 40) {
        nm += (nmLen - 40);
    }
    char uuid8[12] = {0};
    if (uuid && uuid[0]) {
        std::snprintf(uuid8, sizeof(uuid8), "[%.8s]", uuid);
    }
    if (usage && usage[0]) {
        std::snprintf(f.text, sizeof(f.text), "%s:%s%s|%s", cat, nm, uuid8, usage);
    } else {
        std::snprintf(f.text, sizeof(f.text), "%s:%s%s", cat, nm, uuid8);
    }
    f.hash = fnv1a32(f.text);
}

void CPUMemDiag::popScope() noexcept {
    ThreadDiagState *st = getThreadState();
    if (st && st->overflowTagDepth > 0) {
        --st->overflowTagDepth;
    } else if (st && st->tagDepth > 0) {
        --st->tagDepth;
    }
}

void CPUMemDiag::recordV8Stats(const V8MemStatsSnapshot &stats) noexcept {
    pthread_mutex_lock(&gV8Lock);
    gV8Stats = stats;
    gV8Stats.valid = true;
    pthread_mutex_unlock(&gV8Lock);
}

V8MemStatsSnapshot CPUMemDiag::getV8Stats() noexcept {
    pthread_mutex_lock(&gV8Lock);
    const V8MemStatsSnapshot copy = gV8Stats;
    pthread_mutex_unlock(&gV8Lock);
    return copy;
}

uint64_t CPUMemDiag::getDroppedAllocations() noexcept {
    return gDroppedAllocations.load(std::memory_order_relaxed);
}

int64_t CPUMemDiag::getHookedLiveBytes() noexcept {
    return gHookedLiveBytes.load(std::memory_order_relaxed);
}

int64_t CPUMemDiag::getHookedLiveCount() noexcept {
    return gHookedLiveCount.load(std::memory_order_relaxed);
}

uint64_t CPUMemDiag::getDiagOverheadBytes() noexcept {
    return gDiagOverheadBytes.load(std::memory_order_relaxed);
}

void CPUMemDiag::resetBaseline() noexcept {
    pthread_mutex_lock(&gAggTable.lock);
    const uint32_t count = gAggTable.nextIdx;
    pthread_mutex_unlock(&gAggTable.lock);
    for (uint32_t i = 1; i < count; ++i) {
        AggBucket *b = gAggTable.getBucket(i);
        if (b) {
            b->baselineBytes = b->liveBytes.load(std::memory_order_relaxed);
        }
    }
}

void CPUMemDiag::dumpDeltaAndSnapshot(const char *reason,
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
                                      uint64_t &droppedEvents) noexcept {
    HookGuard guard(getThreadState());

    pthread_mutex_lock(&gAggTable.lock);
    const uint32_t totalBuckets = gAggTable.nextIdx;
    pthread_mutex_unlock(&gAggTable.lock);

    struct Candidate {
        uint32_t idx;
        int64_t liveBytes;
        int64_t liveCount;
        int64_t deltaBytes;
        uint64_t peakBytes;
    };

    std::vector<Candidate> posDeltas;
    std::vector<Candidate> topLive;
    posDeltas.reserve(128);
    if (forceFull) {
        topLive.reserve(128);
    }

    int64_t netTrackedDelta = 0;
    for (uint32_t i = 1; i < totalBuckets; ++i) {
        AggBucket *b = gAggTable.getBucket(i);
        if (!b) {
            continue;
        }
        const int64_t live = b->liveBytes.load(std::memory_order_relaxed);
        const int64_t cnt = b->liveCount.load(std::memory_order_relaxed);
        const int64_t delta = live - b->baselineBytes;
        b->baselineBytes = live;

        netTrackedDelta += delta;

        if (delta > 0) {
            posDeltas.push_back({i, live, cnt, delta, b->peakLiveBytes.load(std::memory_order_relaxed)});
        }
        if (forceFull && live > 0) {
            topLive.push_back({i, live, cnt, delta, b->peakLiveBytes.load(std::memory_order_relaxed)});
        }
    }

    const size_t topDeltaN = std::min<size_t>(25, posDeltas.size());
    if (topDeltaN > 0) {
        std::partial_sort(posDeltas.begin(), posDeltas.begin() + topDeltaN, posDeltas.end(),
                          [](const Candidate &a, const Candidate &b) { return a.deltaBytes > b.deltaBytes; });
    }
    const size_t topLiveN = forceFull ? std::min<size_t>(20, topLive.size()) : 0;
    if (topLiveN > 0) {
        std::partial_sort(topLive.begin(), topLive.begin() + topLiveN, topLive.end(),
                          [](const Candidate &a, const Candidate &b) { return a.liveBytes > b.liveBytes; });
    }

    const V8MemStatsSnapshot v8 = getV8Stats();
    const uint64_t diagMetaB = getDiagOverheadBytes();
    const int64_t hookedLive = getHookedLiveBytes();
    const int64_t hookedCount = getHookedLiveCount();
    const auto unhookedNativeB = nativeHeapAllocBytes
        ? std::optional<int64_t>{static_cast<int64_t>(*nativeHeapAllocBytes) - hookedLive} : std::nullopt;

    using memoryDiag::formatKiB;
    using memoryDiag::formatSize;
    constexpr size_t maxLogRowsPerRanking = 5;
    const size_t deltaLogRows = std::min(topDeltaN, maxLogRowsPerRanking);
    const size_t liveLogRows = std::min(topLiveN, maxLogRowsPerRanking);
    const auto logFrame = static_cast<unsigned long long>(frame);
    const char *logStage = stage ? stage : "";
    __android_log_print(ANDROID_LOG_INFO, "Cocos",
                        "[GPUMemDiag][CPU] frame=%llu stage=\"%s\" reason=%s | anonymous RSS=%s (change=%s) | native heap=%s tracked live=%s (change=%s, allocations=%lld) | heap minus tracked=%s | tracking metadata=%s buckets=%u dropped allocations=%llu | logcat/JSONL rows: growth=%zu/%zu live=%zu/%zu",
                        logFrame, logStage, reason ? reason : "FRAME",
                        formatKiB(rssAnonKb).c_str(), formatKiB(deltaRssAnonKb, true).c_str(),
                        formatSize(nativeHeapAllocBytes).c_str(), formatSize(hookedLive).c_str(),
                        formatSize(netTrackedDelta, true).c_str(), static_cast<long long>(hookedCount),
                        formatSize(unhookedNativeB).c_str(), formatSize(diagMetaB).c_str(),
                        totalBuckets > 0 ? totalBuckets - 1 : 0,
                        static_cast<unsigned long long>(getDroppedAllocations()),
                        deltaLogRows, topDeltaN, liveLogRows, topLiveN);
    if (v8.valid) {
        __android_log_print(ANDROID_LOG_INFO, "Cocos",
                            "[GPUMemDiag][V8] frame=%llu stage=\"%s\" | heap used=%s capacity=%s physical=%s | external=%s malloced=%s (peak=%s)",
                            logFrame, logStage, formatSize(v8.usedHeapBytes).c_str(),
                            formatSize(v8.totalHeapBytes).c_str(), formatSize(v8.totalPhysicalBytes).c_str(),
                            formatSize(v8.externalMemoryBytes).c_str(), formatSize(v8.mallocedMemoryBytes).c_str(),
                            formatSize(v8.peakMallocedBytes).c_str());
    } else {
        __android_log_print(ANDROID_LOG_INFO, "Cocos",
                            "[GPUMemDiag][V8] frame=%llu stage=\"%s\" | heap statistics unavailable",
                            logFrame, logStage);
    }

    std::unordered_map<uintptr_t, std::string> symCache;
    std::ostringstream jsonDeltas;
    jsonDeltas << "[";
    for (size_t i = 0; i < topDeltaN; ++i) {
        const Candidate &c = posDeltas[i];
        const AggBucket *b = gAggTable.getBucket(c.idx);
        if (!b) {
            continue;
        }
        const std::string stack = formatStack(*b, symCache);
        if (i < deltaLogRows) {
            __android_log_print(ANDROID_LOG_INFO, "Cocos",
                                "[GPUMemDiag][CPU_TOP] frame=%llu stage=\"%s\" growth #%zu tag=\"%s\" | change=%s live=%s allocations=%lld peak=%s | stack=[%s]",
                                logFrame, logStage, i + 1, b->tag, formatSize(c.deltaBytes, true).c_str(),
                                formatSize(c.liveBytes).c_str(), static_cast<long long>(c.liveCount),
                                formatSize(c.peakBytes).c_str(), stack.c_str());
        }
        if (i > 0) {
            jsonDeltas << ",";
        }
        jsonDeltas << "{\"tag\":";
        appendJsonEscaped(jsonDeltas, b->tag);
        jsonDeltas << ",\"delta_b\":" << c.deltaBytes
                   << ",\"live_b\":" << c.liveBytes
                   << ",\"cnt\":" << c.liveCount
                   << ",\"peak_b\":" << c.peakBytes
                   << ",\"stack\":";
        appendJsonEscaped(jsonDeltas, stack);
        jsonDeltas << "}";
    }
    jsonDeltas << "]";

    std::ostringstream jsonLive;
    jsonLive << "[";
    for (size_t i = 0; i < topLiveN; ++i) {
        const Candidate &c = topLive[i];
        const AggBucket *b = gAggTable.getBucket(c.idx);
        if (!b) {
            continue;
        }
        const std::string stack = formatStack(*b, symCache);
        if (i < liveLogRows) {
            __android_log_print(ANDROID_LOG_INFO, "Cocos",
                                "[GPUMemDiag][CPU_TOP] frame=%llu stage=\"%s\" live #%zu tag=\"%s\" | live=%s allocations=%lld peak=%s | stack=[%s]",
                                logFrame, logStage, i + 1, b->tag, formatSize(c.liveBytes).c_str(),
                                static_cast<long long>(c.liveCount), formatSize(c.peakBytes).c_str(), stack.c_str());
        }
        if (i > 0) {
            jsonLive << ",";
        }
        jsonLive << "{\"tag\":";
        appendJsonEscaped(jsonLive, b->tag);
        jsonLive << ",\"live_b\":" << c.liveBytes
                   << ",\"cnt\":" << c.liveCount
                   << ",\"peak_b\":" << c.peakBytes
                   << ",\"stack\":";
        appendJsonEscaped(jsonLive, stack);
        jsonLive << "}";
    }
    jsonLive << "]";

    const uint64_t sequence = ++eventSequence;
    if (jsonlFile != nullptr) {
        std::ostringstream oss;
        oss << "{";
        oss << "\"run_id\":";
        appendJsonEscaped(oss, runID ? runID : "");
        oss << ",\"event_seq\":" << sequence
            << ",\"pid\":" << pid
            << ",\"mono_ns\":" << monoNs
            << ",\"frame\":" << frame
            << ",\"stage\":";
        appendJsonEscaped(oss, stage ? stage : "");
        oss << ",\"event\":\"CPU_TOP_REPORT\""
            << ",\"reason\":";
        appendJsonEscaped(oss, reason ? reason : "FRAME");
        oss << ",\"rss_anon_kb\":" << (rssAnonKb ? std::to_string(*rssAnonKb) : "null")
            << ",\"rss_anon_delta_kb\":" << (deltaRssAnonKb ? std::to_string(*deltaRssAnonKb) : "null")
            << ",\"native_heap_b\":" << (nativeHeapAllocBytes ? std::to_string(*nativeHeapAllocBytes) : "null")
            << ",\"hooked_live_b\":" << hookedLive
            << ",\"hooked_live_cnt\":" << hookedCount
            << ",\"hooked_delta_b\":" << netTrackedDelta
            << ",\"unhooked_native_b\":" << (unhookedNativeB ? std::to_string(*unhookedNativeB) : "null")
            << ",\"diag_meta_b\":" << diagMetaB
            << ",\"cpu_hook_enabled\":true"
            << ",\"cpu_hook_dropped\":" << getDroppedAllocations()
            << ",\"dropped\":" << droppedEvents
            << ",\"v8\":{"
            << "\"used_b\":" << v8.usedHeapBytes
            << ",\"total_b\":" << v8.totalHeapBytes
            << ",\"phys_b\":" << v8.totalPhysicalBytes
            << ",\"external_b\":" << v8.externalMemoryBytes
            << ",\"malloced_b\":" << v8.mallocedMemoryBytes
            << ",\"peak_malloced_b\":" << v8.peakMallocedBytes
            << "}"
            << ",\"top_deltas\":" << jsonDeltas.str()
            << ",\"top_live\":" << jsonLive.str()
            << "}\n";
        const std::string line = oss.str();
        if (std::fwrite(line.data(), 1, line.size(), jsonlFile) != line.size() ||
            std::fflush(jsonlFile) != 0) {
            ++droppedEvents;
        }
    } else {
        ++droppedEvents;
    }
}

} // namespace cc

extern "C" {

__attribute__((used, visibility("default")))
void *__wrap_malloc(size_t size) {
    void *p = __real_malloc(size);
    if (p != nullptr) {
        cc::ThreadDiagState *st = cc::getThreadState();
        if (st && st->hookDepth == 0) {
            cc::HookGuard guard(st);
            cc::recordAlloc(st, p, size);
        }
    }
    return p;
}

__attribute__((used, visibility("default")))
void *__wrap_calloc(size_t nmemb, size_t size) {
    void *p = __real_calloc(nmemb, size);
    if (p != nullptr) {
        size_t total = 0;
        if (!__builtin_mul_overflow(nmemb, size, &total)) {
            cc::ThreadDiagState *st = cc::getThreadState();
            if (st && st->hookDepth == 0) {
                cc::HookGuard guard(st);
                cc::recordAlloc(st, p, total);
            }
        }
    }
    return p;
}

__attribute__((used, visibility("default")))
void *__wrap_realloc(void *ptr, size_t size) {
    cc::ThreadDiagState *st = cc::getThreadState();
    if (!st || st->hookDepth != 0) {
        return __real_realloc(ptr, size);
    }
    cc::HookGuard guard(st);
    // Remove the old address before the allocator can hand it to another thread.
    const cc::PtrSlot old = cc::recordFree(ptr);
    void *newPtr = __real_realloc(ptr, size);
    if (newPtr != nullptr) {
        cc::recordAlloc(st, newPtr, size);
    } else if (size != 0 && old.ptr != 0) {
        cc::recordPointer(old.ptr, old.size, old.aggIdx, false);
    }
    return newPtr;
}

__attribute__((used, visibility("default")))
void __wrap_free(void *ptr) {
    if (ptr == nullptr) {
        return;
    }
    cc::ThreadDiagState *st = cc::getThreadState();
    if (st && st->hookDepth == 0) {
        cc::HookGuard guard(st);
        cc::recordFree(ptr);
    }
    __real_free(ptr);
}

__attribute__((used, visibility("default")))
void *__wrap_memalign(size_t alignment, size_t size) {
    void *p = __real_memalign(alignment, size);
    if (p != nullptr) {
        cc::ThreadDiagState *st = cc::getThreadState();
        if (st && st->hookDepth == 0) {
            cc::HookGuard guard(st);
            cc::recordAlloc(st, p, size);
        }
    }
    return p;
}

__attribute__((used, visibility("default")))
int __wrap_posix_memalign(void **memptr, size_t alignment, size_t size) {
    const int rc = __real_posix_memalign(memptr, alignment, size);
    if (rc == 0 && memptr != nullptr && *memptr != nullptr) {
        cc::ThreadDiagState *st = cc::getThreadState();
        if (st && st->hookDepth == 0) {
            cc::HookGuard guard(st);
            cc::recordAlloc(st, *memptr, size);
        }
    }
    return rc;
}

} // extern "C"

#endif // CC_USE_GLES3_GPU_MEM_DIAG && CC_PLATFORM == CC_PLATFORM_ANDROID
